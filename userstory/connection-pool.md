# User Story: Client Connection Pool — Parallel Connections with a Limited Lifetime

Status: implemented, see `implementation-plan/client-connection-pool.md` for what was tested. Requires `port-hopping-phase1-multi-listen.md` and `client-session.md`. This is the client side of port hopping (its phase 2) and also covers several parallel connections: both are one thing, a pool of connections that are replaced when their lifetime ends.

## 1. User Story

As an administrator running a UDPspeeder2 client,

I want the client to keep a pool of UDP connections to the server, use all of them at the same time, and replace each one when its lifetime ends or it stops working,

So that:

1. Source and destination ports keep changing, and no single UDP flow lives long enough to be throttled or blocked.
2. QoS limits on a single flow no longer limit the whole tunnel.
3. The packets of the upper layer are split up and sent over different connections.
4. Consecutive packet loss on one connection does not hit consecutive packets of the tunnel.
5. Throughput increases moderately by using the connections in parallel.
6. Traffic is balanced over the connections, like a load balancer.

WireGuard inside the tunnel must not notice that connections are replaced.

## 2. Background

Today the client opens one socket at startup, sends everything to the one address given with `-r`, and never replaces the socket. With WireGuard inside, the inner traffic is a single UDP flow, so assigning inner flows to connections would put all traffic on one connection. The packets themselves must be spread.

How the goals are met:

| Goal | How | Limits |
|---|---|---|
| 1. Changing ports | A new connection has a new random source port and a new random destination | All flows still go between the same IP addresses |
| 2. QoS per flow | Each connection is a separate flow with its share of the traffic | No help against limits per IP address |
| 3. Splitting packets | In FEC mode 0, upper-layer packets are cut into shards, and the shards of one group go to different connections | Mode 1 spreads whole packets but never cuts them |
| 4. Consecutive loss | A burst on one connection is spread over several FEC groups (section 3.4) | No help if one congested link drops packets of all connections at the same time |
| 5. Throughput | Up to about the sum of the limits of the connections | None if the limit is per IP address, the capacity of the line, or the CPU (one thread) |
| 6. Load balancing | Packets are given to the working connections in turn; a failed one gets none | A slow or lossy connection that still works keeps its full share |

### Scope

In scope: the pool, its options, replacement by time and on failure, spreading packets in both directions.

Out of scope: lifetime by traffic volume and several client IPs (section 5), several servers, weights by speed or loss, sending copies of a packet on more than one connection, changing the options at runtime, domain names as server address.

### Terms

| Term | Meaning |
|---|---|
| Pool | All connections of one client |
| Slot | A place in the pool, numbered 0–15. `--connections` sets how many there are. The number is in every packet |
| Connection | One UDP flow: a client socket and a destination. It fills a slot for its lifetime; then a new connection takes over the slot |
| Destination | One server IP:port out of the configured ones |

## 3. Workflow

### 3.1 Options (Client Only)

```text
--server-address <ip>             Server IP address. Can be given multiple times.
--server-port <port|from-to>      Server port or port range. Can be given multiple times.
--connections <n>                 Number of parallel connections, 1-16. Default: 1.
--conn-lifetime <min>[-<max>]     Lifetime of a connection in seconds, for example 30-60. Default: no limit.
```

- `--server-address` and `--server-port` follow the rules of phase 1's `--listen-address` and `--listen-port`: used together, every combination is a possible destination, `-r` becomes optional and is ignored if given. `-r ip:port` itself does not change. (`--remote-address` is already taken by an unused TUN option.)
- `--conn-lifetime` is at least 5 seconds. Every connection gets its own random lifetime within the range, so they do not all end at once. With a single value, the first lifetimes are staggered for the same reason; a range is harder to recognize.
- Without `--conn-lifetime`, a connection is replaced only if it fails.
- With `-r` or a single destination, a new connection changes only the source port.
- A fixed port in `--out-addr` allows only one connection that is never probed or replaced. It is rejected together with `--connections` above 1 or `--conn-lifetime`; port 0 is allowed.
- All four options are rejected with `-s`. The server needs no option and follows the client.

