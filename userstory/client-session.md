# User Story: Client Sessions — Identify a Client by ID Instead of by Address

Status: implemented, see `implementation-plan/client-connection-pool.md` for what was tested. This is the base of `connection-pool.md`. The packet format was changed later by `key-rotation.md`.

## 1. User Story

As an administrator running a UDPspeeder2 client and server,

I want the server to recognize a client by a session ID carried in every packet,

So that the client can change its source port, or use several UDP connections at once, and still be the same client with the same FEC state and the same socket to the `-r` target.

## 2. Background

Today the server identifies a client only by the source IP:port it sees (`conn_manager_t::mp`, keyed by `address_t`). A new source port therefore means:

- A new `conn_info_t` with empty FEC state and its own new sessions, about 8.5 MB, counted against `max_conn_num` (200).
- A new socket to the `-r` target, so a WireGuard server behind it sees the peer's endpoint change.
- The old entry stays for at least `server_conn_timeout` (200 seconds).

A packet has no field that says which client it belongs to, so this needs a new packet format. It keeps the current protection of packets (`-k` XOR, random obscuring, CRC32) and only adds a header.

### Scope

In scope: the new packet header, session lookup on the server, following a client whose address changes, and `speederctl` output.

Out of scope: opening more than one connection or replacing connections (`connection-pool.md`); encryption (see section 7), per-client keys or access control; hiding the server's IP address.

### Terms

| Term | Meaning |
|---|---|
| Session | One running client process, identified by a random 64-bit session ID. Not to be confused with a conv, which older stories also call a session |
| Connection | One UDP flow of a session: a client socket and the server address it sends to |
| Slot | A place for a connection, numbered 0–15. When a connection is replaced, the new one takes over its slot |
| Connection address | The source IP:port the server sees for a slot, plus the listen socket its packets arrive on |

## 3. Workflow

### 3.1 Upgrading

- The new format replaces the old one. There is no option to choose, and no code for the old format remains.
- Client and server must be upgraded together. An old and a new version cannot exchange data in either direction. A new server drops packets of an old client as `drop.invalid`. An old server does not recognize packets of a new client; it may create an unusable client entry, which times out.
- Existing command lines keep working on both ends, except for the two options below. The existing `-k` can stay in use.
- `--disable-obscure` and `--disable-checksum` are removed and rejected with a clear error. Without obscuring, the ID would be the same bytes in every packet of a client; without the checksum, a damaged packet could be taken for another client's.
- Without `-k` (or with `--disable-xor`) the tunnel works, but logs a warning, because anyone can then read and forge the ID.

### 3.2 Packet Format

```text
type (1) | slot (1) | session ID (8) | key number (2) | packet number (6) | payload | CRC32 (4) | random IV (4-32) | IV length (1)
```

- The 18-byte header is new. CRC32 covers header and payload. All parts are XORed with the random IV and keys derived from `-k`, see `key-rotation.md`, section 2.2. (The first implementation had an 8-byte packet number and one XOR key, `-k` itself.)
- The payload of a data packet is exactly what the FEC encoder outputs today. FEC itself does not change.
- The packet number starts at 0 for a new session and increases by one for every packet the client sends, over all its connections. The server numbers its packets too, but the client does not check them.
- Types: data, keepalive (no payload), probe and probe reply. The last three are used by `connection-pool.md`. The two directions use different type values, so a packet sent back to its sender is dropped. Unknown types are dropped.
- An unknown type or a slot above 15 is invalid. Together with the CRC32, this filters out packets of an old version with the same `-k`.

Size compared with today:

| | Old format | New format |
|---|---|---|
| Added to each packet, on top of the 8-byte FEC header | 9–37 bytes | 27–55 bytes |
| Largest IPv4 packet with the default `--mtu 1250`, mode 0 | 1323 | 1341 |
| Largest WireGuard MTU that avoids fragmentation in mode 1, on a 1500-byte IPv4 path | 1389 | 1371 |

Mode 0 splits data into shards of at most `--mtu`, so the default works. Mode 1 does not split, so the WireGuard MTU may have to be lowered.

### 3.3 Server Behavior

- A valid data packet with an unknown session ID creates a client, subject to `max_conn_num`, as an unknown address does today. There is no handshake. A keepalive or probe with an unknown ID is ignored.
- Later packets with the same ID belong to that client, whatever address or listen socket they arrive from.
- The server drops packets whose number was already received or is too old (window: 8192 packets, the size WireGuard uses). Without this, someone could record a packet, send it again from their own address, and draw the replies to themselves.
- A data or keepalive packet with a higher number than any earlier one of that slot makes its source address and listen socket the slot's current address. Replies go there. A late packet from an old address is still decoded, but does not move the address back.
- The FEC state, the convs and the sockets to the `-r` target are kept when the address changes. WireGuard behind the server sees nothing.
- If the server restarts or removes a client, the next data packet creates it again, without a client restart.
- If the client restarts, it uses a new random ID and is a new client. The old one times out as today.

