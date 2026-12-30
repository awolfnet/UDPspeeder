# User Story: Port Hopping, Phase 1 — Server Listens on Multiple IPs and Ports

Note: the client side is specified in `connection-pool.md`. Clients are now identified by a session ID instead of their address, see `client-session.md`.

## 1. User Story

As a network administrator operating a UDPspeeder2 server,

I want the server to listen on several local IP addresses and several UDP ports at the same time, and to serve clients that arrive on any of them,

So that clients can reach the server through more than one address and port, and so that a later phase can add port hopping on the client, where the client moves its traffic between these ports to avoid per-port throttling, QoS or blocking on the path.

## 2. Background

Port hopping lets a tunnel spread its traffic over a set of server ports and change ports over time. It is delivered in phases:

| Phase | Content |
|---|---|
| 1 (this story) | The server listens on multiple IPs and multiple ports and serves clients on all of them. |
| Later | The client sends to multiple server addresses and switches between them (hopping policy, timing, synchronization). |

Today the server listens on exactly one address:

- `-l ip:port` is parsed once into the global `local_addr` (`misc.cpp`). A second `-l` silently replaces the first.
- `tunnel_server_event_loop()` creates one socket with `new_listen_socket2()` and one `ev_io` watcher calling `local_listen_cb`.
- When a client is first seen, `local_listen_cb` stores the receiving socket in `conn_info_t::local_listen_fd` and its address in `conn_info_t::local_listen_addr`. All replies to the client are sent from that socket. The fields are never updated afterwards.
- On a multi-homed host, listening on `0.0.0.0` does not guarantee that replies leave from the IP the client sent to, so a client behind a strict NAT or firewall may drop them. Binding each IP explicitly avoids this.

`conn_info_t` is already prepared for more than one listen socket: it records which socket each client uses, and `speederctl client list` already shows a listen address column (see `client-management-cli.md`, section 5.3).

### Scope

In scope:

- Server mode only (`-s`).
- A new option `--listen-address` that sets the local IP addresses to listen on, IPv4 and IPv6.
- A new option `--listen-port` that sets the local UDP ports to listen on, including port ranges.
- Receiving from and replying to clients on all listen sockets.
- Handling a client whose packets arrive on a different listen socket than before.

Out of scope, left for later phases:

- Any change to client mode (`-c`). Its behavior stays exactly as today (see section 3.5).
- Hopping policy, port schedules, time or key based port selection.
- Adding or removing listen addresses at runtime, through `--fifo` or `speederctl`.
- Listing listen sockets or per-socket statistics in `speederctl`.

### Terms

| Term | Meaning | Code |
|---|---|---|
| Listen address | One local IP:port the server receives on | today `local_addr` |
| Listen socket | The UDP socket bound to one listen address | today `local_listen_fd` in `tunnel_server_event_loop()` |
| Client | A remote peer, identified by its observed source IP:port | `conn_info_t` in `conn_manager_t` |

## 3. Workflow

### 3.1 Configuring Listen Addresses

`-l ip:port` is not changed. Its format, meaning and parsing stay exactly as today. Two new options are added:

```text
--listen-address <ip>          Local IP address to listen on. Can be given multiple times.
--listen-port <port|from-to>   Local UDP port or port range to listen on. Can be given multiple times.
```

`--listen-address`:

- Each occurrence takes one IP address, without a port. IPv4 and IPv6 can be mixed. An IPv6 address is written without brackets, for example `--listen-address 2001:db8::10`.

`--listen-port`:

- Each occurrence takes one port, for example `--listen-port 4096`, or one inclusive range, for example `--listen-port 5000-5007`.
- Ports must be within 1–65535, and in a range the start must not be greater than the end.

How the listen addresses are built:

| Given | Server listens on |
|---|---|
| Only `-l` | The `-l` address, exactly as today. |
| `--listen-address` and `--listen-port` | Every combination of each `--listen-address` IP with each `--listen-port` port. `-l` is optional; if it is also given, it is ignored completely. |
| `--listen-address` without `--listen-port` | Rejected with a clear error. |
| `--listen-port` without `--listen-address` | Rejected with a clear error. |
| None of them | Rejected, as today (`-l not found`). |

- `--listen-address` and `--listen-port` must be used together or not at all. Using only one of them is rejected with a clear error, for example `--listen-address and --listen-port must be used together`.
- The format and parsing of `-l` do not change, so existing command lines and scripts keep working. Without the new options, `-l` is required exactly as today.
- When the new options are given, `-l` is not required. If `-l` is given as well, the new options take precedence and the `-l` address is not listened on. The server logs this at info level, for example `-l 0.0.0.0:4096 ignored, using --listen-address/--listen-port`.
- Both options are valid only in server mode (`-s`). With `-c`, giving either of them is rejected with a clear error, for example `--listen-address and --listen-port are only valid with -s`. Client mode keeps its current `-l` rules unchanged.
- The table above applies to `-s` only.