Example, matching a server with `--listen-address 203.0.113.5 --listen-port 5000-5099`:

```text
speederv2 -c -l 127.0.0.1:3333 \
          --server-address 203.0.113.5 --server-port 5000-5099 \
          --connections 4 --conn-lifetime 30-60 \
          -k <key> -f20:10
```

One connection is a pool with one slot. There is no separate logic for it.

### 3.2 Life of a Connection

```text
testing -> in use -> draining -> closed
```

| State | Sends data | Receives | Ends when |
|---|---|---|---|
| Testing | No | Yes | A probe is answered, or 5 probes 500 ms apart are not |
| In use | Yes | Yes | Its lifetime ends or it fails, and its successor is ready |
| Draining | No | Yes | 10 seconds have passed |

Replacing a connection:

1. Pick a random destination that no other connection uses, if there are enough, and that differs from the old one. Open a new socket; the system assigns a random source port.
2. Send probes. The server answers on the same flow. Probes do not change where the server sends its replies.
3. When an answer arrives, the new connection takes over the slot, starting with a keepalive if there is no data. The server now replies to its address. The old connection drains, so packets on the way are not lost. Packets that `-j` or `-i` still delay on either end are sent on the new connection.

If the test fails, the new socket is closed, the destination is avoided for 5 minutes, and another one is tried. Meanwhile the old connection stays in use past its lifetime, so trying a blocked port does no harm. If all destinations are avoided, the one that failed longest ago is tried.

A connection ends for one of these reasons. The list is open for more:

| Reason | Meaning |
|---|---|
| `time` | Its lifetime is over |
| `failed` | It stopped working (section 3.3) |

Exception at startup: all connections are used at once, without waiting for the test, so that the tunnel starts without delay.

No synchronization with the server is needed: it listens on all its ports all the time.

### 3.3 Failed Connections

- A connection is probed only if data was sent on it and nothing has confirmed it for 3–7 seconds. If 5 probes in a row, 500 ms apart, get no answer, it has failed. A flow blocked towards the client is noticed within 9.5 seconds, one towards the server within 12.5 seconds. The values can be set with options. Rules and options: `key-rotation.md`, sections 2.4 and 2.5. (The first implementation probed every connection every 3–7 seconds.)
- A connection that only receives gets a keepalive from the client every 5 seconds, so that it stays known to the server.
- A failed connection gets no more data as long as another one works, and is replaced at once. If all fail, the client keeps sending on all of them in turn while it looks for working destinations, with at most one new attempt per slot every 5 seconds. A new connection is then used at once, without a test, because the server does not answer probes of a client it does not know (`key-rotation.md`, section 2.6).
- On a link with 20% random loss in each direction, about 0.6% of the checks fail by chance. The result is only an early replacement.
- When the tunnel is idle (no data in either direction for 10 seconds), nothing is probed or replaced. What is due happens when traffic starts again.

This applies to every client, also with only `-r`. It then recovers from a dead NAT entry or a network change by opening a new socket, which it cannot do today.

### 3.4 Spreading Packets

There is one FEC encoder and one decoder per direction for the whole pool. The packets the encoder outputs are given to the connections in use in turn, one packet each, and the turn continues from one FEC group to the next. If whole groups were given to a connection, a failure would lose them completely; this way every group loses only its share, which redundancy can repair.

A group of x data and y redundant packets survives the loss of one of N connections if y is at least (x+y)/N, rounded up. For the default `-f20:10` and a full group:

| Connections | Packets lost with one connection | Repaired (up to 10) |
|---|---|---|
| 2 | 15 | No |
| 3 | 10 | Yes, with nothing left for other loss |
| 4 | 8 | Yes, with 2 left |
| 8 | 4 | Yes, with 6 left |

