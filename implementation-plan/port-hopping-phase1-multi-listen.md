# Implementation Plan: Port Hopping, Phase 1 — Server Listens on Multiple IPs and Ports

Implements `userstory/port-hopping-phase1-multi-listen.md`.

## 1. Summary

Add two server-only options, `--listen-address <ip>` and `--listen-port <port|from-to>`. When both are given, the server opens one UDP socket for every IP × port combination and serves clients on all of them. Replies to a client go out on the socket its most recent valid packet arrived on.

- `-l` is not changed. Without the new options, the server behaves exactly as today, including its log lines.
- All listen sockets are watched by the existing libev loop with the existing `local_listen_cb`. No threads.
- Client mode is not changed, except that the new options are rejected there.
- No new source files and no build changes.

## 2. Findings in the Current Code That Shape the Plan

| # | Finding | Where | Consequence |
|---|---|---|---|
| F1 | `-l` is parsed immediately into `local_addr` with `address_t::from_str()`. The `-l not found` check runs after the `getopt_long` loop, where `program_mode` is also set. | `misc.cpp:713-716, 887-918` | The new options are collected during parsing and validated after the loop, next to the existing checks. This makes the option order irrelevant and lets the client-mode check see `-c` wherever it appears. |
| F2 | `working_mode` is always `tunnel_mode`; `main()` sets it and nothing changes it. The `tun_dev_mode` branch of the `-l` check is unreachable. | `main.cpp:98`, `misc.cpp:901-918` | Only the `tunnel_mode` branch needs to change. Leave the `tun_dev_mode` branch as it is. |
| F3 | An option named `--local-address` already exists (an unused TUN option). `getopt_long` accepts unambiguous prefixes, so `--listen` is ambiguous between the two new options and is rejected by `getopt_long`. | `misc.cpp:586, 857-859` | No conflict, but the help text must make clear that `--listen-address` is not `--local-address`. |
| F4 | `address_t::from_str_ip_only()` picks the family by looking for `:` and calls `myexit()` with a generic message (`confusion in parsing ...`) on bad input. | `common.cpp:248-279` | Validate `--listen-address` values with `inet_pton()` directly, so the error names the option and the value. Then fill an `address_t` with `from_ip_port_new()`. |
| F5 | `new_listen_socket2()` does not check the result of `socket()`, and on a bind failure logs only `socket bind error=...` without the address, then calls `myexit(1)`. | `common.cpp:846-862` | Add a helper that checks `socket()` and logs the failing address. `-l` keeps using the old function, so its behavior and messages do not change. |
| F6 | The server creates one listen socket and one `ev_io` watcher on the stack of `tunnel_server_event_loop()`, which never returns. | `tunnel_server.cpp:340-379` | Keep the listen sockets in a vector owned by that function (or a file-level static), fully built before any watcher is started, so the watcher addresses never move. |
| F7 | `local_listen_cb` takes the fd from `watcher->fd`. For a new client it stores the fd and calls `getsockname()` to fill `local_listen_addr`, falling back to `local_addr`. For an existing client it changes neither field. | `tunnel_server.cpp:122-200` | Store each socket's bound address once, next to its watcher, and reach it through `watcher->data`. Update the client's fd and address on every valid packet. |
| F8 | Every reply to a client is built in `data_from_remote_or_fec_timeout_or_conn_timer()`, which reads `conn_info.local_listen_fd` at that moment and copies it into a `dest_t` (`type_fd_addr`). All three callers (data from `-r`, FEC timeout, conn timer) go through it. | `tunnel_server.cpp:18-44, 274, 307, 315`, `packet.cpp:171-172` | Updating `conn_info.local_listen_fd` is enough for new replies to follow the client. Packets already in the delay manager keep the old fd, which stays open, so they are sent safely from the old address. |
| F9 | `mgmt.cpp` shows `conn_info.local_listen_addr` in `client list` / `client show`. | `mgmt.cpp:150` | No change in `mgmt.cpp`: once the field is updated (F7), the listen column shows the current listen address. |
| F10 | On Linux, an IPv6 socket bound to `::` is dual-stack by default (`IPV6_V6ONLY=0`) and also takes the IPv4 wildcard of the same port. | Linux `net.ipv6.bindv6only` default 0 | Mixing `::` with any IPv4 address on the same ports would fail with `EADDRINUSE`. Set `IPV6_V6ONLY=1` on IPv6 sockets created by the new options, so the two families are independent. `-l [::]:port` keeps today's dual-stack behavior. |
| F11 | Nothing in the code reads or raises `RLIMIT_NOFILE`. Many Linux systems default to a soft limit of 1024. | — | Check the limit before opening the listen sockets, and raise the soft limit towards the hard limit if needed (not on MinGW). |
| F12 | The server's only startup log for listening is `now listening at %s`. | `tunnel_server.cpp:379` | Keep that exact line for `-l`, so existing log-based scripts keep working. Use a new line for the new options. |

