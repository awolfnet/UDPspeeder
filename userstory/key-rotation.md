# User Story: A Time-Based Key per Connection, with a Quiet Server

Status: design draft for review, not implemented. The handling of the scenarios in section 3 is open. Builds on `client-session.md` and `connection-pool.md`. Replaces the earlier draft that changed one shared key by time slot.

## 1. User Story

As an administrator running UDPspeeder2 with WireGuard inside,

I want every connection to use a key calculated from `-k` and the time the connection was opened, and the server to send nothing that is not needed,

So that the obfuscation keeps changing together with the connections, without a handshake or negotiation that an observer could see.

### Principles

1. **The server stays quiet.** Setting up a key takes no packet from the server. What it cannot decode, or does not know, it drops without an answer. It answers a probe only when the client has no other way to learn whether a connection works.
2. **Obfuscation only.** Strict encryption is left to WireGuard. The assumed observer captures packets as a black box: no source code, and no knowledge that this is UDPspeeder.
3. **Simple code.** No new packet fields, no option, no key exchange.

### Terms

| Term | Meaning |
|---|---|
| Master key | The string given with `-k` |
| Minute | Unix time divided by 60, rounded down |
| Connection key | The 32-byte XOR key of a connection, fixed from its opening to its end |
| Confirmed | The client has proof that a connection works in both directions |

## 2. How It Works

### 2.1 Key

```text
connection key = HMAC-SHA256(master key, "udpspeeder-xor" || minute of opening as 8 bytes, big endian)
```

It replaces `-k` in the XOR step, in both directions of the connection. The random IV, the CRC32 and the packet size do not change. The key of a running connection never changes. A connection gets a new key by being replaced, which the pool does anyway.

Connections opened in the same minute have the same key, also those of different clients. The random IV does not hide this completely, see "Visible patterns" in section 7.

### 2.2 How the Server Finds the Key

No packet says which key it uses. The server tries, in this order:

1. The minutes in use: those of connections it has received valid packets from in the last hour, most recently used first, at most 256.
2. The current minute and the 5 before and after it.

A trial does not decode the packet. It decodes only the few header bytes that are known in advance (IV length 4–32, packet type, slot below 16, two zero bytes at the start of the packet number). Only a key that fits is used for the full decoding with CRC32. So the packet is not destroyed by failed trials, and trials are cheap:

| Measured on the development machine, 1300 bytes of payload | |
|---|---|
| One trial | 5 ns |
| Full decoding | 2.2 µs |
| Wrong keys that passed a trial | 0 of 20 million |

The server keeps no table from address to key. It keeps the list of minutes, and for each slot the minute of its last valid packet, which it uses for replies.

### 2.3 When the Server Answers

Today every connection is probed every 3–7 seconds while there is traffic, and the server answers each probe. New rules:

| Situation | Probe and answer |
|---|---|
| Data flows in both directions | None. A data packet from the server confirms the connection |
| The client sent data on a connection and has no confirmation for 3–7 s | Probes until one is answered, at most 5 |
| Nothing was sent on the connection | None |
| A new connection is tested before it replaces a working one | As today, normally one answer |
| Probe of a client the server does not know | No answer, as today |

A packet from the server proves only the direction to the client. If the other direction is blocked, a server can go on sending for a long time. So its data packets get two types: `0x81` means that the slot received something from the client in the last 3 seconds, and the new type `0x82` that it did not. Only `0x81` confirms a connection. The type is inside the obfuscation.

Probe replies in 50 seconds, prototype on loopback:

| Traffic | Today | New |
|---|---|---|
| 1 connection, both directions | 10 | 0 |
| 4 connections, both directions | 43 | 0 |
| 4 connections, lifetime 30–60 s | 47 | 2, one per replacement |
| 4 connections, one small packet every 12 s and its answer | 42 | 0 |

The price is slower detection of a blocked connection:

| Blocked direction | Today, at most | New, at most | Measured, today / new |
|---|---|---|---|
| Client to server | 9.5 s | 12.5 s | 4.8 / 7.9 s |
| Server to client | 9.5 s | 9.5 s | 4.2 / 7.0 s |

With 4 connections and `-f20:10`, blocking one of them still lost no packet (47667 sent).

### 2.4 When Everything Has Failed

Today a new connection must have a probe answered before it is used, and the server answers only clients it knows. After a server restart, a connection with an old key cannot introduce the client, and the new connection is never answered: the tunnel stays down for good. The prototype confirmed this.

New rule: **if all connections of the pool have failed, a new connection is used at once, without a test**, as at startup. Its first data packet creates the client on the server. No extra answer is needed.