Example:

```text
speederv2 -s \
          --listen-address 192.168.0.1 --listen-address 10.254.0.1 --listen-address 172.16.0.1 \
          --listen-port 4096 --listen-port 5000-5007 \
          -r 127.0.0.1:7777 -k passwd -f20:10
```

This server listens on 3 IPs × 9 ports = 27 addresses: `192.168.0.1:4096`, `192.168.0.1:5000` … `192.168.0.1:5007`, and the same ports on `10.254.0.1` and `172.16.0.1`. No `-l` is needed.

### 3.2 Startup

- The server binds every listen address before it starts serving. If any address cannot be bound (in use, not a local IP, permission denied, invalid syntax), the server logs which address failed and why, and exits with a non-zero status. It does not run with a partial set.
- Duplicate `--listen-address` values, and duplicate ports after range expansion (for example `--listen-port 5000-5010 --listen-port 5005`), are rejected with a clear error.
- Combining a wildcard address and a specific address on the same port and family (for example `0.0.0.0:4096` and `192.0.2.10:4096`) is rejected with a clear error, because the operating system would refuse or misroute it.
- The total number of listen addresses has a fixed upper limit (suggested: 1024). Exceeding it is rejected with a clear error.
- The server logs every listen address once at startup, plus the total count, for example `now listening at 27 addresses: ...`.

### 3.3 Serving Clients

- A client may connect to any listen address. It is handled exactly as today: FEC, sessions, timeouts and limits are the same.
- Replies to a client are sent from the listen socket on which the client's most recent valid packet arrived, so the source IP and port of the replies match what the client sent to.
- A client is still identified only by its source IP:port. If the same source address sends to a different listen address, it stays the same client: its FEC state, sessions and statistics are kept. Only its current listen socket changes. This is the behavior the later client-side hopping relies on.
- Packets that fail `de_cook` (wrong key, garbage) on any listen socket are dropped as today and do not change a client's listen socket.
- `max_conn_num` is a limit for the whole server, not per listen socket.

### 3.4 Management

- `speederctl client list` and `client show` show, in the existing listen column, the listen address the client's most recent valid packet arrived on.
- No new `speederctl` commands are required in this phase.

### 3.5 Client Mode

In phase 1, the behavior of client mode (`-c`) does not change:

- `-l` and `-r` keep their format, meaning and rules. The client listens on one local address and sends to one server address, as today.
- The client's sockets, packet format, FEC, sessions and timeouts are unchanged.
- An unchanged client works with a phase 1 server. It sends to one of the server's listen addresses with `-r`, and the server replies from that address.
- The only new client-side behavior is the error when `--listen-address` or `--listen-port` is given with `-c`. No existing client command line uses these options, so no existing client command line or script is affected.

## 4. Implementation Guide

### 4.1 General Requirements

- Do not add threads. All listen sockets are watched by the existing libev loop, each with its own `ev_io` watcher and the existing `local_listen_cb`, which already takes the fd from the watcher.
- Keep the receive path as fast as today. With 1024 listen sockets, forwarding latency and CPU use for a single active client must not noticeably change.
- Client mode, `--fifo`, `--mgmt-sock` and all existing options keep working unchanged.
- Follow the project's coding conventions, architecture and build system. The code must still build for the non-Linux targets that build today.

### 4.2 Option Parsing

- Keep the parsing of `-l` into `local_addr` unchanged.
- Add `--listen-address` and `--listen-port` to `long_options` in `misc.cpp`. Each `--listen-address` appends one IP to a list; each `--listen-port` appends one port or expands one range into a list of ports. An invalid IP, port or range is rejected with a clear error.
- The check that `--listen-address` and `--listen-port` are both given or both absent runs after all options are parsed, not while parsing, so the order of options on the command line does not matter.
- The existing `-l not found` check is skipped in server mode when `--listen-address` and `--listen-port` are both given; in every other case it stays as today.
- After all options are parsed, build the server's list of listen addresses following the table in section 3.1. The server event loop uses this list instead of `local_addr`. Client mode keeps using `local_addr`.
- Count the addresses (number of IPs × number of ports) before binding, and reject a count above the limit before any socket is created.
- In client mode (`-c`), `--listen-address` and `--listen-port` are rejected with a clear error. Because the mode may be given after them on the command line, this check also runs after all options are parsed.
- Update the `-h` usage text, `README.md` and `doc/README.zh-cn.md`.

### 4.3 Listen Sockets

- Reuse `new_listen_socket2()` for each address, but report a bind failure with the failing address instead of only the error string.
- Each socket keeps the same options as today (non-blocking, `socket_buf_size`).
- Raise or check the file descriptor limit if needed. With 1024 listen sockets plus up to `max_conn_num` clients with their sessions, the default `ulimit -n` may not be enough; if it is too low, say so clearly at startup.