## 3. Design Decisions

| Decision | Choice | Reason |
|---|---|---|
| Where the listen list lives | A new global `std::vector<address_t> listen_addr_list` in `misc.cpp`, built after option parsing. In the `-l` case it holds only `local_addr`. | One code path in the event loop for both cases. |
| Which socket helper | `-l` path: `new_listen_socket2()` unchanged. New options: a new `new_listen_socket3()` with a checked `socket()`, `IPV6_V6ONLY` for IPv6, and errors that name the address. | `-l` behavior, including error messages, stays exactly as today. |
| Per-socket data | A small struct `listen_sock_t { int fd; address_t addr; ev_io watcher; }`, with `watcher.data` pointing at the struct | `local_listen_cb` gets the bound address without a `getsockname()` call per packet or per client. |
| `IPV6_V6ONLY` | Set to 1 on IPv6 sockets of the new options only | Makes `::` and `0.0.0.0` usable together (F10). An administrator who wants IPv4 on all IPs lists `0.0.0.0` explicitly. |
| Wildcard conflict | Rejected per family: a wildcard IP (`0.0.0.0` or `::`) together with any specific IP of the same family | Every IP gets every port, so a wildcard and a specific IP of one family always collide on every port. Checking per family is exact and needs no `SO_REUSEADDR`. |
| Duplicate detection | IPs compared as binary addresses after `inet_pton()`, so `::1` and `0:0::1` are the same. Ports tracked in a 65536-entry bitmap during range expansion. | Catches all duplicates the user story names, including overlapping ranges. |
| Limit | `max_listen_addr_num = 1024` in `common.h`, checked as (number of IPs × number of ports) before any socket is created | The value suggested by the user story. Counting first avoids opening and closing hundreds of sockets on a bad command line. |
| File descriptor limit | Need = listen sockets + 256 (margin for timers, `-r` sockets, mgmt and log). If the soft limit is lower, raise it towards the hard limit. If it is still lower, log a warning with the numbers and the `ulimit -n` hint, and continue. | A low limit does not always cause a failure: sessions may stay few. If `socket()` fails with `EMFILE` during startup, F5's helper reports it clearly. |
| When the client's listen socket changes | Immediately after `de_cook()` succeeds, for new and existing clients | Matches the user story (section 3.3). A packet with a wrong key never moves a client. |
| IPv6 scope IDs | Not supported (`fe80::1%eth0` is rejected by `inet_pton()`) | `address_t` has no scope ID today (`common.h:218`, `TODO scope id`). Mentioned in the help text. |

## 4. Option Rules

All checks below run after the `getopt_long` loop, after `program_mode` is set (F1). Each failure logs at `log_fatal` and calls `myexit(-1)`, like the existing checks.

| # | Condition | Result |
|---|---|---|
| R1 | `-c` and either new option | `--listen-address and --listen-port are only valid with -s` |
| R2 | Only one of the two new options | `--listen-address and --listen-port must be used together` |
| R3 | Neither new option and no `-l` | Existing `-l not found` (unchanged) |
| R4 | Both new options | `-l` is optional. If given, log at `log_info`: `-l <addr> ignored, using --listen-address/--listen-port` |
| R5 | A `--listen-address` value that is not a valid IPv4 or IPv6 address | `invalid --listen-address <value>: expected an IPv4 or IPv6 address without port or brackets` |
| R6 | A `--listen-port` value that is not `N` or `N-M` with digits only, `1 <= N <= M <= 65535` | `invalid --listen-port <value>: expected a port or a range like 5000-5007, ports 1-65535` |
| R7 | Duplicate IP | `duplicate --listen-address <ip>` |
| R8 | Duplicate port after range expansion | `duplicate --listen-port <port>` |
| R9 | A wildcard and a specific IP of the same family | `--listen-address <wildcard> cannot be combined with <ip>` |
| R10 | Number of IPs × number of ports > 1024 | `too many listen addresses: <n> (max 1024)` |

