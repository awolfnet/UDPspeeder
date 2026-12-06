# Implementation Plan: Runtime Management CLI

Implements `userstory/runtime-management-cli.md`.

## 1. Summary

Add a local management endpoint to `speederv2` and a small separate tool, `speederctl`, that talks to it.

- `speederv2 --mgmt-sock <path>` opens a Unix domain socket inside the existing libev loop. No threads.
- `speederctl` sends one request line, reads one reply, prints it and exits with a status code.
- The server side does all formatting (text table or JSON), so `speederctl` needs no JSON parser and stays a thin client.
- FEC parameter handling is refactored out of `handle_command()` so the FIFO and the new endpoint share the same parsing and validation.
- Per-client FEC parameters, per-session statistics and FEC recovery counters are added to existing structures.

## 2. Findings in the Current Code That Shape the Plan

| # | Finding | Where | Consequence |
|---|---|---|---|
| F1 | An encoder reloads parameters only when `fec_par.version != g_fec_par.version`, checked at the start of a new FEC group. FIFO `mtu`, `queue-len` and `timeout` change `g_fec_par` without bumping `version`, so existing connections never pick these changes up. Only `fec` and `mode` bump it. | `fec_manager.cpp:210`, `misc.cpp:236-305` | Existing bug. Fix it in phase 1: every change bumps the version. |
| F2 | The encoder always compares against the global `g_fec_par`. | `fec_manager.cpp:158, 210` | Per-client parameters need the encoder to compare against a pointer to its parameter source, not the global. |
| F3 | `conn_manager_t` keeps `clear_it` across calls to `clear_inactive0()`. Erasing the element it points to from anywhere else invalidates it. `clear_it` is also never initialized. | `connection.cpp`, `connection.h` | `client kill` must move `clear_it` forward if it points at the erased entry. Initialize `clear_it = mp.end()` in the constructor. |
| F4 | `conn_manager_t::erase()` deletes `conn_info_t` before removing it from the map. The destructor chain (`conv_manager.clear()` → `server_clear_function()`) asserts `conn_manager.exist(addr)`, which works only because of this order. | `connection.cpp` | Keep this order. Reuse `erase()` for `client kill`. |
| F5 | Delayed packets to a closed conv socket are safe: `my_send()` checks `fd_manager.exist(fd64)` and fd64 values are never reused. Delayed packets to a client use `local_listen_fd` + address and are also safe after the client is removed. | `packet.cpp:166` | No change is needed in `delay_manager` for kill commands. |
| F6 | `stat_t` counts packets and bytes only per client and per direction. There are no per-session counters and no count of recovered packets. | `connection.h:186`, `fec_manager.cpp:665-750` | Add counters (phases 4 and 5). |
| F7 | Session last-activity time is already stored in `conv_manager_t::lru`. | `common.h:447` | Can be read for `session list` without new state. |
| F8 | The client side has exactly one `conn_info_t`. The server has one per client address in `conn_manager`. | `tunnel_client.cpp`, `tunnel_server.cpp` | `client *` commands are server-only. `session *` works on both sides, using `conv_manager.c` or `conv_manager.s`. |

## 3. Design Decisions

| Decision | Choice | Reason |
|---|---|---|
| Transport | `AF_UNIX` `SOCK_STREAM` socket, Linux/Unix only (`#if !defined(__MINGW32__)`, like `--fifo`) | Local only, protected by file permissions. The user story leaves Windows and TCP as open questions. |
| Exchange | One request per connection: client sends one line, server writes the reply and closes | Simple for the tool, `socat` and scripts. No framing needed. |
| Request format | `<fmt> <command> [<subcommand>] [key=value ...]\n`, with `fmt` = `text` or `json` | Easy to parse with the existing `string_to_vec()`. Formatting happens on the server side. |
| Reply format | First line `OK` or `ERR <message>`, then the body (text table or one JSON object) | The tool sets its exit code from the first line without parsing JSON. |
| JSON | Small hand-written writer (`json_writer_t`) with string escaping | No new dependency. The project has none and builds statically. |
| Client identity | `IP:port` as printed by `address_t::get_str()`, parsed with the same code as `-l`/`-r` (including `[v6]:port`) | It matches the server's existing key (`conn_manager.mp`) and log output. |
| Per-client FEC | Optional heap-allocated `fec_parameter_t` in `conn_info_t`, `nullptr` by default | No memory cost for clients without an override. |
| Large lists | Server-side `limit=` (default 1000, maximum 100000), with `truncated: true` in the reply | Prevents multi-MB replies and long loop stalls with 200 × 10000 sessions. |
| Saving changes | None | As in the user story. Documented. |

