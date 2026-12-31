# Implementation: A Key per Connection, Quiet Server, conns Commands

Implements `userstory/key-rotation.md` and the additions of 2027-01-01 to `userstory/speederctl-connections.md`. Builds on `client-connection-pool.md`.

## 1. Where Things Are

| Part | Code |
|---|---|
| SipHash, keys, header mask | `packet_key.h`, `packet_key.cpp` |
| Encoding and decoding, header with key number | `do_cook()`, `de_cook()`, `my_send()` in `packet.cpp` |
| Probing rules, untested new connections, keepalives | `client_pool.h`, `client_pool.cpp` |
| Packet types `0x81` and `0x82`, key number of a slot, killed connections | `server_slot_t` in `connection.h`, `tunnel_server.cpp` |
| Options and their checks | `misc.cpp` |
| `conns list`, `conns kill`, new columns | `mgmt.cpp` |

## 2. Decisions Made During the Implementation

| Decision | Reason |
|---|---|
| Connection keys are kept in a table of 1024 entries, and calculated again when another key took the entry | No state per connection has to be maintained; both keys of a slot are available while an old connection drains |
| The header key is lined up with the end of the packet | The IV length can be read before the length of the IV is known |
| The client sends a keepalive every 5 s on connections that only receive | Without the regular probes, the server would stop using such connections after 15 s. Found by the test `only_down` |
| A killed connection is remembered in its slot, by key number | Nothing grows, and it goes away with the client |
| After a kill, only a packet with a higher number than any earlier one of the slot can take the slot | A late packet of the connection that had the slot before would otherwise end the kill |

## 3. Tests

`./speederv2 --unit-test` covers the published SipHash vectors, the header and the two patterns of section 5.1 in the story. `tools/pool_test.py` has new tests: `restart_*`, `keys`, `quiet_*`, `first_blocked`, `only_down`, `one_way_*` and `conns_*`.

| Scenario in the story | Test |
|---|---|
| 1, 2, 4 | `keys`, `quiet_busy`, `quiet_lifetime`, `rotate` |
| 3, changed port or address | `replay`, `rotate`. A change of the network with dead sockets is not simulated |
| 5, 10 | `restart_1`, `restart_4`, `restart_fixed`, `server_restart` |
| 6 | `blocked_up`, `blocked_down`, `one_of_four`, `one_way_*`, `first_blocked` |
| 7 | `idle`, `quiet_sparse` |
| 8 | None. The clock is not used |
| 9 | `malformed`, `replay`, `wrong_key` |

All 34 tests passed on 2027-01-01, on loopback. Some results:

| Test | Result |
|---|---|
| 4 connections, lifetime 5–7 s | 26 replacements, 0 of 32856 packets lost |
| 4 connections, `-f20:10`, one blocked | 0 of 47628 lost |
| Server restart, 1 and 4 connections, and with a fixed source port | Traffic goes on at once |
| Data in both directions, or one small packet every 4 s with its answer | No probe replies |
| Way to the server blocked, while the server goes on sending | Detected and replaced after 11.9 s with the defaults, 3.6 s with shorter values |
| All ports chosen at the start blocked | Traffic after 8.1–9.6 s in two runs |
| `conns kill` for one of 4 connections, `-f20:10` | Replaced after 6.1–8.9 s in several runs, no packet lost |
| `conns kill` with a fixed source port | The connection works again after 60 s |

CPU time for 12 s at 5000 packets/s of 1200 bytes with 4 connections, two runs, no packet lost:

| | Client | Server |
|---|---|---|
| Before | 1.72 / 1.68 s | 1.54 / 1.53 s |
| After | 1.63 / 1.59 s | 1.44 / 1.41 s |

23 of the tests and the unit test were also run with AddressSanitizer, 12 of them and the unit test also with UndefinedBehaviorSanitizer set to stop at the first finding. There were none. The makefile and CMake builds work on Linux.

Not tested:

- The user's routers, and any 32-bit or big-endian machine.
- WireGuard inside the tunnel, real networks, IPv6 (the kernel used does not have it).
- Windows, macOS and FreeBSD builds.
- The restart of the key numbers after 65535 connections in a running client. It follows from the 16-bit counter.
