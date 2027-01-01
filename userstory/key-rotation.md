# User Story: A Key per Connection, with a Quiet Server

Status: scheme D with its three changes was chosen by the user on 2026-12-31. The whole design was confirmed on the same day. Implemented, see `implementation-plan/key-rotation.md` for what was tested. "Today" and "the present version" below mean the version before it, `awolfnet-master` at 1987ef5. Builds on `client-session.md` and `connection-pool.md`.

## 1. User Story

As an administrator running UDPspeeder2 with WireGuard inside,

I want every connection to use its own key, and the server to send nothing that is not needed,

So that the obfuscation keeps changing together with the connections, without a handshake or negotiation that an observer could see.

### Principles

1. **The server stays quiet.** Setting up a key takes no packet from the server. What it cannot decode, or does not know, it drops without an answer. It answers a probe only when the client has no other way to learn whether a connection works.
2. **Obfuscation only.** Strict encryption is left to WireGuard. The assumed observer captures packets as a black box: no source code, and no knowledge that this is UDPspeeder.
3. **Simple code.** No key exchange, no longer packets, and no option for the keys. The options in 2.5 only tune the probing; the defaults fit normal use.

### Terms

| Term | Meaning |
|---|---|
| Master key | The string given with `-k` |
| Client ID | The random 64-bit session ID of a client process, in every header |
| Key number | 16-bit number of a connection, counted by the client |
| Connection key | 32-byte XOR key of one connection, fixed from its opening to its end |
| Root key | 16 bytes calculated from the master key, only used to derive the other keys |
| Header key | 32-byte XOR key for the IV and its length, the same for all packets |
| Mask key | 16-byte SipHash key for the header mask, the same for all packets |
| Header mask | 18 bytes calculated from the mask key and the IV, different for every packet |
| Confirmed | The client has proof that a connection works in both directions |

## 2. How It Works

### 2.1 Keys

All keys and the mask come from one function, **SipHash-2-4** with its 128-bit key and 64-bit result. Longer outputs are put together from several calls with a block number:

```text
expand(key, label, message) = SipHash(key, label (1) || 0 (1) || message)
                           || SipHash(key, label (1) || 1 (1) || message) || ...   cut to the length needed

root key       = expand(16 zero bytes, 0, master key)                          16 bytes
header key     = expand(root key, 1, "")                                       32 bytes
mask key       = expand(root key, 2, "")                                       16 bytes
connection key = expand(root key, 3, client ID (8) || key number (2))          32 bytes
header mask    = expand(mask key, 0, IV)                                       18 bytes
```

The user chose SipHash instead of HMAC-SHA256 for the header mask, because the clients are fixed routers. It is used for the keys too, so that the project needs no SHA-256. Why this is enough for obfuscation:

- SipHash is made so that its results do not reveal the key, and do not help to predict results for other messages. A computed connection key therefore does not give away the root key or other keys.
- `-k` can have any length, because it is the message of the first call and not its key. Its strength is limited to 128 bits, which is what 32 random hex digits have.
- It does not make a short or guessable `-k` safe. Neither would a single HMAC.

Numbers are big endian. The client takes the next key number for every connection it opens, including those that are only tested. After 65536 connections the numbers start again, about 8 days with 4 connections of 30–60 s. This does no harm. A restarted client has a new client ID, and therefore new keys.

Both directions of a connection use the same key. The server's packets carry the key number of the connection they are sent on.

### 2.2 Packet Format

The order and size of the parts do not change:

```text
[header, 18] [data] [CRC32, 4] [IV, 4-32] [IV length, 1]
```

In the header, the first two bytes of the packet number are always zero today, because it must be below 2^48. The key number takes their place:

```text
type (1) | slot (1) | client ID (8) | key number (2) | packet number (6)
```

| Part | XOR with |
|---|---|
| Header | The IV, repeated as today, and the header mask |
| Data and CRC32 | The IV, repeated as today, and the connection key |
| IV | Header key |
| IV length | Header key and the last byte of the IV, before that byte is masked |

The three changes to the first version of scheme D are in here: (1) the key number uses spare bytes, so packets do not grow; (2) the IV length is masked by the IV; (3) the header mask is different for every packet. Section 5.1 shows what (2) and (3) are for.