## 4. Wire Protocol

### 4.1 Requests

```text
<fmt> info
<fmt> fec show   [client=<addr>]
<fmt> fec set    [client=<addr>] [fec=<x:y,...>] [mode=<0|1>] [mtu=<n>] [queue-len=<n>] [timeout=<ms>]
<fmt> fec reset  client=<addr>
<fmt> client list [limit=<n>]
<fmt> client show <addr>
<fmt> client kill <addr>
<fmt> session list [client=<addr>] [limit=<n>]
<fmt> session kill [client=<addr>] <conv-hex>
<fmt> stats       [client=<addr>] [reset=1]
```

- Maximum request length: 4096 bytes. A request without `\n` within that length gets `ERR request too long`.
- Unknown command or key: `ERR unknown ...`. A wrong mode, for example `client list` on a client instance: `ERR not available in client mode`.
- On a server, `session list` / `session kill` require `client=`. On a client, there is only one tunnel, so `client=` is not allowed.

### 4.2 Reply Examples

```text
OK
ADDRESS              FIRST SEEN  LAST PKT  SESSIONS  RX PKT   TX PKT   RECOVERED  FEC
203.0.113.5:40122    2h13m       0.2s      3         102331   154221   812        override
```

```json
OK
{"clients":[{"addr":"203.0.113.5:40122","first_seen_ms":7980000,"idle_ms":200,"sessions":3,
"rx":{"pkt":102331,"byte":81234567,"fec_pkt":150000,"fec_byte":99000000,"recovered":812},
"tx":{"pkt":154221,"byte":120000000,"fec_pkt":231000,"fec_byte":170000000},
"fec_override":true}],"truncated":false}
```

## 5. Code Changes by File

### New files

| File | Content |
|---|---|
| `mgmt.h` / `mgmt.cpp` | Endpoint setup and teardown, libev watchers, per-connection buffers, request parsing, dispatch to command handlers, reply formatting. |
| `json_writer.h` | Minimal JSON writer: objects, arrays, strings with escaping, integers, booleans. Header-only. |
| `speederctl.cpp` | Standalone CLI. Parses options with `getopt_long`, builds the request line, connects, sends, reads until EOF, prints the body, exits 0 on `OK`, 1 on `ERR`, 2 on connection or usage error. Does not link libev or the FEC code. |
| `doc/runtime-management.md` | Usage documentation and examples. |
| `tests/mgmt_smoke.sh` | Scripted end-to-end test (see section 7). |

### Changed files

