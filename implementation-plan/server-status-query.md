# Implementation Plan: Server Status Query in speederctl

Implements `userstory/server-status-query.md`.

## 1. Summary

Add a read-only `status` command to the management endpoint and `speederctl`. It shows the server version, start time, uptime, client count, and one row per listen address (IP:port) with traffic, drop and FEC decoder discard counters. `speederctl` also gets `--version`.

- The counters live in a new `listen_stat_t` inside each `listen_sock_t`. Each client holds a pointer to the `listen_stat_t` of its current listen socket.
- Traffic counters are updated next to the existing `stat_t` updates in `from_normal_to_fec()` and `from_fec_to_normal()`, through that pointer. This gives them the same meaning as the per-client counters and needs no lookup.
- Receive drops are counted at the three existing `return` points in `local_listen_cb`.
- FEC decoder discards are counted in `fec_decode_manager_t::input()` through a new optional pointer argument. It is null in client mode and in the existing test code, which then count nothing.
- No threads, no new source files, no build changes. Return values, log messages and log levels do not change.

## 2. Findings in the Current Code That Shape the Plan

| # | Finding | Where | Consequence |
|---|---|---|---|
| F1 | `git_version.h` contains a definition, `const char *gitversion = "...";`, and is included only by `main.cpp`. `print_help()` prints the first 10 characters. The makefile writes it in every target, including those that build `speederctl`. CMake does not generate it but uses the file in the tree. | `main.cpp:13-21`, `makefile:136-138` | `mgmt.cpp` gets the server version from an `extern const char *gitversion;` declaration. `speederctl.cpp`, a single translation unit, includes `git_version.h` directly. |
| F2 | `get_current_time()` uses `CLOCK_MONOTONIC` and returns milliseconds. | `common.cpp:417-422` | It is used for the uptime; `time()` is used only for the start time shown to the user. |
| F3 | `listen_sock_t { fd, addr, watcher }` and the vector `listen_socks` are file-static in `tunnel_server.cpp`. The vector is sized once and never resized. | `tunnel_server.cpp:18-24, 386` | Pointers into `listen_socks` stay valid for the life of the process. The counters go into `listen_sock_t`, and `mgmt.cpp` reads them through an accessor. |
| F4 | `local_listen_cb` gets `listen_sock_t *` from `watcher->data`. It returns early for an oversized packet, a `de_cook` failure and `max_conn_num`. It sets `conn_info.local_listen_fd` / `local_listen_addr` for a new client and on a listen change, before it calls `from_fec_to_normal()`. | `tunnel_server.cpp:160-257` | The drop counters are incremented at the three `return`s. The client's `listen_stat` pointer is set next to `local_listen_fd`, so it already points at the receiving socket when `from_fec_to_normal()` runs. |
| F5 | Per-client counters (`conn_info.stat`) are updated only in `from_normal_to_fec()` (TX: input = original, output = FEC) and `from_fec_to_normal()` (RX: input = FEC, output = original), in both the `disable_fec` and the FEC branch. | `misc.cpp:69-160, 165-205` | The listen counters are updated at the same lines through `conn_info.listen_stat`, if not null. |
| F6 | Every TX path on the server (data from `-r`, FEC timeout, conn timer with `debug_force_flush_fec`) calls `from_normal_to_fec()` from `data_from_remote_or_fec_timeout_or_conn_timer()`. That function copies `conn_info.local_listen_fd` into `dest_t` at the same moment. | `tunnel_server.cpp:57-107, 150` | Counting TX on `conn_info.listen_stat` inside `from_normal_to_fec()` counts each packet on the socket it leaves from, even if it waits in the delay manager and the client switches meanwhile. |
| F7 | `fec_decode_manager_t::input()` returns `-1` or `0` and the caller ignores the value. It has no notion of a discard reason. | `fec_manager.cpp:473`, `misc.cpp:194` | A new optional argument `fec_drop_stat_t *drop_stat = 0` carries the counters. The test calls in `misc.cpp:428-534` keep working unchanged. |
| F8 | After a group is decoded (both modes) or rejected, `anti_replay.set_invalid(seq)` is called. Later packets of that group fail `anti_replay.is_valid()` at line 517, before the `fec_done` and duplicate checks. The group stays in `mp` until its buffer slot is reused. | `fec_manager.cpp:517-529, 602, 611, 652, 657, 697, 760` | Late packets are told apart from replays by `mp.find(seq) != mp.end()` at line 517 (the story's rule). The check must use `find()`, not `mp[seq]`, which would insert an entry. |
| F8a | The anti-replay window holds the last `anti_replay_buff_size` (30000) sequence numbers for at most `anti_replay_timeout` (120 s). The decoder holds `fec_buff_num` (2000) packet slots. A packet whose sequence number has left the window passes `is_valid()`, is accepted as a new group by `mp[seq]` at line 522, never completes, and is erased later when its slot is reused. | `fec_manager.h:16, 185-235`, `fec_manager.cpp:33, 522` | Such a packet is counted as `incomplete`, not `replay`. Only replays inside the window are counted as `replay`, as the user story defines it (section 3.3 there). |
| F9 | When a buffer slot is reused, the old group is erased from `mp`. A `[dec][failed]` line is logged only if `cnt < data_num`. A mode-1 group that never got a redundant packet has `data_num == -1`, so it is erased without a log line, and without `decode_fast_send` its data packets are lost silently. | `fec_manager.cpp:558-579` | `incomplete` is counted at the erase for every group that was neither decoded nor already counted, whatever its `data_num`. |
| F10 | `decode_fast_send` is a compile-time constant, 1 (`fec_manager.cpp:28`). With it, mode-1 data packets (`data_num == 0`) are delivered immediately. After a decode, only the missed packets and the current one are delivered. | `fec_manager.cpp:744-751, 763-780` | `fec_group_t` needs a count of fast-sent packets, so that `decode_failed` and `incomplete` count only undelivered packets. |
| F10a | Fast send does not call `anti_replay.set_invalid()`. A mode-1 data packet received again after it was fast-sent passes the anti-replay check and hits the duplicate check. Rejected late packets do not take a buffer slot, so a group stays in `mp` for more than `fec_buff_num` received packets. | `fec_manager.cpp:517-529, 763-780` | A resent data packet of an open group counts as `duplicate`, not `late`. A replay counts as `replay` only after its group has left `mp`; in tests, resend more than about 3000 packets later with `-f20:10`. |
| F11 | In the two `inner_mp.size()` checks, the current packet has already been inserted into `group_mp` before the check fails. The group is then marked invalid and never decoded. | `fec_manager.cpp:583, 600-613` | The current packet is counted as `malformed`, and the group's other undelivered packets as `decode_failed`. Then the group is marked as counted, so no packet is counted twice. |
| F12 | The `client` commands produce their JSON with nested `rx` / `tx` objects (`pkt`, `byte`, `fec_pkt`, `fec_byte`) and use `count` / `max` for the client summary. | `mgmt.cpp:166-182, 232-237` | `status` reuses the same shapes, and a shared helper builds the `rx` / `tx` objects. |
| F13 | `speederctl` handles `-h` inside the option loop and stops at the first command word. On success it writes the body and returns. | `speederctl.cpp:61-90, 167-171` | `--version` joins `-h` in a pre-scan of the options. The `ctl version` line is printed after the body when the command word is `status`, the output is text and the reply is `OK`. |

## 3. Design Decisions

| Decision | Choice | Reason |
|---|---|---|
| Where the counters live | `struct listen_stat_t` in `connection.h`, a member `stat` of `listen_sock_t` | `connection.h` is already included by `misc.cpp`, `tunnel_server.cpp` and `mgmt.cpp`. |
| How the hot path finds them | `listen_stat_t *listen_stat = 0;` in `conn_info_t`, set wherever `local_listen_fd` is set on the server | One pointer read per packet; null in client mode, so the client is untouched. The user story suggests a pointer to `listen_sock_t`; `listen_stat_t` is used instead because `listen_sock_t` is private to `tunnel_server.cpp`, while `misc.cpp` and the decoder need only the counters. |
| Traffic counter layout | Two `inner_stat_t`, `fec_to_normal` (RX) and `normal_to_fec` (TX), exactly like `stat_t` | The same update code and the same mapping to rx / tx as `get_client_info()`. |
| FEC decoder counter type | `struct fec_drop_stat_t` in `fec_manager.h` | `fec_manager.h` must not depend on `connection.h`. |
| How the decoder gets them | Optional argument of `fec_decode_manager_t::input()`; `from_fec_to_normal()` passes `&conn_info.listen_stat->fec_drop` when `listen_stat` is set | No change to `from_fec_to_normal()`'s signature or to the client and test callers. |
| Per-group bookkeeping | Two new fields in `fec_group_t`: `int fast_sent = 0;` and `int counted = 0;` (1 once the group was delivered by decode or its loss was counted) | Needed for "undelivered packets" (F10) and to count each packet at most once (F11). |
| Start time | Two file-statics in `tunnel_server.cpp`, set at the top of `tunnel_server_event_loop()` before any socket is bound: `time_t server_start_wall` and `u64_t server_start_ms` | Read through the same accessor as the listen sockets. |
| Accessor for `mgmt.cpp` | In `tunnel.h`: `struct listen_info_t { address_t addr; const listen_stat_t *stat; };` and `void get_server_status(std::vector<listen_info_t> &listen, time_t &start_wall, u64_t &start_ms);` | `listen_socks` stays file-static; `mgmt.cpp` gets read-only pointers. |
| Clients per listen address | `mgmt.cpp` walks `conn_manager.mp` once and matches `conn_info->listen_stat` against each row's `stat` pointer | No string comparison; at most 200 clients × 1024 rows is trivial, and with a small `unordered_map<const listen_stat_t*, int>` it is linear. |
| Time zone of the start time | Formatted by the server with `localtime_r()` and `strftime("%Y-%m-%d %H:%M:%S %z")` | The text body is built on the server, like the other commands. |
| Text layout | A key/value block (`version`, `started`, `uptime`, `clients`), a blank line, then the table built with `fmt_table()` | Matches the style of `client show` and `client list`. |
| `--version` precedence | A pre-scan of the option words (before the command word, skipping the value of `-S`) for `-h` / `--help` / `--version`, before any other check | Meets "handled before any other check" without changing how other options parse. |

## 4. Reply Format

### 4.1 Request

`<text|json> status`. Any extra word → `ERR usage: status`. In client mode → `ERR status is only available in server mode`.

### 4.2 Text body

```text
version     a522d4d6f1
started     2026-12-06 09:14:02 +0800
uptime      2d05h
clients     3 (max 200)

LISTEN  CLIENTS  RX PKT  RX BYTES  RX FEC PKT  RX FEC BYTES  TX PKT  TX BYTES  TX FEC PKT  TX FEC BYTES  DROP  FEC LATE  FEC DROP
...
TOTAL   ...
```

- `version`: first 10 characters of `gitversion`, or `unknown` if it is empty.
- Byte columns use `fmt_bytes()`, packet columns raw numbers, `uptime` `fmt_duration()`.
- `DROP` = `oversize + invalid + conn_limit`. `FEC LATE` = `fec_drop.late`. `FEC DROP` = all other `fec_drop` fields.

`speederctl` then appends `\nctl version <10 chars or unknown>\n`.

### 4.3 JSON body

One line, field order as below:

```json
{"version":"<full>","start_time":<unix s>,"uptime_ms":<ms>,
 "clients":{"count":<n>,"max":<max_conn_num>},
 "listen":[{"addr":"<ip:port>","clients":<n>,
            "rx":{"pkt":..,"byte":..,"fec_pkt":..,"fec_byte":..},
            "tx":{"pkt":..,"byte":..,"fec_pkt":..,"fec_byte":..},
            "drop":{"oversize":..,"invalid":..,"conn_limit":..},
            "fec_drop":{"late":..,"replay":..,"duplicate":..,"malformed":..,"decode_failed":..,"incomplete":..}}, ...],
 "total":{"clients":<n>,"rx":{..},"tx":{..},"drop":{..},"fec_drop":{..}}}
```

`version` is the full `gitversion` string, or `unknown` when it is empty, as the user story requires for both outputs.

## 5. Code Changes by File

### 5.1 `fec_manager.h` / `fec_manager.cpp`

- Add:

```cpp
struct fec_drop_stat_t {
    u64_t late, replay, duplicate, malformed, decode_failed, incomplete;
    fec_drop_stat_t() { memset(this, 0, sizeof(*this)); }
};
```

- `fec_group_t`: add `int fast_sent = 0;` and `int counted = 0;`.
- `int input(char *s, int len, fec_drop_stat_t *drop_stat = 0);`. Inside, a local helper macro or lambda `ADD(field, n)` that does nothing when `drop_stat` is null.
- Counting points (line numbers as of today):

| Line | Event | Count |
|---|---|---|
| 479, 493, 499, 503, 509, 513 | header checks fail | `malformed += 1` |
| 517 | `!anti_replay.is_valid(seq)` | `mp.find(seq) != mp.end()` ? `late += 1` : `replay += 1` |
| 522 | `fec_done != 0` | `late += 1` |
| 527 | duplicate index | `duplicate += 1` |
| 535, 549 | type or group parameters mismatch | `malformed += 1` |
| 558-574 | slot reuse erases group `tmp_seq` | if `!counted`: `incomplete += group_mp.size() - fast_sent` |
| 576 | `tmp_seq == seq` | `malformed += 1` |
| 600, 609 | `inner_mp.size()` too large (current packet already inserted, F11) | `malformed += 1`; if `!counted`: `decode_failed += group_mp.size() - 1 - fast_sent`, `counted = 1` |
| 649 | `blob_decode failed` (mode 0) | `decode_failed += group_mp.size() - fast_sent`, `counted = 1` |
| 656 | mode 0 decoded | `counted = 1` |
| 694 | `data_check_ok == 0` (mode 1) | `decode_failed += group_mp.size() - fast_sent`, `counted = 1` |
| 725-760 | mode 1 decoded: `fec_result_ok` | `counted = 1` |
| 725-760 | mode 1: `!fec_result_ok` (invalid len) | `decode_failed += group_mp.size() - fast_sent`, `counted = 1` |
| 765-778 | fast send of a mode-1 data packet | `mp[seq].fast_sent++` |

- The erase branch reads `tmp_it->second` before `mp.erase(tmp_it)`.
- Use `std::max(0, ...)` on the subtractions, as a guard against a bookkeeping bug turning into a huge unsigned count.
- Do not change any `return` value, `mylog` call or `anti_replay` call.

### 5.2 `connection.h`

- After `stat_t`:

```cpp
struct listen_stat_t {           // counters of one server listen socket, from process start
    inner_stat_t fec_to_normal;  // RX: input = FEC packets, output = original packets
    inner_stat_t normal_to_fec;  // TX: input = original packets, output = FEC packets
    u64_t drop_oversize, drop_invalid, drop_conn_limit;
    fec_drop_stat_t fec_drop;
    listen_stat_t() { memset(this, 0, sizeof(*this)); }
};
```

- `conn_info_t`: add `listen_stat_t *listen_stat = 0;  // server only: counters of the current listen socket`, next to `local_listen_addr`.

### 5.3 `misc.cpp`

- `from_normal_to_fec()`: wherever `inner_stat` is updated, do the same on `conn_info.listen_stat->normal_to_fec` if `listen_stat` is set. Take a local `inner_stat_t *ls_stat = conn_info.listen_stat ? &conn_info.listen_stat->normal_to_fec : 0;` once at the top, to keep each update to one branch.
- `from_fec_to_normal()`: the same with `fec_to_normal`. Pass `conn_info.listen_stat ? &conn_info.listen_stat->fec_drop : 0` to `fec_decode_manager.input()`.
- The test functions at lines 428-534 are not changed.

### 5.4 `tunnel_server.cpp`

- `listen_sock_t`: add `listen_stat_t stat;`.
- File-statics `server_start_wall`, `server_start_ms`; set them first thing in `tunnel_server_event_loop()`.
- `local_listen_cb`:
  - `ls->stat.drop_oversize++` before the `huge packet` return.
  - `ls->stat.drop_invalid++` before the `de_cook error` return.
  - `ls->stat.drop_conn_limit++` before the `max_conn_num exceed` return.
  - `conn_info.listen_stat = &ls->stat;` next to both assignments of `local_listen_fd` (new client, listen change).
- `get_server_status()`: fill `listen` from `listen_socks` in vector order, and the two start times.

### 5.5 `tunnel.h`

- Declare `listen_info_t` and `get_server_status()` (section 3). Include `connection.h` if `misc.h` does not already pull it in.

### 5.6 `misc.h`

- Add `extern const char *gitversion;  // defined in git_version.h, included by main.cpp only`.

### 5.7 `mgmt.cpp`

- Include `tunnel.h`.
- Factor the rx / tx JSON out of `client_json()` into `static std::string rx_tx_json(const inner_stat_t &rx, const inner_stat_t &tx)` and use it in both places. The `client` output must stay byte-for-byte the same.
- Add `drop_json()`, `fec_drop_json()`, and a `listen_stat_t` sum for the total row.
- `cmd_status(bool json)`:
  1. `get_server_status()`.
  2. Count clients per `listen_stat_t *` in one walk of `conn_manager.mp`.
  3. Build the text (section 4.2) or the JSON (section 4.3).
- `handle_request()`: `if (cmd == "status")` before `client`: server-mode check, argument check, `cmd_status(json)`.
- Request logging stays the existing `log_debug` line.

### 5.8 `speederctl.cpp`

- `#include "git_version.h"`; a helper `short_version()` returning 10 characters or `unknown`.
- Pre-scan option words (stop at the first word that is not an option, skip the word after `-S`; a trailing `-S` without a value is left to the main loop, which reports it): `-h`/`--help` → usage, exit 0; `--version` → `printf("speederctl %s\n", short_version())`, exit 0. Whichever comes first wins. The main loop keeps its `-h` branch for safety and ignores `--version`.
- `usage()`: first line `speederctl <version>: manage a running speederv2 server through its management socket`. Add `status` and `--version` to the lists, and a line explaining `DROP`, `FEC LATE` and `FEC DROP`.
- Remember the command word. After printing an `OK` body: if `!json && cmd == "status"`, print `\nctl version <short_version()>\n`.

### 5.9 Documentation

`README.md` and `doc/README.zh-cn.md`, in the "Client management" section:

- `speederctl status` and `--json status` with a short example.
- What `DROP`, `FEC LATE` and `FEC DROP` mean, that `FEC LATE` is normal with redundancy, and that the per-reason split is in JSON.
- `speederctl --version`.

### 5.10 Build

No new files. `makefile` and `CMakeLists.txt` do not change. Check that every makefile target that builds `speederctl` still depends on `git_version` (it does today).

## 6. Phases

Each phase builds and runs on its own.

| Phase | Content | Done when |
|---|---|---|
| 1. Version and uptime | 5.6, 5.8 (`--version`, `-h`, `ctl version`), start times in 5.4, `get_server_status()` in 5.4 / 5.5 returning the start times (and the listen list, unused yet), `cmd_status` with the server block only | `speederctl --version` and `status` show versions, start time and uptime |
| 2. Traffic per listen address | 5.2, 5.3 (traffic only), 5.4 (`listen_stat` pointer), 5.5, table in 5.7 | Totals of `status` match the sum of `client show` for clients that stayed on one address |
| 3. Receive drops | 5.4 drop counters, `DROP` column, `drop` JSON | Each drop reason can be triggered and counted |
| 4. FEC decoder discards | 5.1, decoder pointer in 5.3, `FEC LATE` / `FEC DROP`, `fec_drop` JSON | The tests in 7.4 pass |
| 5. Documentation | 5.9 | Both READMEs and `speederctl -h` reviewed |

## 7. Testing

Traffic through the tunnel is generated with `tools/udp_test.py` (see `tools/udp_test.md`). Counters are read with `speederctl --json status` and compared with a short `python3 -c` or `jq` expression.

For impairment (loss, duplication, replay, switching ports), add a small test helper `tools/udp_relay.py`, standard library only, placed between client and server: it forwards client → server and server → client from one socket, and can drop a given percentage of packets, duplicate packets, resend a packet after a delay, and switch the server port it sends to every N packets. Its source port towards the server stays the same, so a port switch looks like client-side hopping to the server.

### 7.1 Version and uptime

- `speederctl --version`, with and without `-S`, and with an unknown option or command after it: prints the version, exit 0, no connection (check with a non-existent socket path).
- `speederctl -h`: version on the first line.
- `status` text: `version` equals the first 10 characters of `git rev-parse HEAD`, and `ctl version` matches when both are built together. Build `speederctl` from another commit: both are shown, exit 0.
- Build with `make gitversion=` (empty): `unknown` in text and in JSON, and in `speederctl --version`.
- Change the system clock by an hour while the server runs: `uptime` keeps counting normally.
- `status extra` → usage error, exit 1. `status` on a client-mode instance → error, exit 1. `--json status` contains no `ctl version`. `client list` output unchanged.

### 7.2 Traffic per listen address

Server with `--listen-address 127.0.0.1 --listen-port 4096 --listen-port 5000-5001`, `-l` only, and one IPv6 address.

- Traffic with `udp_test.py -b` on one address only: only that row grows; the totals equal the sum of `client show` for that client; `CLIENTS` is 1 on that row.
- `--disable-fec` on both sides: `pkt == fec_pkt` and `byte == fec_byte` in both directions; all `fec_drop` 0.
- Port switching through `udp_relay.py`: new traffic goes to the new row; the client keeps one entry in `client list`; the `CLIENTS` column follows it.
- `client kill`, then `status`: counters unchanged.
- `-l` only: exactly one row.
- With `--jitter` so packets wait in the delay manager while the relay switches ports: TX FEC on each row matches what `tcpdump` sees leaving that port.

### 7.3 Receive drops

- `udp_test.py -c 127.0.0.1:5000 -s 4000` (larger than `max_data_len` = 3600) directly to a listen port: `drop.oversize` grows on that row only.
- `udp_test.py -c 127.0.0.1:5000 -s 100` directly (no tunnel), or a client with a wrong `-k`: `drop.invalid`.
- Start the server with `max_conn_num` reached (lower the constant in a debug build, or start 200 clients): a new client's packets go to `drop.conn_limit`.
- None of these change RX counters or `client list`. Existing warnings still appear.

### 7.4 FEC decoder discards

- `-f20:10`, no loss: only `fec_drop.late` grows (about a third of RX FEC); `FEC DROP` stays 0.
- Relay loss above the redundancy (for example 50% with `-f20:10`): `fec_drop.incomplete` grows, and the originals not delivered match the loss seen by `udp_test.py`.
- Relay duplicates every packet immediately: `fec_drop.duplicate` grows for packets of undecoded groups, `late` for the rest.
- Relay resends packets after the group has left the decoder (more than 2000 packets later) but while it is still in the anti-replay window (fewer than 30000 groups and less than 120 s later): `fec_drop.replay` grows.
- Relay resends packets more than 120 s later: they are not detected as replays and end up in `fec_drop.incomplete` (F8a). This documents the limit; it is not a failure.
- Mode 1 (`--mode 1`) with loss: `incomplete` counts only undelivered packets. Data packets already delivered by fast send are not counted, so with only redundant packets lost `incomplete` stays 0. The branch without fast send (`decode_fast_send` is a constant 1) is covered by the unit test below, built once with the constant set to 0.
- `decode_failed` and `malformed` are hard to reach with real traffic. Cover them with a new block in `unit_test()` in `misc.cpp` (run with `speederv2 --unit-test`) that feeds crafted headers and inconsistent group parameters to `fec_decode_manager_t::input()` with a `fec_drop_stat_t`.
- For every scenario, check that each received packet is counted once at most: `late + replay + duplicate + malformed + decode_failed + incomplete <= rx.fec_pkt` on the `total` row. On a single row it holds only when no client switched listen address, because `decode_failed` and `incomplete` are counted on the socket of the triggering packet.

### 7.5 Performance and safety

- `udp_test.py -w 64 -n 1000000` with and without the change: throughput and CPU use differ by no more than the measurement noise.
- Run phase 4 tests under `make debug OPT=-fsanitize=address,undefined`.

### 7.6 Build

- `make`, `make fast`, `make debug` and the CMake build succeed with no new warnings.
- `make mingw` and `make mac`, where the toolchain is available, still build.

## 8. Risks

| Risk | Mitigation |
|---|---|
| A decoder change alters FEC behavior | Only counter increments and two group fields are added; no return value, log or anti-replay call changes. Phase 4 runs the existing `misc.cpp` FEC tests and the sanitizer build. |
| `mp[seq]` used in a new check inserts a group and changes decoder state | Use `mp.find()` in every new check (F8). |
| A packet counted twice, or an unsigned underflow when subtracting `fast_sent` | The `counted` flag (F11), the `max(0, ...)` guard, and the invariant check in 7.4. |
| Dangling `listen_stat` pointer | It points into `listen_socks`, which is never resized and lives until exit (F3). |
| `client` JSON changes while factoring out `rx_tx_json()` | Compare `--json client list` byte-for-byte before and after. |
| Two definitions of `gitversion` | Only `main.cpp` and `speederctl.cpp` include `git_version.h`; they are linked into different programs. Everything else uses the `extern` declaration. |