The same applies to consecutive loss. If one connection loses 20 packets in a row, a single-connection tunnel can lose 20 packets of one group, which `-f20:10` cannot repair. With 4 connections, no group loses more than 8 of them, so all are repaired.

With more than one connection, the client logs a warning at startup if the FEC settings cannot cover the loss of one.

### 3.5 Server to Client

- The server spreads its packets in the same way over the slots it received a valid packet on in the last 15 seconds. If there is none, it uses the one it heard from last.
- It may keep using a failed connection for up to 15 seconds. FEC has to cover that time.

### 3.6 Packet Order

Connections may have different delays, so packets can arrive in a different order.

- FEC is not affected: the decoder already accepts the packets of a group in any order, and several groups at the same time.
- WireGuard accepts reordering within about 8000 packets.
- TCP inside the tunnel may take strong reordering for loss and slow down. In mode 0, a group is delivered once enough of its packets have arrived, which hides reordering inside the group. Mode 1 passes data packets on at once, so all reordering is visible. Mode 0 is also the only one that splits packets (goal 3). **Mode 0 is recommended with several connections.**
- No reordering buffer is added, because it would delay all traffic. Connections between the same two hosts usually have similar delays. Measurements decide whether one is needed later.
- The decoder keeps the last 2000 packets (`--decode-buf`). At 15000 packets per second, about 100 Mbit/s of data with `-f20:10`, that is about 130 ms. Delay differences beyond this lose groups; at high rates the value must be raised.

### 3.7 Effects to Know About

- Every new connection creates an entry in NATs and stateful firewalls. The server's firewall or cloud security group must allow the whole port range.
- A NAT may change the source port or address. This is harmless, because the session ID identifies the client.

### 3.8 Management

- The client logs each replacement at info level with slot, old and new ports, reason and age; probes only at debug level. With `--report`, it logs counters per slot.
- `speederctl` shows the pool on both ends, see `speederctl-connections.md`. A client counts once against `max_conn_num`, and its memory use on the server hardly depends on the number of connections.

## 4. Implementation Guide

Build one pool on the client that handles all cases. The end of a lifetime, a failure, and later other reasons only trigger the same replacement.

| Finding | Where | Consequence |
|---|---|---|
| There is one `remote_fd64`, and `remote_cb` asserts that packets arrive on it | `tunnel_client.cpp` | Replace it by the pool. A second socket would abort the client today |
| All packets of an encoder output go to one `dest_t` | the send loops in `tunnel_client.cpp` and `tunnel_server.cpp`, including the `debug_force_flush_fec` ones | Choose the connection per packet inside the loop, through one common function for both ends |
| `conn_info_t` holds one `local_listen_fd` and one `addr` | `connection.h` | The server needs a table of up to 16 slots per client, each with address and listen socket |
| Queued packets refer to their socket by `fd64`, and are dropped if it was closed | `my_send()`, `fd_manager` | Queued packets must name their slot and find its connection when they are sent; otherwise a delay longer than the draining time loses them |
| `new_connected_socket2()` exits the process if `bind` or the interface option fails, and startup asserts success | `common.cpp`, `tunnel_client.cpp` | When replacing a connection, a failure must log a warning and keep the old one. The interface may be down for a moment |
| TX counters of a listen address are updated through one pointer per client, before the destination is chosen | `from_normal_to_fec()` in `misc.cpp` | FEC TX must be counted where the connection is chosen. Update section 3.3 of `server-status-query.md` accordingly |

- FEC state and convs belong to the client, not to a connection, and stay as they are.
- Spreading is a counter and a table lookup; no search and no allocation per packet.
- Count bytes and packets per connection from the start. The status output needs them, and so does a later limit by traffic.
- Do not assume that all connections of a client share one source IP, address family or listen address.
- Test with different delays and loss per connection, for example `tc netem` with filters on the port.

## 5. Possible Later Extensions

Not part of this version, but the design must leave room for them.