| File | Change |
|---|---|
| `misc.cpp` / `misc.h` | Extract `int apply_fec_setting(fec_parameter_t &par, const char *key, const char *value, string &err)` from `handle_command()`. Validation rules stay exactly as they are now. `handle_command()` calls it for `g_fec_par`. Every successful change calls `par.version = next_fec_par_version()` (fixes F1). Parse the `--mgmt-sock` option. Add it to `print_help()` in `main.cpp`. |
| `fec_manager.h` / `.cpp` | Global `u32_t next_fec_par_version()` (monotonic counter, so moving between parameter sets always triggers a reload). `fec_encode_manager_t` gets `const fec_parameter_t *src_par = &g_fec_par` and `set_src_par()`. In `input()`, compare against `src_par->version` and clone from `src_par` (fixes F2). `fec_decode_manager_t` gets `u64_t recovered_packet_num`, incremented by `missed_packet_counter` (mode 1) or by the number of rebuilt shards (mode 0) after a successful `rs_decode2()`. |
| `connection.h` / `.cpp` | `conn_info_t`: add `u64_t created_time` and `fec_parameter_t *fec_override = nullptr` (freed in the destructor). `stat_t`: add `reset()` that keeps `last_report_time`. Add `struct conv_stat_t { u64_t rx_pkt, rx_byte, tx_pkt, tx_byte; }`. `conv_manager_t`: add `unordered_map<u32_t, conv_stat_t> stats`, erased in `erase_conv()` and `clear()`, and read access to the last-active time from `lru`. `conn_manager_t`: initialize `clear_it = mp.end()`. Add `int kill(address_t addr)`, which moves `clear_it` forward if needed and then calls `erase()` (fixes F3, keeps F4). |
| `tunnel_client.cpp` | Set `created_time`. Update per-session stats where a conv is used (`local_listen_cb` path: tx; `remote_cb` path: rx). Call `mgmt_start(loop, &conn_info)` if the option is set. |
| `tunnel_server.cpp` | Set `created_time` for new clients. Update per-session stats where a conv is used. Call `mgmt_start(loop, nullptr)` if the option is set. |
| `common.cpp` | `myexit()`: call `mgmt_stop()` to unlink the socket file on a clean exit. |
| `makefile` | Add `mgmt.cpp` to `SOURCES0`. New target `ctl` that builds `speederctl` from `speederctl.cpp` with the same flags (static). Make `all` and `fast` also build `ctl`. Cross targets build `speederctl_<arch>`. Add it to the release tarball. |
| `.gitignore` | `/speederctl` |
| `README.md` | Short section with a link to `doc/runtime-management.md`. |

## 6. Phases

Each phase builds, keeps existing behaviour working, and can be merged on its own.

### Phase 1: Refactor FEC Parameter Handling

1. Add `next_fec_par_version()`.
2. Extract `apply_fec_setting()` from `handle_command()`. Bump the version on every successful change.
3. Add `src_par` to `fec_encode_manager_t` (default `&g_fec_par`).
4. Check: the FIFO `fec`, `mode`, `mtu`, `queue-len` and `timeout` commands still work. `mtu`, `queue-len` and `timeout` now reach existing connections, which fixes F1. Mention this in the commit message as a behaviour change.

### Phase 2: Management Endpoint and `speederctl` Skeleton

1. `mgmt_start()`:
   - Check the path length against `sun_path`.
   - If the path exists and is a socket: try to `connect()`. On success, exit with a fatal error (another instance is using it). On `ECONNREFUSED`, unlink it. If the path exists and is not a socket, exit with a fatal error.
   - `bind()` with `umask(077)` around it, then `chmod(0600)`, then `listen()`.
   - Add an `ev_io` read watcher for accepting connections.
2. Per accepted connection, add a `mgmt_conn_t` with a read buffer, a write buffer, `ev_io` read and write watchers, and an `ev_timer` idle timeout (5 s). Allow at most 8 connections at the same time; close extra ones right away.
3. On a complete line: parse, dispatch, fill the write buffer, switch to writing with `EV_WRITE`, and close after the last byte.
4. Commands: `info` and `fec show` (global only).
5. `speederctl`: options `-S/--socket` (default `/run/speederv2.sock`), `--json`, `-h`, and the command words.
6. Log `mgmt: listening at <path>` at startup. Log each state-changing request at `log_info`.

### Phase 3: FEC Parameter Commands

1. `fec set` (global): apply each key with `apply_fec_setting()` to a copy of `g_fec_par`. If all keys are valid, copy the result back with a new version and keep `rs_par_str` in sync. If any key fails, nothing is changed and the reply is `ERR`. Log the old and new values with `print_parameter()`-style output.
2. `fec set client=` (server): create `fec_override` from `g_fec_par` if it does not exist, apply the keys, bump the version, and call `fec_encode_manager.set_src_par(fec_override)`.
3. `fec reset client=`: `set_src_par(&g_fec_par)`, free the override, bump the global version so the encoder reloads at the next group.
4. `fec show [client=]`: show the effective parameters and their source (`global` or `override`).
5. Help text and reply note: "affects packets sent by this side only".

### Phase 4: Clients