R5 and R6 run while parsing (the value alone is enough); R1, R2 and R4 to R10 run after the loop. R1 runs before R2, so a client command line with only one new option gets the mode error.

## 5. Code Changes by File

### 5.1 `common.h` / `common.cpp`

- Add `const int max_listen_addr_num = 1024;` next to `max_conn_num`.
- Add `int new_listen_socket3(int &fd, address_t &addr);`:
  1. `socket(addr.get_type(), SOCK_DGRAM, IPPROTO_UDP)`. On failure log `failed to create socket for <addr>: <error>` and `myexit(1)`.
  2. For `AF_INET6`, `setsockopt(IPPROTO_IPV6, IPV6_V6ONLY, 1)` (F10). Pass the value the same way `set_buf_size()` does (`common.cpp:639`), so the MinGW build compiles as it does today.
  3. `bind()`. On failure log `failed to bind <addr>: <error>` and `myexit(1)`.
  4. `setnonblocking()` and `set_buf_size()` as in `new_listen_socket2()`.
- Leave `new_listen_socket2()` unchanged (F5).

### 5.2 `misc.h` / `misc.cpp`

- Globals:

```cpp
std::vector<address_t> listen_addr_list;     // what the server binds; built after option parsing
int listen_addr_from_options = 0;            // 1 when --listen-address/--listen-port are used
```

- Parsing state, local to `process_arg()`: `std::vector<address_t> listen_ips`, `std::vector<int> listen_ports`, a `std::vector<bool>` or `static unsigned char` bitmap of 65536 ports, and flags `has_listen_address`, `has_listen_port`.
- Add to `long_options`:

```cpp
{"listen-address", required_argument, 0, 1},
{"listen-port", required_argument, 0, 1},
```

- `--listen-address` handler: R5 with `inet_pton()` (F4). Build an `address_t` with `from_ip_port_new(family, &bin, 0)`. Check R7 against the IPs already collected by comparing the binary address. Append.
- `--listen-port` handler: parse with `strtoul()` and check that the whole string is consumed (R6). Expand the range; for each port, check the bitmap (R8), set it and append.
- After the existing mode checks (F1), in this order:
  1. R1.
  2. R2.
  3. Change the `tunnel_mode` branch of the `-l` check so that a missing `-l` is an error only if the new options are not used (R3, F2). Keep the `-r` check as it is.
  4. If the new options are used: R9 per family, R10 with a `u64_t` product, the R4 log line, then fill `listen_addr_list` with every IP × port (IPs in command-line order, ports in command-line order within each IP) and set `listen_addr_from_options = 1`.
  5. Otherwise, in server mode, set `listen_addr_list = { local_addr }`.
- Do not change the `-l` case or `local_addr` (F1).

### 5.3 `tunnel_server.cpp`

- File-level:

```cpp
struct listen_sock_t {
    int fd;
    address_t addr;  // bound address, from getsockname() once at startup
    ev_io watcher;
};
static std::vector<listen_sock_t> listen_socks;
```

- `tunnel_server_event_loop()`:
  1. If `listen_addr_from_options`, check the file descriptor limit (section 5.4).
  2. `listen_socks.resize(listen_addr_list.size())` once, before any watcher is started (F6).
  3. For each entry: `new_listen_socket2()` if `!listen_addr_from_options`, otherwise `new_listen_socket3()`. Then `getsockname()` once into `addr` (falls back to the configured address if it fails). Then `ev_io_init`, `watcher.data = &listen_socks[i]`, `ev_io_start`.
  4. Logging (F12):
     - `-l` case: the unchanged line `now listening at <addr>`.
     - New options: `now listening at <n> addresses:` followed by one `log_info` line per address.