**Lifetime by traffic volume.** Some limits are triggered by the amount of data, so a connection could also end after, for example, 500 MB. This adds one more reason, `traffic`, and an option for a range of volumes; whichever limit is reached first ends the connection. Counting and replacement already exist.

**Several IP addresses.**

| Case | Status |
|---|---|
| Server with several IPs | Covered by this version: `--listen-address` and `--server-address` can be given several times. All addresses must reach the same server process, because the FEC state is kept there. Spreading connections evenly over the IPs, instead of at random, can be added |
| Client with several IPs, for example two lines | The packet format and the server need no change: a client is identified by its session ID, and each slot has its own address. The client needs an option for several source addresses (`--out-addr` and `--out-interface` accept one), and the operating system a route for each |

With several lines, equal shares become inefficient, and delay differences grow. The limits are the decoder buffer (section 3.6) and the window for packet numbers (8192 packets, about 550 ms at 15000 packets per second).

**Shares by quality.** Moving traffic away from connections with more loss needs the receiver to report the loss of each connection to the sender, in both directions.

## 6. Decisions

Decided on 2026-12-31:

- The documentation recommends 4 connections and a lifetime of 30–60 seconds.
- There is no option for a fixed range of source ports in this version, so a client behind a firewall must allow outgoing UDP from any port.
- Hopping and parallel connections are one feature: a pool of connections with a lifetime.
- Every working connection gets an equal share in the first version.
- "Several connections" means several UDP flows of one client process. The packets of one FEC group are spread over them; whole groups are never assigned to one connection.

Following from the design:

- There is no option for changing only the source or only the destination port. A new connection has a new source port, and a new destination if there is more than one.
- `-r` keeps its format; new options are added instead, as in phase 1.
- The client alone decides about replacements, at random times and without a shared schedule. A connection is tested before it replaces another.

## 7. Acceptance Criteria

Lifetime and replacement:

- [x] With `--conn-lifetime 30-60`, captures show a new source and destination port for each new connection, at varying times within the range.
- [x] During a continuous `tools/udp_test.py` run with at least 20 replacements on a link without loss, no packet is lost.
- [ ] A WireGuard tunnel with a running TCP transfer survives replacements without a new handshake caused by them, and the WireGuard server sees no endpoint change.
- [x] With part of the ports blocked by a firewall rule, new connections to them fail the test and lose no traffic.
- [x] With one connection, blocking its port in either direction moves traffic to another port within about 15 seconds.
- [x] With only `-r`, the client uses one connection and replaces it only when it fails.
- [x] An idle tunnel sends no probes and replaces nothing.
- [x] A failed socket or bind during a replacement does not stop the client.

Parallel connections:

- [x] With `--connections 4`, captures show 4 flows with different source ports and nearly the same number of packets, in both directions.
- [x] In mode 0, the shards of one FEC group appear on all 4 connections.
- [x] The server shows one client, and the `-r` target sees one source port for one WireGuard flow, also behind a NAT that changes source ports.
- [x] With `-f20:10` and 4 connections, blocking one of them loses no original packet on a link without other loss, and it is replaced.
- [x] With `-f20:10`, mode 0, full groups and 4 connections, dropping 20 consecutive packets on one of them loses no original packet; the same test with 1 connection is documented for comparison.
- [x] With each flow limited to a fixed rate, 4 connections reach clearly more than one; the numbers are documented.
- [ ] TCP throughput through WireGuard is measured in mode 0 and mode 1 with 0, 10 and 50 ms delay difference, and documented.

General:

- [ ] Four connections with a short lifetime run for at least an hour without lost clients or growing numbers of sockets on either end.
- [ ] Per-connection and per-listen-address counters match the captured packets.
- [x] CPU use with 4 connections is not noticeably higher than with 1 at the same packet rate.
- [x] Invalid option combinations are rejected with a clear error, in any order on the command line.
- [ ] IPv4 and IPv6 server addresses work. `-h`, `README.md` and `doc/README.zh-cn.md` are updated.
