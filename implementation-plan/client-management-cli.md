# Implementation Plan: Runtime Client Management CLI (Server Mode)

Implements `userstory/client-management-cli.md`.

## 1. Summary

Add a local management endpoint to `speederv2` and a small separate tool, `speederctl`, that talks to it.

- `speederv2 --mgmt-sock <path>` opens a Unix domain socket inside the existing libev loop. No threads.
- `speederctl` sends one request line, reads one reply, prints it and exits with a status code.
- The server does all formatting (text table or JSON), so `speederctl` stays a thin client with no JSON code.
- Four commands: `ping`, `client list`, `client show <addr>`, `client kill <addr>`.
- Linux only. Other platforms compile a stub and reject the option.

## 2. Findings in the Current Code That Shape the Plan

| # | Finding | Where | Consequence |
|---|---|---|---|
| F1 | Deleting a client already releases everything. `conn_manager_t::erase()` deletes the `conn_info_t`. Its destructor stops `conn_info.timer`. `~fec_encode_manager_t()` calls `clear_all()`, which stops the FEC timer. `~conv_manager_t()` calls `clear()`, which calls `server_clear_function()` for every session; that stops the socket's `ev_io` watcher and closes it through `fd_manager.fd64_close()`. | `connection.cpp:16-30, 74-78`, `connection.h:48, 60-76, 268-271`, `fec_manager.cpp:135`, `fec_manager.h:334-348` | `client kill` can reuse `erase()`. No new cleanup code is needed. |
| F2 | `erase()` deletes the `conn_info_t` *before* removing it from `mp`. `server_clear_function()` asserts `conn_manager.exist(addr)`, which only holds because of this order. | `connection.cpp:74-78, 24` | Keep the order. Do not remove the map entry first. |
| F3 | `clear_inactive0()` skips clients that still have sessions. | `connection.cpp:110` | `kill` must not go through `clear_inactive0()`; it calls `erase()` directly. Sessions are closed by the destructor (F1). |
| F4 | `conn_manager_t::clear_it` is kept across calls to `clear_inactive0()` and is never initialized. Erasing the element it points to from anywhere else leaves it dangling. | `connection.h:309`, `connection.cpp:34-37, 97, 128` | Initialize `clear_it = mp.end()` in the constructor. Before `kill` erases an entry, advance `clear_it` if it points at that entry. |
| F5 | Packets queued in the delay manager are safe after a kill. Packets to the client use `type_fd_addr` with the listen fd and the client address; the listen fd stays open. Packets to the `-r` target use `type_fd64`; `my_send()` checks `fd_manager.exist()`, and fd64 values come from a counter and are never reused. | `tunnel_server.cpp:42-44, 251`, `packet.cpp:166-196`, `fd_manager.cpp:34-40` | No change in `delay_manager` is needed. |
| F6 | `address_t::from_str()` calls `myexit()` on invalid input. | `common.cpp:188-245` | Never use it on request data. Look clients up by comparing the request string with `address_t::to_str()` of each entry. |
| F7 | `conn_info_t` has `addr`, `last_active_time`, `stat` and `local_listen_fd`, but no first-seen time. | `connection.h:248-258` | Add `first_seen_time`. |
| F7a | `last_active_time` is refreshed both by packets from the client and by packets from the `-r` target. A client that has gone away still looks active while the target keeps sending. | `tunnel_server.cpp:85, 199` | Add `last_recv_time`, refreshed only by packets from the client. Show it as the main "last packet" value. |
| F8 | On the server, `stat.fec_to_normal` counts client→server traffic (input = FEC packets received, output = original packets delivered to `-r`), and `stat.normal_to_fec` counts server→client traffic (input = original packets from `-r`, output = FEC packets sent). | `misc.cpp:71, 164`, `connection.h:206-215` | RX = `fec_to_normal.output_*` (original), FEC RX = `fec_to_normal.input_*`. TX = `normal_to_fec.input_*` (original), FEC TX = `normal_to_fec.output_*`. |
| F9 | `SIGTERM` and `SIGINT` end in `myexit()`, which calls `exit()`. | `main.cpp:85-93`, `common.cpp:649-654` | Remove the socket file in `myexit()`. |
| F10 | Existing platform code uses `#if !defined(__MINGW32__)` (for example `--fifo`). The mac and FreeBSD targets build from the same sources. | `common.cpp:751`, `makefile` | Use `#if defined(__linux__)` for the endpoint, so that mac, FreeBSD and Windows all get the stub. |
| F11 | `--fifo` is copied with `sscanf(optarg, "%s", fifo_file)`, which has no length limit. | `misc.cpp:824` | Do not copy this pattern for `--mgmt-sock`. Check the length and copy with a bound. |
| F12 | `SIGPIPE` is caught by an `ev_signal` watcher that logs `got sigpipe, ignored` at info level. | `main.cpp:81-83, 101-104` | Write to management connections with `send(..., MSG_NOSIGNAL)`, so a peer that closes early does not add log lines. |
| F13 | `CMakeLists.txt` lists the source files separately from the `makefile`. | `CMakeLists.txt:11-31` | Add `mgmt.cpp` and a `speederctl` target there too, or the CMake build fails to link. |

