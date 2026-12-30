# User Story: Port Hopping, Phase 2 — Client Changes Destination and Source Port

Status: draft for review. Requires `port-hopping-phase1-multi-listen.md` (done) and `client-session.md`.

## 1. User Story

As an administrator running a UDPspeeder2 client,

I want the client to change both the server port it sends to and its own source port from time to time,

So that no single UDP flow lives long enough to be throttled or blocked, and a blocked port is left automatically, without interrupting WireGuard inside the tunnel.

## 2. Background

- Phase 1 lets the server listen on many addresses and ports. The client still sends to the one address given with `-r`, from one socket that is opened at startup and never replaced (`tunnel_client_event_loop()`).
- Changing the source port needs `client-session.md`; without it, every hop would look like a new client.
- No synchronization between client and server is needed. The server listens on all its ports all the time, and answers wherever the client's latest packets come from.

What hopping does not hide: all flows still go between the same two IP addresses. It helps against limits and blocks per port or per flow, not against those per IP address.

### Scope

In scope: client options for several server addresses and ports, timed hopping, hopping away from a dead port.

Out of scope: hopping started by the server, changing the port list at runtime, several connections at the same time (`multi-connection.md`), domain names as server address.

## 3. Workflow

### 3.1 Options (Client Only)

```text
--server-address <ip>          Server IP address. Can be given multiple times.
--server-port <port|from-to>   Server port or port range. Can be given multiple times.
--hop-interval <min>[-<max>]   Seconds between hops, for example 30-60. Turns hopping on.
--hop-mode <both|dst|src>      What a hop changes. Default: both.
```

- `--server-address` and `--server-port` follow the rules of phase 1's `--listen-address` and `--listen-port`: used together, every combination is a possible destination, `-r` becomes optional and is ignored if given. `-r ip:port` itself does not change. (`--remote-address` is already taken by an unused TUN option.)
- Without `--hop-interval`, the client picks one destination at random at startup and leaves it only if it stops working (section 3.3).
- The interval is at least 5 seconds. With a range, every hop uses a new random time in it. One fixed value is allowed, but is easier to recognize.
- `both` changes the source and destination port in one step. `dst` changes the destination and tries to keep the source port. `src` keeps the destination. `dst` with only one destination is an error; `both` with one destination changes only the source port, and says so at startup.
- These options require `--wire-format session`, and are rejected with `-s`.
- A fixed port in `--out-addr` cannot be combined with changing the source port and is rejected; port 0 is allowed.

Example, matching a server with `--listen-address 203.0.113.5 --listen-port 5000-5099`:

```text
speederv2 -c -l 127.0.0.1:3333 \
          --server-address 203.0.113.5 --server-port 5000-5099 \
          --hop-interval 30-60 --wire-format session -k <key> -f20:10
```

### 3.2 A Hop

The new flow is tested before it is used, so a hop to a blocked port does no harm:

1. Pick a random destination, different from the current one if there is more than one. Open a new socket; the system assigns a random source port.
2. Send a probe on the new socket. The server answers it on the same flow. Probes do not change where the server sends replies.
3. When the answer arrives, send all further packets on the new socket, starting with a keepalive if there is no data. The server now replies to the new address.
4. Keep receiving on the old socket for 10 seconds, or longer if `-j` or `-i` can delay packets longer, then close it.

If there is no answer after 5 probes sent 500 ms apart, the new socket is closed, the destination is avoided for 5 minutes, and another one is tried. Traffic stays on the old flow meanwhile. If every destination is being avoided, the one that failed longest ago is tried again.

When the tunnel is idle (no data in either direction for 10 seconds), the client does not hop or probe. A hop that is due happens when traffic starts again.

### 3.3 Leaving a Dead Port

- While there is traffic, the client sends a probe at random intervals of 3–7 seconds. If 5 probes in a row, 500 ms apart, get no answer, it hops at once. A flow blocked in either direction is therefore noticed in about 10 seconds.
- On a link with 20% random loss in each direction, about 0.6% of such checks fail by chance. The result is only an extra hop, which loses nothing.
- This is active whenever `--server-address`/`--server-port` or `--hop-interval` is used. With a single destination it can only change the source port.
- If the server cannot be reached at all, the client keeps sending data on its current socket and starts at most one new attempt every 5 seconds.

### 3.4 Effects to Know About

- Every hop creates a new entry in NATs and stateful firewalls. The server's firewall or cloud security group must allow the whole port range.
- With `dst`, a NAT may still change the source port. This is harmless, because the session ID identifies the client.

### 3.5 Management

Hops are written to the client's log. Showing the hopping state through `speederctl` is described in `speederctl-connections.md`; the client-side part is still a proposal.

## 4. Implementation Guide

| Finding | Where | Consequence |
|---|---|---|
| There is one `remote_fd64`, and `remote_cb` asserts that packets arrive on it | `tunnel_client.cpp` | Keep a list of sockets: current, being tested, closing. A second socket would abort the client today |
| Queued packets refer to their socket by `fd64`, and are dropped if it was closed | `my_send()`, `fd_manager` | Closing an old socket is safe; the waiting time in step 4 keeps queued packets from being lost |
| `new_connected_socket2()` exits the process if `bind` or the interface option fails, and startup asserts success | `common.cpp`, `tunnel_client.cpp` | A failed hop at runtime must log a warning and keep the old socket. The interface may be down for a moment |
| The client's `conn_info_t` is not tied to its socket | `tunnel_client.cpp` | FEC state and convs stay as they are during a hop |

- Keeping the source port in `dst` mode: reconnect the existing socket or bind a second one to the same port; decide in the implementation plan. If it fails, use a new port and log it.
- Log each hop at info level with old and new destination, source port and reason (timer or dead port); probes only at debug level.

## 5. Decisions

- `-r` keeps its format, as `-l` did in phase 1; new options are added instead.
- Hopping is decided by the client alone, at random times, without a shared schedule.
- A flow is tested before it is used.
- Hopping is off by default.

## 6. Open Questions

- Default for the interval in the documentation: 30–60 seconds proposed. (Hysteria 2 uses 30 seconds, and at least 5.)
- Whether a fixed range for source ports is needed, for clients behind a firewall with outgoing rules. Proposed: not in this phase.

## 7. Acceptance Criteria

- [ ] Existing client command lines behave as before.
- [ ] With `both`, captures show a new source and destination port after each hop, at varying times within the range. `src` and `dst` change only their part.
- [ ] During a continuous `tools/udp_test.py` run with at least 20 hops on a link without loss, no packet is lost.
- [ ] A WireGuard tunnel with a running TCP transfer survives the hops without a new handshake caused by them, and the WireGuard server sees no endpoint change.
- [ ] With part of the ports blocked by a firewall rule, hops to them fail in the test step and lose no traffic.
- [ ] When the port in use is blocked, in either direction, traffic continues on another port within about 15 seconds.
- [ ] An idle tunnel sends no probes and does not hop.
- [ ] Behind a NAT that changes the source port for every destination, the server still shows one client.
- [ ] After many hops, the number of open sockets stays constant on both ends.
- [ ] A failed socket or bind during a hop does not stop the client.
- [ ] Invalid option combinations are rejected with a clear error, in any order on the command line.
- [ ] IPv4 and IPv6 server addresses work. `-h`, `README.md` and `doc/README.zh-cn.md` are updated.
