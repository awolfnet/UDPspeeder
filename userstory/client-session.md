# User Story: Client Sessions — Identify a Client by ID Instead of by Address

Status: draft for review. This is the common base of `port-hopping-phase2-client-hop.md` and `multi-connection.md`; both need it.

## 1. User Story

As an administrator running a UDPspeeder2 client and server,

I want the server to recognize a client by a session ID carried in every packet,

So that the client can change its source port, or use several UDP connections at once, and still be the same client with the same FEC state and the same socket to the `-r` target.

## 2. Background

Today the server identifies a client only by the source IP:port it sees (`conn_manager_t::mp`, keyed by `address_t`). A new source port therefore means:

- A new `conn_info_t` with empty FEC state and its own new sessions, about 8.5 MB, counted against `max_conn_num` (200).
- A new socket to the `-r` target, so a WireGuard server behind it sees the peer's endpoint change.
- The old entry stays for at least `server_conn_timeout` (200 seconds).

A packet has no field that says which client it belongs to, so this needs a new packet format. The format must also protect the ID. The current protection (`-k` XOR plus CRC32) does not: the key is repeated over every packet and can be computed from captured traffic. Someone who has it could send a packet with another client's ID and have the server's replies redirected to themselves.

### Scope

In scope: the new packet format, its encryption, session lookup on the server, following a client whose address changes, and `speederctl` output.

Out of scope: opening more than one connection or changing ports on purpose (the two stories above); per-client keys or access control; hiding the server's IP address.

### Terms

| Term | Meaning |
|---|---|
| Session | One running client process, identified by a random 64-bit session ID. Not to be confused with a conv, which older stories also call a session |
| Connection | One UDP flow of a session: a client socket and the server address it sends to. Numbered by a connection index, 0–15 |
| Connection address | The source IP:port the server sees for a connection, plus the listen socket its packets arrive on |

## 3. Workflow

### 3.1 Enabling It

```text
--wire-format <legacy|session>     default: legacy
```

- `legacy` is today's format. Without the option, nothing changes, on the wire or in behavior.
- Both ends must use the same value. A server uses one format for all its clients. Packets in the other format fail the check and are dropped as `drop.invalid`.
- The server does not accept both formats at once. If it did, an attacker could simply use the weaker one. To migrate step by step, run a second server process on other ports.
- `session` requires `-k` with at least 16 characters. Together with `--disable-xor`, `--disable-obscure` or `--disable-checksum` it is rejected with a clear error.
- **Use a new `-k` when switching.** A key that was used with `legacy` may already have been recovered from captured traffic, and would then open the new format too. The documentation must say this clearly.

### 3.2 Packet Format

```text
nonce (24) | encrypted: type (1) | connection index (1) | session ID (8) | packet number (8) | payload | padding (0-32) | padding length (1) | tag (16)
```

- Encryption is XChaCha20-Poly1305 with a new random nonce for every packet. It replaces the XOR, the obscuring and the CRC32.
- Everything except the nonce is encrypted, including the session ID. A visible ID would let an observer link all ports and connections of a client.
- The two directions use different keys, both derived from `-k`, so a packet cannot be reflected back to its sender.
- The payload of a data packet is exactly what the FEC encoder outputs today. FEC itself does not change.
- The packet number starts at 0 for a new session and increases by one for every packet the client sends, over all its connections.
- Types: data, keepalive (no payload), probe and probe reply. The last three are used by the two following stories. Unknown types are dropped.

Size compared with today:

| | legacy | session |
|---|---|---|
| Added to each packet, on top of the 8-byte FEC header | 9–37 bytes | 59–91 bytes |
| Largest IPv4 packet with the default `--mtu 1250`, mode 0 | 1323 | 1377 |
| Largest WireGuard MTU that avoids fragmentation in mode 1, on a 1500-byte IPv4 path | 1389 | 1335 |

Mode 0 splits data into shards of at most `--mtu`, so the default works. Mode 1 does not split, so the WireGuard MTU may have to be lowered.

### 3.3 Server Behavior

- A valid data packet with an unknown session ID creates a client, subject to `max_conn_num`, as an unknown address does today. There is no handshake. A keepalive or probe with an unknown ID is ignored.
- Later packets with the same ID belong to that client, whatever address or listen socket they arrive from.
- The server drops packets whose number was already received or is too old (window: 8192 packets, the size WireGuard uses). Without this, someone could record a packet, send it again from their own address, and draw the replies to themselves.
- A data or keepalive packet with a higher number than any earlier one on that connection makes its source address and listen socket the current connection address. Replies go there. A late packet from an old address is still decoded, but does not move the address back.
- The FEC state, the convs and the sockets to the `-r` target are kept when the address changes. WireGuard behind the server sees nothing.
- If the server restarts or removes a client, the next data packet creates it again, without a client restart.
- If the client restarts, it uses a new random ID and is a new client. The old one times out as today.