## 3. Design Decisions

| Decision | Choice | Reason |
|---|---|---|
| Transport | `AF_UNIX` `SOCK_STREAM`, Linux only | Decided in the user story. Local only, protected by file permissions. |
| Exchange | One request per connection: the tool sends one line, the server writes the reply and closes | Simple for the tool, `socat` and scripts. No framing needed. |
| Request format | `<fmt> <command> [<args>]\n`, with `fmt` = `text` or `json` | Parsed with the existing `string_to_vec()`. Formatting stays on the server. |
| Reply format | First line `OK` or `ERR <message>`, then the body | The tool sets its exit code from the first line without parsing JSON. |
| JSON | A small hand-written writer with string escaping | No new dependency. The project builds statically with no external libraries. |
| Client identity | The exact string `address_t::to_str()` prints, for example `203.0.113.7:51820` or `[2001:db8::1]:51820`. No client ID is added. | Same as the log output. Avoids the fatal parser (F6). Decided in the user story. |
| Traffic labels | `RX` / `TX` from the server's point of view; `rx` / `tx` in JSON | The tool only runs on the server, so "received" and "sent" are unambiguous. |
| Endpoint in client mode | The endpoint also works on a client instance, but `client *` commands reply `ERR client commands are only available in server mode` | Required by the user story, and later stories can add commands that make sense in client mode. |
| Concurrency limit | At most 8 management connections at once; more are accepted and closed at once with `ERR busy` | A misbehaving script cannot use up fds. |
| Request timeout | A connection that does not send a full line within 2 seconds is closed | An idle connection cannot hold a slot forever. |
| `ping` | A documented command that replies `OK` in any mode | Lets scripts and monitoring check that the endpoint is up. Also used to test phase 2. |
| Socket file ownership | Only the process that bound the socket ever unlinks it | A second instance that fails at startup must not remove the first instance's socket. |

## 4. Wire Protocol

### 4.1 Requests

```text
<fmt> ping
<fmt> client list
<fmt> client show <addr>
<fmt> client kill <addr>
```

- `<fmt>` is `text` or `json`.
- A trailing `\r` before `\n` is removed, so requests typed with `nc` or `socat` work.
- `ping` replies `OK` with an empty body in text, and `{}` in JSON.
- The maximum request length is 1024 bytes including `\n`. Longer requests get `ERR request too long`.
- Unknown commands get `ERR unknown command`. A wrong number of arguments gets `ERR usage: ...`.
- An unknown address for `show` or `kill` gets `ERR no such client: <addr>`.

### 4.2 Replies

`text client list`:

```text
OK
ADDRESS               LISTEN        FIRST SEEN  LAST RECV  SESSIONS  RX PKT   RX BYTES  TX PKT   TX BYTES
203.0.113.7:51820     0.0.0.0:4096  2h13m       0.2s       1         1203345  1.1G      1180022  980M
1 client (max 200)
```

`json client list`:

```json
OK
{"clients":[{"addr":"203.0.113.7:51820","listen":"0.0.0.0:4096",
"first_seen_ms":7980000,"recv_idle_ms":200,"idle_ms":150,"sessions":1,
"rx":{"pkt":1203345,"byte":1180000000,"fec_pkt":1402561,"fec_byte":1310000000},
"tx":{"pkt":1180022,"byte":1027000000,"fec_pkt":1376700,"fec_byte":1190000000}}],
"count":1,"max":200}
```

