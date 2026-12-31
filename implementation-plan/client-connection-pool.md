# Implementation: Client Sessions, Connection Pool and speederctl Support

Implements `userstory/client-session.md`, `userstory/connection-pool.md` and `userstory/speederctl-connections.md`.

The packet keys and the probing rules were changed later, see `key-rotation.md`. The results below are those of the version of 2026-12-30.

## 1. Where Things Are

| Part | Code |
|---|---|
| Packet header, encoding and decoding | `packet.h`, `put_session_header()`, `get_session_header()`, `my_send()` in `packet.cpp` |
| Session table, slots of a client, replay window | `connection.h`, `connection.cpp` |
| Client pool: lifetimes, probes, replacement, avoided destinations | `client_pool.h`, `client_pool.cpp` |
| Receiving, address changes, probe replies on the server | `tunnel_server.cpp` |
| Options and their checks, startup warnings | `misc.cpp` |
| `status` on a client, slot rows, new counters | `mgmt.cpp` |

## 2. Decisions Made During the Implementation

| Decision | Reason |
|---|---|
| Packets are queued with session ID and slot (`type_slot`). Packet number, socket and address are chosen in `my_send()`, when the packet leaves | Numbers follow the real sending order. Packets delayed by `-j` or `-i` leave on the slot's current connection, also after its replacement |
| `conn_manager_t` looks clients up by ID for every queued packet instead of keeping pointers | A client can be removed while its packets are queued |
| The pool runs from one timer every 0.1 s, not from timers per connection | One place decides about all states; an idle pool costs nothing noticeable |
| Session IDs come from the operating system, port and lifetime choices from the existing generator | Only the ID must not repeat |
| Only a data packet creates a client | A keepalive or probe after `client kill` must not bring back an empty client |

## 3. Tests

`./speederv2 --unit-test` covers the header and the replay window. `tools/pool_test.py` runs real processes, each test in its own network namespace (Linux, root, `iptables`):

```text
python3 tools/pool_test.py           # all, about 80 seconds
python3 tools/pool_test.py --list
```

Results on 2026-12-30, on loopback:

| Test | Result |
|---|---|
| 4 connections, lifetime 5–7 s, 38 s | 26 replacements, 0 of 32866 packets lost, slots within 2% of each other in both directions |
| One connection, port blocked | Traffic back after 4–5 s, towards the server or the client |
| 4 connections, `-f20:10`, one blocked | 0 of 47608 lost |
| 20 consecutive packets dropped on one connection, 10 times | 4 connections: 0 of 17582 lost. 1 connection: 200 of 17577 lost |
| 20% random loss in each direction, `-f20:20`, 4 connections | 0 of 15000 lost |
| 500 packets/s allowed per flow, 1500 sent, no FEC | 1 connection: 4.9 Mbit/s. 4 connections: 14.4 Mbit/s, everything sent |
| CPU time for 12 s at 5000 packets/s of 1200 bytes, client / server | 1 connection: 1.91 / 1.77 s. 4 connections: 2.00 / 1.77 s |
| 4 connections, lifetime 5–10 s, 9 minutes at 1000 packets/s | 289 replacements, 0 of 550707 lost, number of sockets and memory stable |

The tests were also run with AddressSanitizer and UndefinedBehaviorSanitizer. The makefile and CMake builds work on Linux.

Not tested, because the environment did not have what is needed:

- WireGuard inside the tunnel, and TCP through it with different delays per connection.
- IPv6 addresses. `tools/pool_test.py variants` tests them where the kernel has IPv6.
- Windows, macOS and FreeBSD builds.
- A run of an hour or more, and a comparison of the counters with a capture.
- Real networks with limits per flow.