How the repeated keys are lined up: the IV over header, data and CRC32 starts at the first byte of the packet, the connection key at the first byte of the data, and the header key at the last byte of the packet, going backwards. The receiver can therefore undo the IV length before it knows how long the IV is.

A longer IV would not replace (3): XOR with an IV that is sent along leaves the same pattern at any length.

### 2.3 Receiving

1. Read the last byte of the IV, the IV length, and then the IV, with the header key. Drop the packet if the length is not 4–32 or the packet is too short.
2. Decode the header with the IV and the header mask. Drop the packet if the type or slot is invalid.
3. Get the connection key. The client uses that of the socket's connection and drops the packet if the key number differs. The server calculates it from client ID and key number, or takes it from a small cache of fixed size.
4. Decode data and CRC32, and check the CRC32, which covers the header too. **Until then the header is not verified and must not change any state**, except for the cache.

Dropped packets are counted as `drop.invalid`, as today. There is no answer to them.

The server needs no table of connections for decoding. It stores the key number in the slot, for its replies.

### 2.4 When the Server Answers

Today every connection is probed every 3–7 seconds while there is traffic, and the server answers each probe. New rules:

| Situation | Probe and answer |
|---|---|
| Data flows in both directions | None. A data packet from the server confirms the connection |
| The client sent data on a connection and has no confirmation for 3–7 s (`--probe-wait`) | Probes every 0.5 s (`--probe-interval`) until one is answered, at most 5 (`--probe-count`) |
| Nothing was sent on the connection | None. If data arrives on it, the client sends a keepalive every 5 s, which needs no answer. Otherwise the server would stop using it after 15 s |
| A new connection is tested before it replaces a working one | As today, normally one answer |
| Probe of a client the server does not know | No answer, as today |

A packet from the server proves only the direction to the client. If the other direction is blocked, a server can go on sending for a long time. So its data packets get two types: `0x81` means that the slot received something from the client in the last 3 seconds (`--confirm-window`), and the new type `0x82` that it did not. Only `0x81` confirms a connection.

Probe replies in 50 seconds, prototype on loopback:

| Traffic | Today | New |
|---|---|---|
| 1 connection, both directions | 10 | 0 |
| 4 connections, both directions | 43 | 0 |
| 4 connections, lifetime 30–60 s | 47 | 2, one per replacement |
| 4 connections, one small packet every 12 s and its answer | 42 | 0 |

The price is slower detection of a blocked connection, with the default values:

| Blocked direction | Today, at most | New, at most |
|---|---|---|
| Client to server | 9.5 s | 12.5 s |
| Server to client | 9.5 s | 9.5 s |

With 4 connections and `-f20:10`, blocking one of them lost no packet.

### 2.5 Options for Probing

```text
--probe-wait <min>[-<max>]     client only. Seconds without confirmation before probing starts, a random time in this range. 1-60, default: 3-7
--probe-interval <ms>          client only. Time between two probes. 100-5000, default: 500
--probe-count <n>              client only. Probes without an answer until the connection has failed. 1-20, default: 5
--confirm-window <seconds>     server only. A slot heard from within this time is reported as working (0x81). 1-60, default: 3
```

An option on the wrong side, or a value outside its range, is rejected with a clear error at startup. The two sides do not have to agree on anything: the server's window only decides which of the two packet types it uses.

**Longest time until a blocked connection is detected**

```text
test time          = probe count x probe interval                  default: 5 x 0.5 s = 2.5 s
server to client   = max. probe wait + test time                   default: 7 + 2.5 = 9.5 s
client to server   = confirm window + max. probe wait + test time   default: 3 + 7 + 2.5 = 12.5 s
```

| Setting | Server to client | Client to server |
|---|---|---|
| Defaults | 9.5 s | 12.5 s |
| `--probe-wait 2-4` | 6.5 s | 9.5 s, as in the present version |
| `--probe-wait 2-4`, and `--confirm-window 2` on the server | 6.5 s | 8.5 s |

The table is calculated, not measured.

What the values affect besides that:

- **Shorter probe wait:** more probes and answers when data flows in one direction only, or rarely. None more while data flows both ways.
- **Shorter confirm window:** if the client sends less often than that, the server reports `0x82`, and the client probes more often.
- **Test time:** also applies to the test of a new connection. It must be clearly longer than the round-trip time, and fewer probes fail more often by chance on a lossy link. The client logs a warning if the test time is below 1 second.
- **Idle tunnel:** today probing stops when there was no data for 10 seconds, which just covers the default 9.5 s. The client uses the longer of 10 seconds and maximum probe wait plus test time, so that a check can finish also with larger values. There is no option for it.

The server's rule to send only on slots it heard from in the last 15 seconds does not change.

### 2.6 When Everything Has Failed

Today a new connection must have a probe answered before it is used, and the server answers only clients it knows. If all ports chosen at startup are blocked, the server never hears of the client, and the client never recovers: no packet in 40 s, with 1 and with 4 connections. This is a defect of the present version, independent of keys.

New rule: **if all connections of the pool have failed, a new connection is used at once, without a test**, as at startup. Its first data packet creates the client on the server. In the prototype this took about 6 s. If many ports are blocked, several attempts of about 5 s each can be needed.

## 3. Scenarios

The handling was confirmed by the user on 2026-12-31. Scenarios 1–4 were named by the user. "Answers" are packets the server sends in addition to data. "Measured" refers to the prototype with traffic running.

| # | Scenario | Handling | Answers | Interruption |
|---|---|---|---|---|
| 1 | Server just started, no connections | It listens and sends nothing. The first data packet of a client can be decoded and creates the client | 0 | None |
| 2 | Client with 4 connections | Four key numbers, four keys. All are used from the start | 0 while data flows both ways | None |
| 3 | Roaming: source IP or port changes | The header names client and key, whatever the address is. Replies go to the new address with the next packet. If the device changes its network and its old sockets stop working, all connections fail and are replaced (2.6) | 0; 0–1 per connection if the sockets stop working | Changed port: 2 of about 2000 packets lost (measured). Dead sockets: up to about 12.5 s (not tested) |
| 4 | Lifetime ends | The new connection takes the next key number, is tested, and takes over the slot. The old one receives for 10 more seconds with its own key | 1 | None (measured) |
| 5 | Server restart while clients run | The next data packet creates the client again, however old its connection is | 0 | None after the start (measured, also with a fixed source port) |
| 6 | A connection fails, for example a blocked port | Others carry the traffic; it is replaced after a test. If it was the only one, see 2.6 | 1; 0–1 if it was the only one | None with 4 connections and enough FEC (measured), else as in 2.4 |
| 7 | Traffic resumes after a long idle time | As 5, also if the server has forgotten the client | 0 | None (measured) |
| 8 | Wrong or jumping clock | Clocks are not used | 0 | None |
| 9 | Scans, garbage, recorded packets | Garbage: dropped after the header check, less than 0.1 µs. Recorded packets of a known client: dropped as `drop.replay`. Of an unknown client: a probe is ignored; a data packet can create an unused client entry, as today, and WireGuard drops the content | 0 | None |
| 10 | Client restart | New client ID and new keys. The old entry times out | 0 | None after the start |

## 4. Limits

- Someone who knows the packet format can compute a connection key from captured packets, and read or forge the outer layer of that connection. `-k`, the header key and other connection keys do not follow from it, provided that `-k` is random, for example 32 hex digits.
- After a server restart, or once the server has forgotten a client, recorded data packets of any age can create an unused client entry, as today.
- An observer still sees packet sizes, timing, the addresses, and that all bytes look random.
- Both ends must be upgraded together. The new version cannot talk to the present one.
- Without `-k`, the keys are calculated from an empty master key: the packets look the same, but anyone with the program can decode them. The warning at startup stays. With `--disable-xor`, no keys are applied, only the IV, and changes (2) and (3) have no effect.

## 5. What an Observer Can See

### 5.1 Patterns in the Bytes

400000 packets of one client were encoded and compared:

| Pattern | Today | D without (2) and (3) | D |
|---|---|---|---|
| Last byte (IV length) of packets with the same content size and total size | Always the same | Always the same | All 256 values |
| A client ID byte XOR the IV byte that masks it, packets of one size | Always the same | Always the same, over all connections of a client | No pattern |

The sample captures of the old version show the first pattern too: the last byte of all tunnel packets is below 128.