- `first_seen_ms`, `recv_idle_ms` and `idle_ms` are durations relative to the time of the reply, not absolute times, so they need no clock agreement.
- `recv_idle_ms` is the time since the last packet from the client (`last_recv_time`, F7a). It is the "LAST RECV" column and the value that shows a dead connection.
- `idle_ms` is the time since the last packet in either direction (`last_active_time`), which is what `server_conn_timeout` uses. It appears in JSON and in `client show`, not in the `client list` table.
- In JSON, all counters are raw numbers. Text output uses human-readable units.
- RX and TX are original (non-FEC) traffic: RX is delivered to `-r` after FEC decoding, TX comes from `-r` before FEC encoding (F8). The `fec_pkt` / `fec_byte` fields are what actually crossed the wire to and from the client. `text client list` shows only the original counts; `client show` and JSON show both.
- `client show` returns the same fields for one client: a key/value list in text, one object (not an array) in JSON. Text example:

```text
OK
address        192.0.2.44:60001
listen         0.0.0.0:4096
first seen     1d03h
last recv      37m12s
last activity  0.1s   (either direction; used by the idle timeout)
sessions       1
rx             original 3402117 pkt / 2.9G    fec 3980021 pkt / 3.6G
tx             original 3519004 pkt / 3.4G    fec 4102230 pkt / 4.1G
```

- `client kill` returns `OK` and, in text, `killed <addr>`, or in JSON the same object as `client show` captured just before removal.

## 5. Code Changes by File

### 5.1 `connection.h` / `connection.cpp`

- `conn_info_t`: add `u64_t first_seen_time`, `u64_t last_recv_time` and `address_t local_listen_addr`.
- `conn_manager_t()`: initialize `clear_it = mp.end()` (F4).
- Add `int conn_manager_t::kill(address_t addr)`:
  1. Find the entry. Return -1 if it does not exist.
  2. If `clear_it` points at it, advance `clear_it` (F4).
  3. Call `erase(it)` (F1, F2).

### 5.2 `tunnel_server.cpp`

- In `local_listen_cb`, where a new `conn_info_t` is created, set `first_seen_time = get_current_time()` and fill `local_listen_addr` with `getsockname()` on `local_listen_fd`. This runs once per new client.
- In `local_listen_cb`, next to `conn_info.update_active_time()` (`tunnel_server.cpp:199`), set `conn_info.last_recv_time = get_current_time()`. Do not set it in the `is_from_remote` path (F7a).
- In `tunnel_server_event_loop()`, call `mgmt_init(loop)` after the FIFO setup.

### 5.3 `tunnel_client.cpp`

- In `tunnel_client_event_loop()`, call `mgmt_init(loop)` after the FIFO setup.

### 5.4 New `mgmt.h` / `mgmt.cpp`

Public interface:

```cpp
extern char mgmt_sock_file[];  // empty = disabled
void mgmt_init(struct ev_loop *loop);  // no-op if disabled
void mgmt_cleanup();                   // unlink the socket file only if this process created it; safe to call twice
```

Inside `#if defined(__linux__)`:

- **Startup** (`mgmt_init`):
  - Check that the path fits in `sun_path`. Otherwise log fatal and exit.
  - If the path exists:
    - Not a socket: log fatal and exit.
    - A socket that accepts a connection: another instance owns it, so log fatal and exit.
    - A socket that refuses the connection: it is stale, so unlink it.
  - Create the socket with `umask(0177)` around `bind()`, so it is created 0600 without a window of wider permissions. Restore the umask afterwards.
  - Set a static `mgmt_sock_created = 1` right after a successful `bind()`. `mgmt_cleanup()` unlinks only when it is set, then clears it. Every fatal exit before this point, including "another instance owns it", leaves the existing file alone.
  - `listen()`, make it non-blocking, and start an `ev_io` watcher on it.
  - Log `management socket at <path>` at `log_info`, like `fifo_file=...` today.