This also fixes a defect in the current version, independent of keys: if all ports chosen at startup are blocked, the client never recovers (reproduced: no packet in 40 s, with 1 and with 4 connections). With the new rule it took 6 s.

A connection with a fixed port in `--out-addr` cannot be replaced and is not checked today. It is now checked like the others. When it has failed, it keeps its socket and takes the key of the current minute.

## 3. Open Questions

How each scenario is handled is **not decided**. The scenarios will be discussed one by one, and the texts below are proposals. Scenarios 1–4 were named by the user, 5–10 were added. "Answers" are packets the server sends in addition to data. Times are from the prototype, with traffic running.

| # | Scenario | Proposed handling | Answers | Interruption | State |
|---|---|---|---|---|---|
| 1 | Server just started, no connections | It listens and sends nothing. The first data packet of a client is found by the current minutes, creates the client, and puts its minute in the list | 0 | None | Open |
| 2 | Client with 4 connections | All are used from the start, normally with the same key. The server finds it at the first trial | 0 while data flows both ways | None | Open |
| 3 | Roaming: source IP or port changes | The key is in the list whatever the address is, and the session ID identifies the client. Replies go to the new address with the next packet. If the device changes its network and its old sockets stop working, all connections fail and are replaced (2.4) | 0; 0–1 per connection if the sockets stop working | Changed port: 2 of about 2000 packets lost. Dead sockets: up to about 12.5 s as in 2.3, not tested | Open |
| 4 | Lifetime ends | The new connection gets the key of its minute, is tested, and takes over the slot. The old one receives for 10 more seconds with its own key | 1 | None | Open |
| 5 | Server restart while clients run | Connections opened less than 5 minutes ago are found by the current minutes. Packets of older ones are dropped silently; the client finds them failed and opens new ones (2.4) | 0; 0–1 per older connection | None after the start; 7–9 s for older connections | **Open, least settled** |
| 6 | A connection fails, for example a blocked port | Others carry the traffic; it is replaced after a test. With one connection, see 2.4 | 1 | None with 4 connections and enough FEC, else as in 2.3 | Open |
| 7 | Traffic resumes after a long idle time | Up to an hour, the minute is still in the list. Later as in 5 | 0; 0–1 per connection after more than an hour | None; 7–9 s after more than an hour | **Open, least settled** |
| 8 | Wrong or jumping clock | Open connections keep their key. New ones need clocks that agree within 5 minutes, see section 4 | 0 | Until the clock is corrected | Open |
| 9 | Scans, garbage, recorded packets | No key fits: dropped as `drop.invalid`, after at most 267 trials, about 1.3 µs. Recorded packets of a known client: dropped as `drop.replay`. Of an unknown client: a probe is ignored; a data packet no older than about 5 minutes can create an unused client entry, and WireGuard drops the content | 0 | None | Open |
| 10 | Client restart | New session ID, new connections, key of the current minute. The old entry times out | 0 | None after the start | Open |

Questions to settle for the two least settled ones. The server has no record of the key and has to stay quiet, so only the client can notice and recover:

- **5:** Is an interruption of 7–9 s acceptable for connections older than 5 minutes? With a lifetime of 30–60 s they do not occur.
- **7:** Is one hour the right time to keep a minute in the list? Alternatively, the client could open new connections at once when traffic resumes after a long pause, which avoids the interruption but uses them untested.

## 4. Clocks

Both ends must know the time, but only when a connection is opened.

- Differences up to 5 minutes always work. The prototype ran without loss at 290 s in either direction. Time zones do not matter.
- With a larger difference, the server drops everything and the tunnel does not come up (confirmed at 420 s). Nothing tells the client why, because the server stays quiet. The client's warning about failed connections therefore mentions the clock.
- When the clock is corrected later, the next replacement of the failed connections uses the right time. No restart is needed.
- A clock that jumps while the tunnel runs does not affect open connections: their minutes are in the server's list. New connections need clocks that agree again.
- Devices without a battery-backed clock, such as many routers, need NTP that does not go through the tunnel.

## 5. Limits

- Someone who knows the packet format can compute the key of a minute from captured packets, and read or forge the outer layer of connections opened in that minute. `-k` and other keys do not follow from it, provided that `-k` is random, for example 32 hex digits.
- An observer still sees packet sizes, timing, the addresses, and that all bytes look random.
- Both ends must be upgraded together. The new version cannot talk to the present one.
- Without `-k`, or with `--disable-xor`, there are no connection keys, as today.

## 6. Implementation Guide

