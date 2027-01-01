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
| 3, changed port or address | `replay`, `rotate`. With WireGuard (below): the public address changes, and the link is down for 20 s. A client whose own sockets die is not simulated |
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

### With WireGuard Inside

Done on 2027-01-01 with 4 connections, lifetime 30–60 s, `-f20:10`, WireGuard MTU 1420. The scripts are not part of the repository.

A virtual machine with Linux 6.8 (WireGuard of the kernel, `netem`), a client behind a NAT router and a server, 40 ms round trip:

| Test | Result |
|---|---|
| 75 s with replacements; `conns kill` | No ping lost; WireGuard on the server sees no change of the endpoint |
| 1%, 5% and 10% random loss each way; 10% reordered and 2% duplicated | No loss inside the tunnel at 4 Mbit/s |
| Bursts of loss | 0.4% lost |
| One of 4 ports blocked, in either direction | No ping lost |
| All 4 ports in use blocked | 8.7 s outage |
| 1 connection, its port blocked | 9.7 s outage |
| Public address of the client changes | 0.3 s gap |
| Link down for 20 s | Traffic goes on 0.3 s after it is back |
| Restart of server or client | 0.3 s gap |

The same worked with IPv6. The emulated machine is slow: with two or three of them at once, or with traffic in both directions, packets were lost in its receive buffers, with the version before this one as well. Such runs are not counted above.

Without emulation (`wireguard-go`), on loopback:

| Test | Result |
|---|---|
| 8 minutes, 5 Mbit/s in each direction, 1% loss each way | 43 replacements, 0 of 461544 packets and 0 of 9600 pings lost, memory stable at 12 MB |
| TCP, no limit, 1% loss each way | About 650 Mbit/s |

With `-f20:10`, a group gets 10 redundant packets even if it holds only one or two. At 2 Mbit/s, the tunnel sent about 12 times as many packets as WireGuard. This is not new, but may matter on a slow router.

### 32-bit and Big-Endian

Builds for MIPS (big-endian), MIPSel and ARM pass the unit test in QEMU. As clients they worked with an x86 server in the tests `keys` and `one_way_options`.

Not tested:

- The user's routers, in particular their CPU load.
- Real networks.
- Windows, macOS and FreeBSD builds.
- The restart of the key numbers after 65535 connections in a running client. It follows from the 16-bit counter.