This also covers a client whose NAT mapping changes or that moves between Wi-Fi and mobile data, even without a planned replacement. On a network change the existing client socket may stop working locally; replacing it belongs to `connection-pool.md`.

### 3.4 Management

`speederctl` shows the session ID and accepts it in `client show` and `client kill`, because the address may change between two commands. See `speederctl-connections.md`.

## 4. Implementation Guide

### 4.1 Findings in the Current Code

| Finding | Where | Consequence |
|---|---|---|
| A conv's socket finds its client through the stored source address, with an `assert` that it exists | `server_clear_function()` in `connection.cpp`, `data_from_remote_or_fec_timeout_or_conn_timer()` in `tunnel_server.cpp` | Must use a key that does not change, or the server aborts after the first address change |
| Packets are encoded in `my_send()`, after the delay manager, with global state only | `packet.cpp` | `dest_t` must say which session and connection a packet belongs to. Use IDs, not pointers: a client can be removed while its packets are queued. Assign the packet number here, so that numbers follow the real sending order |
| Send buffers have 100 spare bytes | `delay_manager_t::add()` | The maximum of 55 added bytes fits; add a compile-time check |
| Random numbers come from `mt19937` seeded with one 32-bit value | `my_random_t` in `common.cpp` | Good enough for the IV, as today, but not for session IDs. Take those from the operating system's generator |

### 4.2 General

- No threads; keep the libev loop.
- Reuse `do_cook()` and `de_cook()`; add and remove the header around them. No new library is needed. (`key-rotation.md` has replaced both functions since.)
- Key `conn_manager_t` by session ID instead of address. Remove the lookup by address, the old format, and the `disable_obscure` and `disable_checksum` switches.

## 5. Relation to Other User Stories

- `client-management-cli.md` decided that clients are identified only by IP:port and that no client ID is added. This story replaces that decision.
- `port-hopping-phase1-multi-listen.md` requires an unchanged client to work with the server, and identifies clients by source address. Both end with this story; the listen options stay as they are.
- `p2p-policy-based-ip-tunnel.md` needs the server to follow the client's address. Section 3.3 provides it.
- `key-rotation.md` gives each connection its own XOR key and changes how the header is masked. The packet size stays the same.
- `server-status-query.md`: packets rejected as repeated or too old get a new counter, `drop.replay`, and keepalives and probes with an unknown session ID get `drop.unknown_session`. Accepted keepalives and probes are not counted as traffic.

## 6. Known Limits

The XOR protection is weak by design, and this was accepted (section 7):

- Since `key-rotation.md`, a random `-k` cannot be computed from captured traffic, but the key of a single connection can, by someone who knows the format. Someone who has `-k` can read the session ID, link all ports and connections of a client, and forge packets with that ID. A forged packet can redirect the server's replies to them, or use a high packet number so that the client's real packets are rejected as too old.
- What they get is still encrypted by WireGuard. The damage is an interrupted tunnel, not readable data. Restarting the client gives it a new ID.
- The packet number stops only plain resending of recorded packets by someone without the key.
- A recorded packet of a session the server no longer knows can create an unused client entry until it times out, as today.
- All clients share one `-k`. An ID separates clients; it does not authenticate them.

## 7. Decisions

- The packet format keeps XOR and CRC32, and only the header is added (decided on 2026-12-31). XChaCha20-Poly1305 was proposed as well: it would prevent forged IDs, but add 59–91 bytes per packet and need a new `-k`.
- No compatibility with the old format and no option to choose one, because all nodes are upgraded at the same time (decided on 2026-12-31).

## 8. Acceptance Criteria

- [x] Existing command lines, apart from the two removed options, work after upgrading both ends.
- [x] `--disable-obscure` and `--disable-checksum` are rejected with a clear error.
- [x] Traffic works in FEC mode 0, mode 1 and with `--disable-fec`.
- [x] With different keys on the two ends, packets are dropped and counted. Packets of an old version do not create a client or crash the server.
- [x] When the client's source port changes during a transfer, the client stays the same in `speederctl`, and the source port seen by the `-r` target does not change.
- [x] A late packet from an old address does not move the replies back to it.
- [x] A recorded packet sent again from another address is dropped, counted, and does not redirect replies.
- [x] A packet damaged on the way is dropped. Random and malformed packets, including valid ones with a wrong header, do not crash either end.
- [x] Traffic resumes after a server restart without restarting the client.
- [x] `client kill` works by session ID and by current address, also while packets are queued.
- [x] The header does not show up as constant bytes when captured packets are compared.
- [ ] Non-Linux targets still build. `-h`, `README.md` and `doc/README.zh-cn.md` describe the option and the limits in section 6.