| Finding | Where | Consequence |
|---|---|---|
| The key is a string that ends at the first zero byte | `encrypt_0()`, `decrypt_0()` in `packet.cpp` | Connection keys can contain zero bytes; use the fixed length of 32 |
| A packet is encoded before its slot's connection is chosen | `my_send()` | Choose the connection first. Queued packets then get the key of the connection they really leave on |
| Control packets and probe replies name a socket or address, not a slot | `dest_t` | Add the minute to `dest_t`. A reply to a probe uses the probe's minute |
| `tick()` returns early for a fixed source port | `client_pool.cpp` | Needed for the rule in 2.4 |
| `get_current_time()` is monotonic | `common.cpp` | Use `time()` for the minute |
| There is no hash function in the project | - | Add a small SHA-256 and HMAC without a library, checked with RFC 4231. Cache keys by minute |

The test `stale` in `tools/pool_test.py` expects connections to stay `failed` while everything is blocked. With 2.4 they alternate between `in use` and `failed`; the test has to follow. Tests that craft packets need the new key.

The prototype used a simple hash instead of HMAC and is not part of the repository. HMAC runs once per minute in use, so the results do not depend on it.

## 7. Other Schemes Considered

| Scheme | Why not |
|---|---|
| Shared key changed by time slot | Dropped by the user: the key should live as long as the connection |
| A: key from a random value sent in the probe | The server has to remember it per connection, and recovery needs a probe and its answer |
| B: key per packet from the random IV | Needs no clock and no state, but one HMAC per packet. Remains the alternative if clocks turn out to be a problem |
| QUIC as the transport | Set aside by the user for now (2026-12-31). Its handshake conflicts with the quiet server, and its congestion control works against FEC |

### Scheme D: Header and Payload with Separate Keys

Recorded on 2026-12-31 at the user's request, next to scheme C. **It is not decided whether D replaces C.** Sections 1–6 describe C. D was checked against the source code and with a throwaway prototype on the same day; the result is at the end of this section.

| Part of the packet | Key |
|---|---|
| Header, with a new key number of about 2–4 bytes | Header key: fixed, derived from `-k`. The server can always read the header |
| Payload | Connection key = HMAC-SHA256(`-k`, client ID + key number). A new connection takes a new key number |

Both parts stay XOR obfuscation, and strict encryption stays with WireGuard. There is no handshake, so the server stays as quiet as with C.

| Compared with C | |
|---|---|
| Gains | No trial of keys and no list of minutes. No dependence on clocks, so scenario 8 goes away. In scenarios 5 and 7, the first data packet is recognized, however old the connection is |
| Costs | One more key and coding step. The header key never changes, see "Visible patterns" below. After a server restart, recorded packets of any age can create an unused client entry, not only those of the last 5 minutes |
| Independent of the scheme | The probing rules in 2.3, and the rule in 2.4: its defect with blocked ports at startup exists without connection keys |

**Proposed byte layout, not decided.** The order of the parts stays as it is today, with the IV at the end of the packet. The key number was meant to be added to the header; see below for a place that costs no bytes.

```text
[header, with key number] [data] [CRC32] [IV, 4-32 bytes] [IV length, 1 byte]
```

| Part | XOR with |
|---|---|
| Header | IV and header key |
| Data and CRC32 | The same IV and the connection key |
| IV and IV length | Header key |

How the IV is generated does not change: random content and random length for every packet. It makes constant header fields such as the client ID look different in each packet. It is not a secret and adds no encryption strength.

The receiver:

1. Reads the IV length and the IV with the header key.
2. Decodes the header with the IV and the header key, and drops the packet if the header is invalid.
3. Calculates the connection key from the client ID and the key number, or takes it from a cache.
4. Decodes data and CRC32 with the IV and the connection key, and checks the CRC32. Until then, the header is not verified and must not change any state.

### Scheme D: Feasibility

**D is feasible, and needs less than C: no clock, no trials, no list of minutes.** Three changes to the layout above are proposed (marked 1–3 below).

**Fit with the code**

| Finding | Where | Consequence |
|---|---|---|
| Any data packet with an unknown client ID creates the client | `local_listen_cb()` in `tunnel_server.cpp` | With D the server can decode every data packet of its clients at any time, so nothing has to be rebuilt after a restart or a long pause. That the server ignores probes of unknown clients does no harm here |
| The packet number has 8 bytes, but must be below 2^48 | `max_packet_number` in `packet.h` | **(1)** Two bytes are always zero. The key number fits there, and packets do not grow. The client counts its connections; the number starts again after 65536 connections, about 8 days with 4 connections of 30–60 s, which does no harm |
| Decoding does the whole packet with one key, then reads the header | `de_cook()`, `get_session_header()` | Header first, then the rest. `do_cook()` and `de_cook()` need to know the header |
| A packet is encoded before its connection is chosen | `my_send()` | Choose the connection first, as for C |
| Probe replies and control packets name an address or socket | `dest_t` | Add the key number, as C needs the minute |
| No hash function | - | HMAC-SHA256, as for C |