- **Accept**: accept in a loop until `EAGAIN`. For each connection, allocate a `mgmt_conn_t` with a read buffer, an `ev_io` watcher and a 2-second `ev_timer`. If 8 are already open, write `ERR busy\n` and close.
- **Read**: append to the buffer until `\n`. Over 1024 bytes: reply `ERR request too long`. EOF before `\n`: close without a reply. Timer fires: close.
- **Dispatch**: strip `\n` and a trailing `\r`, split the line with `string_to_vec(line, " ")`, check `fmt`, then call the command handler. The handler builds the full reply in a `std::string`.
- **Write**: switch the watcher to `EV_WRITE` and write with `send(..., MSG_NOSIGNAL)` (F12) until the buffer is empty, then close. On `EPIPE` or any other error, close without logging above `log_debug`. A full list of 200 clients is about 50 KB in JSON, so this usually finishes in one write, but partial writes are handled.
- **Client lookup**: iterate `conn_manager.mp` and compare the request string with `to_str()` of each key (F6). There are at most 200 entries.
- **Listing**: one pass over `conn_manager.mp`, reading `first_seen_time`, `last_recv_time`, `last_active_time`, `conv_manager.s.get_size()`, `local_listen_addr` and `stat` (F8).
- **Ping**: reply `OK` in any mode.
- **Kill**: format the client object first, call `conn_manager.kill(addr)`, then log at `log_info`: `client {addr} killed by mgmt, rx pkt=... byte=..., tx pkt=... byte=...`.
- **Mode check**: `client *` commands check `program_mode == server_mode` first.
- **JSON writer**: a few helpers (`json_str()`, `json_u64()`) that escape `"`, `\` and control characters.

Outside `__linux__`: `mgmt_init()` and `mgmt_cleanup()` are empty functions.

### 5.5 `misc.h` / `misc.cpp`

- Add `{"mgmt-sock", required_argument, 0, 1}` to `long_options`.
- Copy it into `mgmt_sock_file` with a length check: a path longer than `sizeof(sockaddr_un::sun_path) - 1` (107 bytes) is rejected with a fatal error naming the limit. Do not use `sscanf("%s")` as `fifo` does (F11).
- On builds without `__linux__`, log fatal `--mgmt-sock is only supported on Linux` and exit.

### 5.6 `common.cpp`

- `myexit()`: call `mgmt_cleanup()` before `exit()` (F9).

### 5.7 `main.cpp`

- `print_help()`: add `--mgmt-sock <path>` next to `--fifo`.

### 5.8 New `speederctl.cpp`

```text
speederctl -S <socket> [--json] <command> [<args>...]
speederctl -h
```

- `-h` prints usage: the options, the commands (`ping`, `client list`, `client show <addr>`, `client kill <addr>`), the exit codes and one example. It exits with 0.
- `-S` is required. There is no default path. A path longer than 107 bytes is a usage error.
- Join the command words, prefix `text` or `json`, append `\n`, and send.
- Read until EOF with a 5-second `SO_RCVTIMEO`.
- Print the body. On `ERR <message>`, print `speederctl: <message>` to stderr.
- Exit codes:
  - 0: `OK`.
  - 1: `ERR` reply.
  - 2: could not connect. Print `cannot connect to <socket>: <reason>`, and mention that the server may not be running or may not use `--mgmt-sock`.
  - 3: usage error, timeout or malformed reply.
- No dependency on the rest of the project, so it compiles alone from one file.

### 5.9 `makefile`

- Add `mgmt.cpp` to `SOURCES0`. All targets, including mac and mingw, compile it; the stub keeps them working (F10).
- Add a `speederctl` target: `${cc_local} -o speederctl speederctl.cpp ${FLAGS} -static -O2`.
- Build `speederctl` from `all`, `fast` and `debug`.
- For the Linux release targets (`TARGETS`), build `speederctl_<arch>` next to `speederv2_<arch>`, and extend the `TAR` variable so the tarball includes `speederctl_<arch>` for every entry in `TARGETS`.
- `clean`: also remove `speederctl` and `speederctl_*`.

### 5.10 `CMakeLists.txt`

- Add `mgmt.cpp` to `SOURCE_FILES` (F13).
- Add `add_executable(speederctl speederctl.cpp)`.

### 5.11 Documentation

- `README.md` and `doc/README.zh-cn.md`: a short "Client management" section with `--mgmt-sock`, the three commands, an example, and notes that:
  - it is Linux and server only;
  - the socket is 0600 by default;
  - `kill` is for dead connections and does not block the address.

## 6. Phases

Each phase builds and runs on its own.

| Phase | Content | Done when |
|---|---|---|
| 1. Groundwork | 5.1, and the `first_seen_time` / `last_recv_time` / `local_listen_addr` part of 5.2 | Existing behavior is unchanged; normal traffic and idle cleanup still work |
| 2. Endpoint and tool | 5.3–5.10, with `ping` as the only command | `speederctl -S ... ping` returns `OK`; `speederctl -h` prints usage; all cases in section 7.1 pass; both make and CMake build |
| 3. `client list` / `client show` | Command handlers and text/JSON formatting | Output matches section 4 for 0, 1 and many clients |
| 4. `client kill` | Kill handler and logging | All test cases in section 7.3 pass |
| 5. Documentation | 5.11 | README sections reviewed |

## 7. Testing

The project has no automated test framework. Test manually or with a shell script, using `socat` or `nc` to generate traffic.

### 7.1 Endpoint

- Without `--mgmt-sock`, no socket file is created and behavior is unchanged.
- The socket file is created with mode 0600 and removed on `SIGTERM` and `SIGINT`.
- A stale socket file left by `kill -9` is replaced at the next start.
- Starting a second instance on the same path fails with a clear error, and the first instance's socket still exists and still answers `ping` afterwards.
- A path that exists and is not a socket fails with a clear error and is not removed.
- A `--mgmt-sock` path longer than 107 bytes is rejected at startup with a clear error.
- The startup log contains `management socket at <path>`.
- `ping` works in both server and client mode.
- A request ending in `\r\n` (for example `printf 'text client list\r\n' | nc -U ...`) works the same as one ending in `\n`.
- A client that connects, sends a request and closes before reading the reply does not produce `got sigpipe` log lines.
- A request over 1024 bytes, a request without `\n` (timeout), garbage bytes and an unknown command all get the documented reply or close. The server keeps forwarding packets.
- Nine idle `nc -U` connections: the ninth gets `ERR busy`.
- `speederctl` against a missing socket exits with code 2 and a clear message.

### 7.2 Listing

- With no clients: an empty table and `0 clients (max 200)`; JSON `"clients":[]`.
- With several clients, including an IPv6 client: addresses are shown exactly as in the `new connection from` log line, and `client show` accepts that string.
- Packet counters grow while traffic flows; `recv_idle_ms` and `idle_ms` grow when it stops.
- Stop the client process while the `-r` target keeps sending to it: `recv_idle_ms` (LAST RECV) keeps growing while `idle_ms` stays small.
- Session counts match the number of distinct client-side source ports.
- `client list` and `client show` on a client-mode instance return the mode error.

### 7.3 Kill

- Kill a client with active sessions:
  - The client disappears from `client list`.
  - The server-side sockets to `-r` are closed; check with `ss -uap` or `/proc/<pid>/fd`.
  - Other clients keep working without packet loss.
- Kill a client that keeps sending: it reappears as a new client with a new `first_seen` and a `new connection from` log line, and traffic recovers.
- Kill while traffic is flowing and `--jitter` is set, so packets are queued in the delay manager: no crash, no assertion, no data sent to a wrong socket.
- Kill many clients repeatedly while idle cleanup (`clear_inactive0()`) is running, to exercise `clear_it` (F4).
- Run the kill tests under a `-fsanitize=address` build (`make debug` with `OPT=-fsanitize=address`) to catch use-after-free.
- Each kill writes one log line with the address and traffic totals.

### 7.4 Build

- `make`, `make fast`, `make debug` build both binaries on Linux.
- The CMake build builds both binaries.
- `make clean` removes `speederctl` and `speederctl_*`. `make release` puts `speederctl_<arch>` for every target into the tarball.
- `make mac` and `make mingw`, where the toolchain is available, still build `speederv2` and reject `--mgmt-sock`.

## 8. Risks

| Risk | Mitigation |
|---|---|
| Use-after-free when killing a client, because of `clear_it` or a callback still holding `conn_info_t *` | F1, F4 and F5 cover the known references. Phase 4 runs under AddressSanitizer. |
| Management traffic delays packet forwarding | All management I/O is non-blocking. One command walks at most 200 clients. Connections are limited to 8, with a 2-second timeout. |
| The endpoint lets anyone on the host kill clients | The socket is 0600, owned by the user who runs `speederv2`. |
| Later stories (FEC, sessions, statistics) need protocol changes | The `<fmt> <command> ...` format and the `OK`/`ERR` first line are generic; new commands can be added without changing existing ones. |