- `local_listen_cb`:
  - Get `listen_sock_t *ls = (listen_sock_t *)watcher->data` at the top.
  - New client: set `conn_info.local_listen_fd = ls->fd` and `conn_info.local_listen_addr = ls->addr`. Remove the `getsockname()` block and the `local_addr` fallback (F7).
  - Existing client: after `find_insert(addr)` (`tunnel_server.cpp:206`), if `conn_info.local_listen_fd != ls->fd`, set both fields and log at `log_debug`: `client <addr> moved from listen <old> to <new>`.
  - Both updates happen after `de_cook()` has succeeded, which is already the case at that point in the function.
- `data_from_remote_or_fec_timeout_or_conn_timer()`: no change (F8).
- Remove the commented-out epoll code that refers to the single `local_listen_fd` only if it gets in the way; otherwise leave it.

### 5.4 File descriptor limit check

In `tunnel_server.cpp` (or a helper in `common.cpp`), inside `#if !defined(__MINGW32__)`:

1. `need = listen_addr_list.size() + 256`.
2. `getrlimit(RLIMIT_NOFILE)`. If `rlim_cur >= need`, done.
3. Otherwise set `rlim_cur = min(need, rlim_max)` with `setrlimit()`. Log at `log_info` when it was raised.
4. If it is still below `need`, log at `log_warn`: `open file limit <cur> is low for <n> listen addresses, consider raising ulimit -n`.

Only run this for the new options, so `-l` startup is unchanged.

### 5.5 `connection.h` / `connection.cpp`

No change. `local_listen_fd` and `local_listen_addr` already exist.

### 5.6 `tunnel_client.cpp`, `mgmt.cpp`, `speederctl.cpp`

No change (F9). Client mode keeps using `local_addr` and `new_listen_socket2()`.

### 5.7 `main.cpp`

`print_help()`:

- Add a usage line:

```text
    run as server on multiple addresses:
                   ./this_program -s --listen-address ip1 [--listen-address ip2 ...]
                       --listen-port port1|from-to [--listen-port ...] -r remote_ip:remote_port [options]
```

- Add to "main options":

```text
    --listen-address      <ip>            server only. local IP to listen on, IPv4 or IPv6 without brackets.
                                          can be given multiple times. must be used with --listen-port.
    --listen-port         <port|from-to>  server only. local port or port range to listen on.
                                          can be given multiple times. must be used with --listen-address.
                                          the server listens on every ip x port combination, and -l is ignored.
```

### 5.8 Documentation

`README.md` and `doc/README.zh-cn.md`:

- Add both options to the option list.
- Add a short section "Listening on multiple addresses" with the example from the user story and these notes:
  - Server only; both options together; `-l` is ignored when they are given.
  - Every IP × port combination, at most 1024.
  - A wildcard (`0.0.0.0` or `::`) cannot be combined with a specific IP of the same family; `::` listens on IPv6 only.
  - Large port ranges may need a higher `ulimit -n`.
  - Phase 1 does not change the client: it still sends to one `-r` address.

### 5.9 Build

No new files. `makefile` and `CMakeLists.txt` do not change.

## 6. Phases

Each phase builds and runs on its own.

| Phase | Content | Done when |
|---|---|---|
| 1. Listen socket list | 5.3 with `listen_addr_list = { local_addr }` only, `listen_sock_t`, and the per-client update in `local_listen_cb` | With `-l`, behavior and logs are exactly as before; `client list` shows the listen address |
| 2. Options | 5.1, 5.2, 5.4 | All rules in section 4 behave as specified; the server listens on all combinations |
| 3. Documentation | 5.7, 5.8 | `-h` and both READMEs reviewed |

## 7. Testing

The project has no automated test framework. Test manually or with a shell script, using `socat` or `nc` for traffic and `ss -uanp` to see the listen sockets. For multiple local IPs, add addresses to a dummy interface, for example `ip addr add 10.254.0.1/32 dev lo`.

### 7.1 Compatibility