1. `client list`: walk `conn_manager.mp` up to `limit`. Show address, `created_time`, `last_active_time`, session count, `stat_t` totals, `fec_decode_manager.recovered_packet_num` and whether there is an override.
2. `client show <addr>`: one client, with its FEC parameters and its first `limit` sessions.
3. `client kill <addr>`: call `conn_manager.kill()`. Log `client <addr> killed by mgmt` with the session count.
4. Add the recovered-packet counter to the decoder (as described for `fec_manager.cpp`).

### Phase 5: Sessions and Statistics

1. Add `conv_stat_t` updates in the client and server data paths. The update is one map lookup per packet on a map that is already hot. Measure it (section 7).
2. `session list`:
   - Client side: conv, local address, idle time, counters.
   - Server side: conv, fd, idle time, counters.
3. `session kill`: `conv_manager.c/s.erase_conv(conv)`. On the server, this closes the socket through `server_clear_function()`.
4. `stats [client=] [reset=1]`: totals for the instance (the sum over clients on the server) or for one client. `reset=1` calls `stat_t::reset()`, clears the session counters and sets `recovered_packet_num` to 0.

### Phase 6: JSON, Documentation, Tests

1. JSON output for every read command, sharing one data-collection step with the text output.
2. `doc/runtime-management.md`, the README section, and `speederctl --help`.
3. `tests/mgmt_smoke.sh` and the measurements in section 7.

## 7. Testing

The project has no test framework, so testing is a shell script run in the `dev` container plus a few manual checks.

`tests/mgmt_smoke.sh` (needs `socat` in the Docker image; add it to the `Dockerfile`):

1. Start a UDP echo service on 127.0.0.1:7777 with `socat`.
2. Start a server with `--mgmt-sock /tmp/s.sock` and a client with `--mgmt-sock /tmp/c.sock`, with `--random-drop 100` (1%) so that FEC recovery happens.
3. Send traffic from two different local ports through the client.
4. Check that:
   - `info` on both sides returns `OK`.
   - `client list` on the server shows 1 client with 2 sessions.
   - `session list` on the client shows 2 sessions with non-zero counters.
   - `stats` shows `recovered > 0`.
   - `fec set fec=10:5` on the client is accepted and `fec show` returns the new value. Traffic still flows.
   - `fec set mtu=50` returns `ERR` and leaves the parameters unchanged.
   - `fec set client=<addr> fec=5:5` on the server changes only that client. `fec reset` restores it.
   - `session kill` removes the session. New traffic from the same port creates a new conv.
   - `client kill` removes the client. New traffic creates a new client.
   - `client list` on the client returns `ERR not available in client mode`.
   - A 5000-byte request without a newline returns `ERR request too long`, and the instance keeps working.
   - Starting a second instance with the same `--mgmt-sock` fails with a clear message. After a `kill -9`, a restart replaces the stale socket.
   - The socket file mode is `0600`.
5. Check that the FIFO still works: `echo "fec 5:5" > fifo`.

Measurements before and after phase 5:

- Throughput and CPU on loopback with `iperf3 -u` through the tunnel. The goal is no measurable difference.
- `client list` and `session list limit=100000` with about 200 clients and many sessions, created with a script. Measure the time spent in the handler and check that packet latency stays stable during the call.

## 8. Risks

| Risk | Mitigation |
|---|---|
| Kill commands leave a pointer that is no longer valid (`clear_it`, watchers, timers) | Reuse the existing `erase()` / `erase_conv()` cleanup. Handle `clear_it` explicitly. Test kills during traffic and run under ASan in the `dev` container (`make debug` with `-fsanitize=address`). |
| Per-session counters cost memory (up to 200 × 10000 × 32 bytes ≈ 64 MB in the worst case) | Acceptable at the current limits. Counters are created only for sessions that exist. |
| A large listing stalls the event loop | `limit` with a default of 1000 and a reported `truncated` flag. |
| Behaviour change from the F1 fix | It is a fix. Document it in the commit message and the changelog line. |
| Endpoint misuse by other local users | Mode `0600`. The socket is disabled unless the option is set. |

## 9. Not in Scope

The user story's open questions, resolved here as "not now":

- Saving runtime changes to a configuration file.
- Windows or macOS management endpoint.
- TCP endpoint on localhost.
- Blocking an address after `client kill`.