What remains: constant bytes in WireGuard's own header keep the second kind of pattern in the data, for the lifetime of one connection.

### 5.2 How Hard Detection and Recovery Are

For an observer who only captures packets. This is an assessment from the design, not measured with real detection equipment.

| To detect | Difficulty | Why |
|---|---|---|
| It looks like no common protocol | Easy | All bytes look random, which automatic checks can notice |
| Long and heavy traffic with one server | Easy | Addresses, volume and time cannot be hidden |
| Several connections belong to one tunnel | Easy to medium | The headers do not link them, but 4 connections to one address that are replaced regularly do |
| Regular sizes and timing | Medium | The IV changes the length by at most 28 bytes, which does not hide the pattern of WireGuard and FEC |
| Statistical patterns in the bytes | Rather hard | Needs a targeted analysis. Patterns are left only in the data of a single connection |
| That it is UDPspeeder | Very hard | No fixed mark, and the format is not known to the observer |
| The service, by scanning | Very hard | The server does not answer unknown packets |

| To recover | Difficulty |
|---|---|
| The outer layer, without knowing the format | Extremely hard, there is hardly a starting point |
| The outer layer, knowing the program but not the key | Medium to rather hard. The data is only XORed, so a targeted analysis may recover a part. The header is much harder because of its mask |
| The content inside WireGuard | Not possible in practice. This rests on WireGuard's encryption, also if the outer layer is opened |

The weak point is therefore conspicuous behaviour, not recovery of the content. Stronger keys or obfuscation would gain little. Section 10 lists what could help.

## 6. Cost

Prototype on the development machine (64-bit x86), 1300 bytes of payload:

| | Encode | Decode |
|---|---|---|
| Present version | 2.9 µs | 2.4 µs |
| D without a header mask | 2.4–2.5 µs | 2.9–3.0 µs |
| **D with SipHash** | **2.5 µs** | **3.0 µs** |
| D with HMAC-SHA256, not optimized | 3.8 µs | 4.3 µs |

- The header mask alone takes 0.08 µs with a 4-byte IV and 0.16 µs with a 32-byte IV, about a tenth of the HMAC used before. Together, encoding and decoding cost about the same as in the present version.
- 316 of 2 million random packets passed the header check, and none passed the CRC32.
- **Not measured: routers.** SipHash calculates with 64-bit numbers, so 32-bit CPUs (MIPS, older ARM) need several times more steps for it. It has to be measured on the user's router before deployment.

The finished code: 2.1 µs to encode and 2.0 µs to decode the same packets. CPU time of the whole program is in `implementation-plan/key-rotation.md`.

## 7. Implementation Guide

Written before the implementation; the findings describe the version before it.

| Finding | Where | Consequence |
|---|---|---|
| There is no hash function in the project | - | Add SipHash-2-4, about 30 lines without a library, checked with the test vectors of its authors. The CRC32 stays as the check for damaged packets |
| The key is a string that ends at the first zero byte | `encrypt_0()`, `decrypt_0()` in `packet.cpp` | New keys can contain zero bytes; use the fixed length of 32 |
| The whole packet is decoded with one key, then the header is read | `de_cook()`, `get_session_header()` | Header first, then the rest, as in 2.3 |
| A packet number of 2^48 or more is invalid | `max_packet_number` in `packet.h` | The two bytes now hold the key number; the check goes away. Header check and CRC32 filter packets of older versions |
| A packet is encoded before its slot's connection is chosen | `my_send()` | Choose the connection first. Queued packets then get the key of the connection they really leave on |
| Control packets and probe replies name a socket or address, not a slot | `dest_t` | Add the key number. A reply to a probe uses the probe's number |
| During draining, packets of the old and new connection of a slot arrive mixed | `local_listen_cb()` | A cache for more than one key per slot, or both keys are calculated again and again |
| `tick()` returns early for a fixed port in `--out-addr` | `client_pool.cpp` | Such a connection cannot be replaced and keeps its key. It needs no check, because D recovers without one |

Other changes:

- The probing values are constants in `client_pool.cpp` today (`check_interval_min`, `check_interval_max`, `probe_interval`, `probe_num`, `idle_time`). They become variables set in `misc.cpp`, with checks like those of `--conn-lifetime`. `-h`, `README.md` and `doc/README.zh-cn.md` describe the options.
- `tools/pool_test.py`: the packet functions for the new format. The test `stale` expects connections to stay `failed` while everything is blocked; with 2.6 they alternate between `in use` and `failed`. The test `blocked_ports` allows 8 s for the start, which can be too short when several blocked ports are tried.
- `speederctl` shows key numbers, confirmations, running probes, and the values of 2.5, see `speederctl-connections.md`, section 5. Keys are never shown.
- `client-session.md` and `connection-pool.md`: packet format, probing rules, and the rule in 2.6.

The prototype is not part of the repository. With SipHash, its results agreed with two of the published test vectors, the 12 connection pool tests that were run passed, and traffic continued at once after a server restart and after a long pause. `blocked_ports` failed with the earlier HMAC prototype and was not run again; it also fails at random with the present version.

The prototype was not tested with WireGuard inside, on real networks or slow routers. For the finished code see `implementation-plan/key-rotation.md`.

## 8. Other Schemes Considered

| Scheme | Why not |
|---|---|
| Shared key changed by time slot | Dropped by the user: the key should live as long as the connection |
| A: key from a random value sent in the probe | The server has to remember it per connection, and recovery needs a probe and its answer |
| B: key per packet from the random IV | No state, but the key is not tied to the connection. D uses the idea for the header |
| C: key from `-k` and the minute the connection was opened | The server finds the key by trying the minutes in use and the current ones. Needs correct clocks, a list of minutes, and 7–9 s to recover old connections after a server restart. The full design is in the history of this file, commit c715684 |
| QUIC as the transport | Set aside by the user for now. Its handshake conflicts with the quiet server, and its congestion control works against FEC |

## 9. Decisions

Decided by the user on 2026-12-31:

- Obfuscation only.
- The key belongs to the connection.
- The server stays as quiet as possible, without handshake or negotiation.
- Scheme D with changes (1) to (3).
- SipHash instead of HMAC-SHA256 for the header mask, because the clients are fixed routers, and for all keys too (2.1).
- The probing rules in 2.4, including the longer detection time of up to 12.5 s.
- The values of the probing rules can be set with options. Names, defaults and sides as in 2.5.
- When all connections have failed, a new one is used without a test (2.6).
- The handling of the ten scenarios in section 3.
- `speederctl` supports the new features.

## 10. Later Extensions

Planned by the user, but not part of this work:

- **Central management.** A controller could distribute the master key. The other keys would still be calculated from it.
- **Direct connections between clients** (hole punching, as in DMVPN). They need their own design.

Possible if the tunnel is throttled or blocked in practice, see section 5.2. Each costs bandwidth or complexity:

- **Padding**, to hide the pattern of packet sizes.
- **Several server IP addresses**, to spread the traffic. The options for it exist already, see `connection-pool.md`.
- **Looking like a common protocol**, for example QUIC.

## 11. Acceptance Criteria

- [x] Every scenario in section 3 has a test in `tools/pool_test.py`, except a change of the network if it cannot be simulated.
- [x] Every connection uses its own key; keys with zero bytes work.
- [ ] The restart of the key numbers after 65535 works in a running client.
- [x] Packets are not longer than before.
- [x] The two patterns in section 5.1 do not appear in encoded packets.
- [x] After a restart of the server, traffic continues at once, with 1 and 4 connections and with a fixed source port.
- [x] With data in both directions the server sends no probe replies except one per tested connection.
- [x] Blocking either direction of the only connection is detected within the time calculated in 2.5, also while the server keeps sending, with the defaults and with other values.
- [x] Probing options with invalid values, or on the wrong side, are rejected with a clear error. Without them, the defaults in 2.5 apply.
- [x] A client whose first ports are all blocked recovers.
- [x] The server never answers garbage, recorded packets, or packets with a wrong key, and they do not change the state of a client.
- [x] Packets of the present version do not create a client or crash the server.
- [x] SipHash-2-4 passes the published test vectors on 64-bit x86.
- [x] The same on 32-bit and big-endian machines (emulated MIPS and ARM).
- [x] CPU use at the same packet rate is measured before and after, and documented.
- [ ] The same on the user's router.
