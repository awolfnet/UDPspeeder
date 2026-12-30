# User Story: Several UDP Connections in Parallel

Status: draft for review. Requires `client-session.md`. Uses the destinations, probes and hopping of `port-hopping-phase2-client-hop.md`.

## 1. User Story

As an administrator running a UDPspeeder2 client,

I want the client to open several UDP connections to the server and spread the tunnel's packets over all of them at the same time,

So that:

1. QoS limits on a single UDP flow no longer limit the whole tunnel.
2. The packets of the upper layer are split up and sent over different connections.
3. Consecutive packet loss on one connection does not hit consecutive packets of the tunnel.
4. Throughput increases moderately by using the connections in parallel.
5. Traffic is balanced over the connections, like a load balancer.

## 2. Background

Today all traffic of a client uses one socket. With WireGuard inside, the inner traffic is also a single UDP flow: WireGuard uses one socket for everything. Assigning inner flows to connections would therefore put all traffic on one connection. The packets themselves must be spread.

How this story meets the goals:

| Goal | How | Limits |
|---|---|---|
| 1. QoS per flow | Each connection is a separate flow with its own share of the traffic; hopping can renew them | No help against limits per IP address |
| 2. Splitting packets | In FEC mode 0, upper-layer packets are cut into shards, and the shards of one group go to different connections | Mode 1 spreads whole packets but never cuts them |
| 3. Consecutive loss | A burst on one connection is spread over several FEC groups (section 3.2) | No help if one congested link drops packets of all connections at the same time |
| 4. Throughput | Up to the sum of the limits of the connections | See the next table |
| 5. Load balancing | Packets are given to the working connections in turn, so each carries the same share; a failed one gets none (sections 3.2 and 3.4) | A slow or lossy connection that still works keeps its full share (section 6) |

When throughput improves and when it does not:

| Limit | Effect of N connections |
|---|---|
| Per UDP flow or per port | Up to about N times the throughput |
| Per IP address, or the capacity of the line | None |
| CPU of UDPspeeder2 (one thread) | None |

### Scope

In scope: several connections of one client to one server, in both directions.

Out of scope: several servers, several client IP addresses or network interfaces at once (see section 5), weights by speed, sending copies of a packet on more than one connection.

## 3. Workflow

### 3.1 Option (Client Only)

```text
--connections <n>     Number of parallel UDP connections, 1-16. Default: 1.
```

- Rejected with `-s`. The server needs no option and follows the client.
- Each connection has its own source port. Destinations are chosen at random from `--server-address`/`--server-port`, all different as long as there are enough. With `-r`, all connections go to the same server port from different source ports.
- With `--hop-interval`, every connection hops on its own random timer, so they do not all change at once.

Example:

```text
speederv2 -c -l 127.0.0.1:3333 \
          --server-address 203.0.113.5 --server-port 5000-5099 \
          --connections 4 --hop-interval 30-60 \
          -k <key> -f20:10
```

### 3.2 Spreading Packets

There is still one FEC encoder and one decoder per direction. The packets the encoder outputs are given to the connections in turn, one packet each, and the turn continues from one FEC group to the next.

This makes FEC work across the connections: when a connection fails, every group loses only its share, which redundancy can repair. If whole groups were given to a connection, its groups would be lost completely.

A group of x data and y redundant packets survives the loss of one of N connections if y is at least (x+y)/N, rounded up. For the default `-f20:10` and a full group:

| Connections | Packets lost with one connection | Repaired (up to 10) |
|---|---|---|
| 2 | 15 | No |
| 3 | 10 | Yes, with nothing left for other loss |
| 4 | 8 | Yes, with 2 left |
| 8 | 4 | Yes, with 6 left |

The same applies to consecutive loss. If one connection loses 20 packets in a row, a single-connection tunnel can lose 20 packets of one group, which `-f20:10` cannot repair. With 4 connections, no group loses more than 8 of them, so all are repaired.

The client logs a warning at startup if the FEC settings cannot cover the loss of one connection.

### 3.3 Server to Client

- The server spreads its packets in the same way over the connections of the client that are in use: those it received a valid packet on in the last 15 seconds.
- If there is none, it uses the connection it heard from last. An idle tunnel then behaves as it does today.

### 3.4 Failing Connections

- Each connection is probed as in section 3.3 of the hopping story: at random intervals of 3–7 seconds while there is traffic. This also keeps it known to the server, and its NAT entry open.
- A connection that fails gets no more data at once, as long as another one works. It is replaced by a tested new one and then used again.
- If all fail, the client keeps sending on all of them in turn while it looks for working destinations.
- At startup, packets go to all connections without waiting for the probes.

For up to about 10 seconds before the failure is noticed, FEC has to cover the loss. The server may keep using the failed connection for up to 15 seconds.

### 3.5 Packet Order

Connections may have different delays, so packets can arrive in a different order.