### 4.4 Per-Client Listen Socket

- In `local_listen_cb`, after a packet passes `de_cook` for an existing client, set `conn_info.local_listen_fd` and `conn_info.local_listen_addr` to the socket the packet arrived on, if they differ. Log the change at debug level.
- Replies already read `conn_info.local_listen_fd` when they are built (`data_from_remote_or_fec_timeout_or_conn_timer()` in `tunnel_server.cpp` puts it into `dest_t`), so new replies follow the client automatically. Check every other place that sends to a client and make sure none of them caches the fd.
- Packets already queued in the delay manager when the socket changes carry the old fd in their `dest_t` and go out on the old socket. This is acceptable, because listen sockets stay open for the whole lifetime of the process.
- Store the listen address when the socket changes, instead of calling `getsockname()` per packet.

### 4.5 Logging

- Log all listen addresses and the total count at startup.
- Log each failed bind with the address and the system error.
- Do not log per-packet listen-socket changes above debug level.

## 5. Relation to Other User Stories

- `client-management-cli.md`: the listen column of `client list` / `client show` shows the client's current listen address. It already anticipates multiple listen ports (section 5.3); no change to that story is needed.
- `p2p-policy-based-ip-tunnel.md`: the server peer may listen on several addresses. The learned client endpoint stays one source IP:port, and the server replies from the socket the client last used.
- Later port hopping phases add the client side: multiple `-r` targets, the hopping policy and its timing. They rely on section 3.3 of this story: a client that changes the server port it sends to stays the same client on the server.

## 6. Decisions

- Phase 1 changes the server only. The behavior of client mode (`-c`) stays exactly as today.
- The format of `-l ip:port` is not changed. Multiple listen IPs and ports are set with the new options `--listen-address` and `--listen-port`, each of which can be given multiple times.
- `--listen-port` accepts single ports and ranges.
- `--listen-address` and `--listen-port` must be used together or not at all; using only one is an error.
- The format of `-l` does not change, for compatibility with existing usage and scripts. Without the new options, `-l` is required as today. With both new options, `-l` is optional; if given, it is ignored.
- The listen addresses are all combinations of the given IPs and ports.
- `--listen-address` and `--listen-port` are valid only with `-s`; with `-c` they are an error.
- The set of listen addresses is fixed at startup. Runtime changes are out of scope.
- Startup is all-or-nothing: if any listen address fails to bind, the server exits.
- A client is identified by its source IP:port only, not by the listen address it sends to.
- Replies always use the listen socket of the client's most recent valid packet.

## 7. Open Questions

- The upper limit on the number of listen addresses (suggested 1024).
- Whether the wildcard-plus-specific conflict in section 3.2 should be rejected, or allowed with `SO_REUSEADDR` where the platform supports it.

## 8. Acceptance Criteria

- [ ] `-l ip:port` keeps its format and behaves exactly as before when neither new option is given.
- [ ] `--listen-address` and `--listen-port` can each be given multiple times; `--listen-port` accepts a single port or a range.
- [ ] With `--listen-address` and `--listen-port`, the server listens on every combination of the given IPs and ports, and not on the `-l` address; this is logged.
- [ ] Using only one of `--listen-address` and `--listen-port` is rejected with a clear error.
- [ ] With both new options, the server starts without `-l`.
- [ ] Without the new options, `-l` is still required, and existing command lines and scripts work without changes.
- [ ] IPv4 and IPv6 values of `--listen-address` can be used together.
- [ ] The order of the options on the command line does not matter.
- [ ] The server binds all listen addresses at startup and logs each of them and the total count.
- [ ] If any address fails to bind, the server logs the address and the reason and exits with a non-zero status.
- [ ] Invalid or duplicate IPs, invalid ranges, duplicate ports, conflicting wildcard/specific addresses and too many addresses are rejected with a clear error.
- [ ] Clients connecting to any listen address are served correctly, with FEC working as before.
- [ ] Replies to a client leave from the IP and port the client last sent to.
- [ ] A client whose source address stays the same but which sends to a different listen address keeps its sessions, FEC state and statistics, and replies follow the new listen address.
- [ ] Invalid packets on any listen socket are dropped and do not change any client's listen socket.
- [ ] `max_conn_num` applies to the whole server.
- [ ] `speederctl client list` / `client show` show each client's current listen address.
- [ ] `--listen-address` and `--listen-port` are accepted only with `-s`; with `-c`, either one is rejected with a clear error, wherever it appears on the command line.
- [ ] Client mode (`-c`) behaves exactly as before, and an unchanged client works with a phase 1 server through any of its listen addresses.
- [ ] `--fifo`, `--mgmt-sock` and all existing options keep working unchanged.
- [ ] Builds for non-Linux targets still compile.
- [ ] `-h`, `README.md` and `doc/README.zh-cn.md` document `--listen-address` and `--listen-port` with examples.