This also covers a client whose NAT mapping changes or that moves between Wi-Fi and mobile data, even without port hopping. On a network change the existing client socket may stop working locally; replacing it belongs to the port hopping story.

### 3.4 Management

- `client list` and `client show` keep their fields. In `session` format, `ADDRESS` and `LISTEN` are those of the most recent valid data or keepalive packet.
- `client show` additionally shows the session ID and one row per connection: index, address, listen address, last receive time.
- `client show` and `client kill` accept the session ID as well as a current address, because the address may change between two commands.
- JSON output only gains fields.

## 4. Implementation Guide

### 4.1 Findings in the Current Code

| Finding | Where | Consequence |
|---|---|---|
| A conv's socket finds its client through the stored source address, with an `assert` that it exists | `server_clear_function()` in `connection.cpp`, `data_from_remote_or_fec_timeout_or_conn_timer()` in `tunnel_server.cpp` | Must use a key that does not change, or the server aborts after the first address change |
| Packets are encoded in `my_send()`, after the delay manager, with global state only | `packet.cpp` | `dest_t` must say which session and connection a packet belongs to. Use IDs, not pointers: a client can be removed while its packets are queued. Assign the packet number here, so that numbers follow the real sending order |
| Send buffers have 100 spare bytes | `delay_manager_t::add()` | The maximum of 91 added bytes fits; add a compile-time check |
| Random numbers come from `mt19937` seeded with one 32-bit value | `my_random_t` in `common.cpp` | Not usable for nonces or session IDs. Use the operating system's generator |
| The startup log prints the full command line, including `-k`, at info level | `process_arg()` in `misc.cpp` | Mask the key in `session` format, as its secrecy now matters |

### 4.2 General

- No threads; keep the libev loop.
- Take the cipher from a small, established library that can be put into the source tree like `libev`, such as Monocypher. Do not write our own. Check its license when it is added.
- Keep the `legacy` code path as it is, keyed by address.
- Derive the two keys from `-k` with a cryptographic hash and a different label for each direction. A short or guessable `-k` can still be found by trying candidates offline, so the documentation recommends a random one, such as 32 random hex characters.
- Measure CPU use of both formats on the target devices before release.

## 5. Relation to Other User Stories

- `client-management-cli.md` decided that clients are identified only by IP:port and that no client ID is added. That stays true for `legacy`. This story replaces that decision for `session`.
- `p2p-policy-based-ip-tunnel.md` needs the server to follow the client's address. Section 3.3 provides it.
- `server-status-query.md`: packets rejected as repeated or too old get a new counter, `drop.replay`.

## 6. Known Limits

- All clients share one `-k`. Anyone who has it can act as a client. An ID separates clients; it does not authenticate them individually.
- Someone who recorded a packet of a session the server no longer knows can send it again and create an unused client entry until it times out. They cannot read or inject data.
- An attacker on the path who forwards a fresh packet from their own address before the original arrives can draw the replies until the client's next packet. They only get encrypted data. WireGuard has the same property.

## 7. Open Questions

- **Protection of the new format.** Proposed: XChaCha20-Poly1305, as above. The alternative is to keep XOR and CRC32 and only add the ID and packet number (18 bytes). It costs less space, but anyone who recovers `-k` from captured traffic can take over another client's return traffic. WireGuard's content stays safe either way.
- Default padding range (proposed 0–32 bytes, similar to today's length variation) and whether to make it configurable.

## 8. Acceptance Criteria

- [ ] Without `--wire-format`, the packets and the behavior are the same as before, and old and new versions work together.
- [ ] With `session` on both ends, traffic works in FEC mode 0, mode 1 and with `--disable-fec`.
- [ ] With different formats or keys on the two ends, packets are dropped and counted; nothing crashes.
- [ ] When the client's source port changes during a transfer, the client stays the same in `speederctl`, and the source port seen by the `-r` target does not change.
- [ ] A late packet from an old address does not move the replies back to it.
- [ ] A recorded packet sent again from another address is dropped, counted, and does not redirect replies.
- [ ] A modified packet is dropped. Random and malformed packets do not crash either end.
- [ ] Traffic resumes after a server restart without restarting the client.
- [ ] `client kill` works by session ID and by current address, also while packets are queued.
- [ ] No session ID or other fixed value is visible in captured packets.
- [ ] The key does not appear in the log in `session` format.
- [ ] Non-Linux targets still build. `-h`, `README.md` and `doc/README.zh-cn.md` describe the option and the need for a new key.