- `-s -l 0.0.0.0:4096 -r ...`: the same single socket, the same `now listening at 0.0.0.0:4096` line, traffic as before.
- `-s -l [::]:4096 -r ...`: still accepts IPv4 clients (dual-stack unchanged).
- `-c -l ... -r ...`: unchanged behavior and logs.
- `-s` without `-l` and without the new options: `-l not found`, as before.

### 7.2 Option rules

One test per rule in section 4:

- R1: `-c` with `--listen-address`, with `--listen-port`, and with both, with `-c` before and after the options.
- R2: each new option alone, with and without `-l`.
- R4: both options plus `-l`: the `-l ... ignored` line, and `ss` shows no socket on the `-l` address.
- R5: `1.2.3`, `[::1]`, `fe80::1%lo`, `abc`, an empty string.
- R6: `0`, `65536`, `5007-5000`, `5000-`, `-5000`, `50a0`, `5000-5007-5009`.
- R7: `::1` and `0:0::1`; the same IPv4 twice.
- R8: `--listen-port 5000-5010 --listen-port 5005`.
- R9: `0.0.0.0` with `127.0.0.1`; `::` with `::1`. `0.0.0.0` with `::` is accepted.
- R10: 2 IPs × `--listen-port 1000-1512` (1026) is rejected; 1024 is accepted.
- The order of the options on the command line does not change the result.

### 7.3 Listening and serving

- 3 IPs × `--listen-port 4096 --listen-port 5000-5007`: 27 sockets in `ss`, 27 addresses in the startup log.
- A mix of IPv4 and IPv6 IPs, including `0.0.0.0` and `::` together.
- A client on each of several listen addresses at once; traffic and FEC work for all of them.
- Replies come from the address the client sent to: check with `tcpdump` on a host with two IPs on one interface.
- Bind failure: one of the ports already taken by `nc -u -l`: the server exits with `failed to bind <addr>: Address already in use` and no listening socket is left behind.
- An IP that is not local: `failed to bind <addr>: Cannot assign requested address`.

### 7.4 Client moving between listen addresses

The client is not changed in phase 1, so move it with NAT on the client host: while traffic is flowing, add a DNAT rule in the `OUTPUT` chain that rewrites the destination port from 4096 to 5000, then delete the flow with `conntrack -D -p udp --dport 4096`. The client's source port stays the same, and conntrack translates the replies from 5000 back to 4096, so the unchanged client keeps working. Remove the rule (and flush again) to move back.

- The client keeps the same entry in `client list` (same `first seen`), with the listen column following the last port it sent to.
- Replies come from the new listen address.
- Packets with a wrong key sent to another listen port do not change the listen column.
- Run under `make debug` with `OPT=-fsanitize=address` while moving often, with `--jitter` set so that packets are queued in the delay manager.

### 7.5 Limits and resources

- With `ulimit -S -n 512` and 1024 listen addresses: the soft limit is raised if the hard limit allows; otherwise the warning appears, and startup either succeeds or fails with a clear `failed to create socket` message.
- CPU use with 1024 idle listen sockets and one active client is not noticeably higher than with one socket.

### 7.6 Build

- `make`, `make fast`, `make debug` and the CMake build succeed.
- `make mac` and `make mingw`, where the toolchain is available, still build (`IPV6_V6ONLY` cast, `getrlimit` guarded).

## 8. Risks

| Risk | Mitigation |
|---|---|
| Watchers stored in a vector move if the vector grows after they are started, and libev then reads freed memory | The vector is resized once before any watcher is started, and never changes afterwards (F6). |
| The `-l` path changes by accident and breaks existing scripts that parse the log | `-l` keeps `new_listen_socket2()` and its exact log line (F5, F12); phase 1 of the plan checks this first. |
| Replies leave from the wrong address on a multi-homed host when `0.0.0.0` is used | Documented; administrators list specific IPs to get matching source addresses. |
| A spoofed packet with a valid key moves a client's replies to another listen address | Same trust model as today: anyone with the key can already reach the client entry. The client's address itself does not change, so replies still go to the right peer. |
| Large port ranges exhaust file descriptors | Hard limit of 1024 listen addresses and the startup fd check (5.4). |