- FEC is not affected: the decoder already accepts the packets of a group in any order, and several groups at the same time.
- WireGuard accepts reordering within about 8000 packets.
- TCP inside the tunnel may take strong reordering for loss and slow down. In mode 0, a group is delivered once enough of its packets have arrived, which hides reordering inside the group. Mode 1 passes data packets on at once, so all reordering is visible. Mode 0 is also the only one that splits packets (goal 2). **Mode 0 is recommended with several connections.**
- No reordering buffer is added in this phase, because it would add delay to all traffic. Connections between the same two hosts usually have similar delays. Measurements decide whether one is needed later.
- The decoder keeps the last 2000 packets (`--decode-buf`). At 15000 packets per second, about 100 Mbit/s of data with `-f20:10`, that is about 130 ms. Delay differences beyond this lose groups; at high rates the value must be raised.

### 3.6 Management

- `speederctl client list` still shows one row per client, whatever its number of connections. `max_conn_num` counts clients, not connections, and memory use per client hardly changes.
- `client show` lists the connections with their state and counters. See `speederctl-connections.md`.
- `status` counts each packet on the listen address it really uses.
- The client writes per-connection counters to its log with `--report`.

## 4. Implementation Guide

| Finding | Where | Consequence |
|---|---|---|
| All packets of an encoder output go to one `dest_t` | the send loops in `tunnel_client.cpp` and `tunnel_server.cpp`, including the `debug_force_flush_fec` ones | Choose the connection per packet inside the loop, through one common function for both ends |
| `conn_info_t` holds one `local_listen_fd` and one `addr` | `connection.h` | The server needs a small table of up to 16 connection addresses per client |
| TX counters of a listen address are updated through one pointer per client, before the destination is chosen | `from_normal_to_fec()` in `misc.cpp` | FEC TX must be counted where the connection is chosen. Update section 3.3 of `server-status-query.md` accordingly |

- Spreading is a counter and a table lookup; no search and no allocation per packet.
- A connection index above 15 is dropped as malformed.
- Test with different delays and loss per connection, for example `tc netem` with filters on the port.

## 5. Possible Later Extension: Several IP Addresses

Not required for this version, but the design must not prevent it. Checked on 2026-12-31:

| Case | Status |
|---|---|
| Server with several IPs | Covered by this version: `--listen-address` on the server and `--server-address` on the client can be given several times. All addresses must reach the same server process, because the FEC state is kept there |
| Client with several IPs, for example two lines | The packet format and the server need no change. A client is identified by its session ID, and each connection has its own index and its own address on the server, whatever its IP or address family |

What a later story would have to add for several client IPs:

- A client option for several source addresses or interfaces, and a rule for assigning connections to them. `--out-addr` and `--out-interface` accept only one today. The operating system also needs a route for each source address.
- With several server IPs, a rule that spreads connections evenly over the IPs. This version picks destinations at random, so several connections may share an IP.
- Unequal shares. Lines with different speed or loss make equal shares inefficient.
- A closer look at reordering. Different lines can differ much more in delay than ports on one line. The limits are the decoder buffer (about 130 ms at 15000 packets per second, adjustable with `--decode-buf`) and the window for packet numbers (8192 packets, about 550 ms at the same rate).

To keep this possible, the implementation must not assume that all connections of a client share one source IP, one address family or one listen address.

## 6. Decisions

- "Several connections" means several UDP flows of one client process (confirmed on 2026-12-31).
- The goals in section 1 were set on 2026-12-31. Because of goals 2 and 3, the packets of one FEC group are spread over the connections; whole groups are never assigned to one connection.
- The first version gives every working connection an equal share (decided on 2026-12-31). Moving traffic away from connections with more loss is left for later, after measuring the first version. It needs the receiver to report the loss of each connection to the sender, in both directions.
- One FEC encoder and decoder for all connections, not one per connection.

## 7. Open Questions

- The maximum of 16 connections, and 4 as the recommended value.

## 8. Acceptance Criteria

- [ ] Without `--connections`, or with 1, the client uses one connection.
- [ ] With `--connections 4`, captures show 4 flows with different source ports and nearly the same number of packets, in both directions.
- [ ] The server shows one client, and the `-r` target sees one source port for one WireGuard flow.
- [ ] With each flow limited to a fixed rate, 4 connections reach clearly more than one; the measured numbers are documented.
- [ ] With `-f20:10` and 4 connections, blocking one of them loses no original packet on a link without other loss, and the connection is replaced.
- [ ] With `-f20:10`, mode 0, full groups and 4 connections, dropping 20 consecutive packets on one of them loses no original packet; the same test with 1 connection is documented for comparison.
- [ ] In mode 0, captures show the shards of one FEC group on all 4 connections.
- [ ] After the replacement, all 4 connections carry traffic again.
- [ ] Hopping and several connections work together for at least an hour, without lost clients or growing numbers of sockets.
- [ ] TCP throughput through WireGuard is measured in mode 0 and mode 1 with 0, 10 and 50 ms delay difference, and the results are documented.
- [ ] Per-connection and per-listen-address counters match the captured packets.
- [ ] Forwarding CPU use with 4 connections is not noticeably higher than with 1 at the same packet rate.
- [ ] `-h`, `README.md` and `doc/README.zh-cn.md` are updated.