The server stores the key number per slot for its replies. Keys are cached; a cache miss costs one HMAC.

**Recovery, measured with traffic running**

| Scenario | C | D |
|---|---|---|
| 3 Changed source port | No interruption | No interruption |
| 5 Server restart, old connections, 1 or 4 | 7–9 s | None after the start |
| 5 The same with a fixed source port | 7 s | None after the start |
| 7 Long pause, server has forgotten the client | 7–9 s | None |
| 8 Wrong clock | Down until corrected | Not affected |

D recovers without the rules in 2.3 and 2.4. They are still useful: 2.3 keeps the server quiet, and without 2.4 a client whose first ports are all blocked never recovers, with D as with the present version. If many ports are blocked, 2.4 can need several attempts of about 5 s each.

**Visible patterns.** XOR with an IV that is sent along leaves patterns that can be found without knowing the format. 400000 packets of one client were encoded:

| Pattern | Today | C | D as above | D with (2) and (3) |
|---|---|---|---|---|
| Last byte (IV length) of packets with the same content size and total size | Always the same | The same for one minute | Always the same | All 256 values |
| A client ID byte XOR the IV byte that masks it, packets of one size | Always the same | The same for one minute | Always the same, over all connections of a client | No pattern |

The sample captures of the old version show the first one too: the last byte of all tunnel packets is below 128. With D as above, the header patterns would link the connections of one client for as long as it runs, which is weaker than C. Two changes remove them:

- **(2)** The IV length is also XORed with the last byte of the IV, which has a fixed place.
- **(3)** The header is not XORed with the fixed header key, but with HMAC-SHA256(header key, IV), which is different for every packet.

(2) costs nothing and is worth having with every scheme. Patterns in the payload remain: WireGuard's own header has constant bytes. With D they last for one connection, with C for one minute.

**Cost on the development machine, 1300 bytes of payload**

| | Encode | Decode |
|---|---|---|
| Today | 2.8–3.0 µs | 2.4–2.7 µs |
| C | 2.3 µs | 2.3 µs |
| D without (3) | 2.4 µs | 2.9 µs |
| D with (3), simple HMAC without optimization | 3.8 µs | 4.3 µs |

At 15000 packets per second, (3) takes about 2% of one core per direction here. Slow routers were not measured. Garbage is dropped in about 0.2 µs. 330 of 2 million random packets reached the CRC32 check, and none passed it.

**What D does not solve.** After a server restart, or once the server has forgotten a client, a recorded data packet of any age can create an unused client entry, as today; C limits this to about 5 minutes. The server still sends no answer to it. Packet sizes and timing stay visible, as with every scheme.

**Tests.** The connection pool tests that do not craft packets passed with D, except `blocked_ports`, which also fails at random with the present version. Not tested: WireGuard inside, real networks, routers.

To settle if D is chosen: changes (1) to (3).

## 8. Decisions

Decided by the user on 2026-12-31: obfuscation only; the key belongs to the connection and is calculated from `-k` and the time of opening; the server stays as quiet as possible, without handshake or negotiation.

Proposed, not decided: the handling of all scenarios in section 3, steps of one minute, 5 minutes of tolerance, one hour in the list, always on without an option, the probing rules in 2.3, and the rule in 2.4.

## 9. Later Extensions

Planned by the user, but not part of this work (decided on 2026-12-31: this scheme comes first):

- **Central management.** A controller could distribute the master key. Connection keys would still be calculated from it and the time.
- **Direct connections between clients** (hole punching, as in DMVPN). They need their own design.

## 10. Acceptance Criteria

- [ ] Every scenario in section 3 has a test in `tools/pool_test.py`, except a change of the network if it cannot be simulated.
- [ ] Connections opened in different minutes use different keys; keys with zero bytes work.
- [ ] With data in both directions the server sends no probe replies except one per tested connection.
- [ ] Blocking either direction of the only connection is detected within 12.5 seconds, also while the server keeps sending.
- [ ] After a restart of the server, connections older than 5 minutes recover, with 1 and 4 connections and with a fixed source port.
- [ ] A client whose first ports are all blocked recovers.
- [ ] The server never answers garbage, recorded packets, or packets with a wrong key.
- [ ] HMAC-SHA256 passes the RFC 4231 test vectors.
- [ ] CPU use at the same packet rate is not noticeably higher than before.
- [ ] `-h`, `README.md` and `doc/README.zh-cn.md` describe the need for correct clocks.
