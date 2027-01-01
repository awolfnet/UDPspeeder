# User Story: Server Status Query in speederctl

## 1. User Story

As a network administrator operating a UDPspeeder2 server,

I want a `speederctl` command that shows the status of the running server: which IP addresses and ports it listens on, how much traffic each listen address has received, sent and dropped, including packets the FEC decoder discards, which version is running and how long it has been running,

So that I can check at a glance that the server is up with the expected build and listen addresses, see which addresses and ports clients actually use, and tell an address or port that gets no traffic from one that only gets invalid packets, without reading logs or restarting the process.

## 2. Background

`speederctl` (see `client-management-cli.md`) talks to the running server through the `--mgmt-sock` Unix domain socket. Today it has `ping` and the `client` commands, which show traffic per client. Nothing shows the server as a whole:

- The listen addresses are logged once at startup (`now listening at N addresses: ...`) and cannot be queried afterwards.
- Traffic is counted only per client, in `conn_info_t::stat` (`stat_t`). These counters disappear when a client is removed by timeout or `client kill`, and they are not split by listen address. Since port hopping phase 1 (`port-hopping-phase1-multi-listen.md`), a client can move between listen addresses, so per-client counters cannot tell how much traffic each listen address carried.
- The version (git commit) is printed only by `speederv2 -h`, from `gitversion` in `git_version.h`, which the makefile generates. Nothing tells which build a running process is.
- The start time of the process is not recorded.
- Dropped packets (oversized, failed `de_cook`, `max_conn_num` reached) are only logged, some of them only at debug level, and are not counted anywhere.
- Packets the FEC decoder discards (`fec_decode_manager_t::input()`: replays, duplicates, malformed FEC headers, groups that cannot be decoded) are counted as received in `stat_t`, but nothing tells how many of them were discarded or why. Most of these cases are logged only at debug or trace level.
- `speederctl` has no version information, so a tool built from a different commit than the server cannot be spotted.

### Scope

In scope:

- Server mode only (`-s`), on Linux, through the existing management endpoint.
- A new read-only command `status` in `speederctl` and the endpoint.
- Traffic counters per listen address, for original and FEC packets, in both directions.
- Counters of dropped packets per listen address, by reason.
- Counters of packets discarded by the FEC decoder per listen address, by reason.
- Version and uptime of the server process.
- The version of `speederctl` itself.

Out of scope:

- Client mode (`-c`). Like the `client` commands, `status` is rejected on a client-mode instance.
- Resetting counters. They count from process start.
- Rates (packets or bytes per second). Scripts can compute them from two queries.
- Changing listen addresses at runtime.
- Drop and FEC decoder discard counters per client. They are counted per listen address only; `client list` and `client show` do not change.

### Terms

| Term | Meaning | Code |
|---|---|---|
| Listen address | One local IP:port the server receives on | `listen_sock_t::addr` in `tunnel_server.cpp` |
| Original packet | A packet exchanged with the `-r` target: after FEC decoding on RX, before FEC encoding on TX | `stat_t` original counters |
| FEC packet | A packet on the wire between client and server, including redundant packets | `stat_t` FEC counters |
| RX / TX | Seen from the server: RX = from clients, TX = to clients | same as `client list` |

## 3. Workflow

### 3.1 Running the Command

```text
speederctl -S /run/speederv2.sock status
speederctl -S /run/speederv2.sock --json status
```

- `status` takes no arguments. Extra arguments are rejected with a usage error.
- It works like the other commands: exit status 0 on success, an error and a non-zero status on failure.
- On a client-mode instance it fails with a clear error, for example `status is only available in server mode`.
- `speederctl -h` lists the command.

`speederctl` also reports its own version:

- `speederctl --version` prints `speederctl` and its git commit, and exits with 0. Like `-h`, it is handled before any other check: it does not need `-S`, ignores the other arguments and does not connect to the server.
- `speederctl -h` shows the same version in its first line.
- The text output of `status` ends with a `ctl version` line, added by `speederctl` itself after the server's reply, only when the command is `status`, the output is text and the server replied `OK`. No other command gets this line, so the server version and the tool version are shown together. The JSON output of `status` contains only what the server returns and is passed through unchanged; scripts get the tool version from `speederctl --version`.
- Both versions use the same rules: first 10 characters in text output, `unknown` when empty.
- A different tool and server version is not an error. Both are shown, and the administrator decides.

### 3.2 Output: Server

The first part of the output describes the server process:

- **Version**: the git commit the server was built from, taken from `gitversion` in `git_version.h`. The text output shows the first 10 characters, as `speederv2 -h` does. The JSON output gives the full string. If the build had no git information (empty string), it shows `unknown`.
- **Start time**: the wall-clock time the server started, in local time with time zone in the text output, and as a Unix timestamp in seconds in the JSON output. It is recorded once at start and never recomputed. If the system clock is changed later, start time + uptime may differ from the current time; uptime is the authoritative value.
- **Uptime**: time since start, in the same format as the other durations of `speederctl` (`5m02s`, `2h13m`, `1d03h`). JSON gives milliseconds. Uptime is measured with the monotonic clock, so changing the system time does not change it.
- **Clients**: the current number of clients and the `max_conn_num` limit, as in the summary line of `client list`.

### 3.3 Output: Listen Addresses

One row per listen address, in the order they were bound at startup (the same order as the startup log). A listen address is one IP:port pair: every combination of `--listen-address` and `--listen-port` has its own row and its own counters. For example, `192.168.0.1:4096` and `192.168.0.1:5000` are two rows, and so are `192.168.0.1:4096` and `10.254.0.1:4096`. Counters are not combined per IP or per port. A server started with `-l` only has exactly one row, the `-l` address. Each row shows:

- The listen address (IP:port). IPv6 addresses are written as `[addr]:port`.
- The number of clients currently using this address, that is, whose most recent valid packet arrived on it.
- RX: original packets and bytes, and FEC packets and bytes, received from clients on this address.
- TX: original packets and bytes, and FEC packets and bytes, sent to clients from this address.
- Dropped: packets received on this address and dropped, counted separately by reason (see below).

A total row sums every column of all listen addresses, including the client count and the drop counters. No subtotals per IP or per port are shown; scripts can compute them from the JSON output.

How traffic is assigned to a listen address:

- **RX FEC**: every packet received on the listen socket that passes `de_cook` and is accepted for a client is counted on that socket. This includes packets the FEC decoder discards afterwards, exactly as in the per-client counters. Those packets are also counted in the FEC decoder counters below, so they are a subset of RX FEC, not drops.
- **TX FEC**: every packet the FEC encoder outputs for a client is counted on the listen socket it is sent from, when it is sent. The packets of one group can leave from different listen sockets (`connection-pool.md`). A `sendto` failure does not uncount it, exactly as in the per-client counters.
- **RX original**: a packet delivered to the `-r` target is counted on the listen socket where the FEC packet that completed it arrived. FEC groups may span listen addresses when a client switches; counting where the group completes is accepted.
- **TX original**: a packet from the `-r` target is counted on the client's current listen socket at the time it is handed to the FEC encoder.

Rules for the counters:

- Counters start at zero when the process starts and only increase. They are not reset when a client times out or is killed, so they keep the traffic of clients that are gone. This is the difference from the per-client counters of `client list`.
- The listen-address counters are updated at the same points as the per-client `stat_t` counters, so they have the same meaning. For clients that have existed only on one listen address, their `client show` values add up to that address's counters; the totals over all listen addresses equal the totals of all traffic the server has handled since start.
- Counting is always on, whether or not `--mgmt-sock` is given; it costs only a few additions per packet.
- Keepalives and probes of the connection pool are neither traffic nor drops and are not counted.
- Dropped packets are not counted in RX; they are counted only in the drop counters below.
- With `--disable-fec` the decoder is not used, so RX original equals RX FEC and the FEC decoder counters stay 0.

Dropped packets are counted per listen address, as packet counts, one counter per reason. These are the reasons `local_listen_cb` drops a packet today:

| Reason | Counter | Today |
|---|---|---|
| Packet larger than `max_data_len` (truncated) | `drop.oversize` | `huge packet ... dropped` warning |
| Fails `de_cook`: wrong key, wrong format, garbage | `drop.invalid` | `de_cook error` at debug level |
| From a new client while `max_conn_num` clients exist | `drop.conn_limit` | `new connection ... ignored` warning |
| Packet number already received or too old (added by `client-session.md`) | `drop.replay` | - |
| Keepalive or probe of an unknown session (added by `client-session.md`) | `drop.unknown_session` | - |
| Packet of a connection ended with `conns kill` (added by `speederctl-connections.md`) | `drop.killed` | - |

- A packet is counted under exactly one reason, the first check it fails, in the order above.
- Received packets on a listen address = RX FEC packets + accepted keepalives and probes + all dropped packets on it, apart from `recvfrom` errors, which have no packet and are not counted.
- The text table shows one `DROP` column with the sum of all reasons per listen address; `status` JSON gives each reason separately. To keep the table readable, the per-reason split appears only in JSON. (Alternative layouts are decided during implementation, as long as JSON has every reason.)
- Drop counters follow the same rules as the traffic counters: from process start, only increase, kept after clients are removed.
- If a later change adds a new reason for dropping a packet on a listen socket, it adds a new counter; existing counters keep their meaning.

#### FEC Decoder Discards

Packets that pass `de_cook` and are accepted for a client go to the client's FEC decoder (`fec_decode_manager_t::input()`). The decoder discards some of them on purpose. They are counted per listen address, as packet counts, one counter per reason:

| Reason | Counter | Today in `fec_decode_manager_t::input()` |
|---|---|---|
| Late: the packet belongs to a group that is already decoded or discarded and still known to the decoder. With redundancy, this is **normal**: once enough packets of a group arrived, the rest of the group is not needed. | `fec_drop.late` | rejected by `anti_replay` (trace level); `fec already done` (debug) |
| Replay: a replayed packet inside the anti-replay window. The window rejects the sequence number and the group is no longer known to the decoder | `fec_drop.replay` | rejected by `anti_replay` (trace level) |
| Duplicate: the same index of the same group arrived again | `fec_drop.duplicate` | `dup fec index` (debug) |
| Malformed: FEC header or group parameters are invalid or do not match earlier packets of the group | `fec_drop.malformed` | `len =`, `len<0`, `type==1&&len<2`, `unexpected type==0&&data_num==0`, `data_num+redundant_num>max_fec_packet_num`, `inner_index>=data_num+redundant_num`, `inner_index>=mp[seq].data_num`, `existing inner_index>=data_num`, `type mismatch`, `unexpected mp[seq].data_num!=...`, `unexpected tmp_seq==seq`, `inner_mp.size()>data_num` (warn) |
| Decode failed: the group had enough packets, but decoding failed or gave invalid data | `fec_drop.decode_failed` | `blob_decode failed`, `invalid len ...`, `data_check_ok==0` (warn) |
| Incomplete: the group was discarded before enough packets arrived to decode it, because its buffer slot was reused | `fec_drop.incomplete` | `[dec][failed]` (debug or trace) |

- A late packet and a replayed packet both fail the anti-replay check. They are told apart by whether the decoder still has the group (`mp` contains the sequence number): if it does, the packet is late; otherwise it is a replay.
- The anti-replay window holds the last 30000 sequence numbers for at most 120 seconds (`anti_replay_buff_size`, `anti_replay_timeout`). A packet older than that passes the anti-replay check and is accepted by the decoder as a new group, as today. That group never completes, so the packet is counted in `incomplete` when the group is discarded, not in `replay`. Detecting such old packets would change the decoder's behavior and is out of scope.
- `late`, `replay`, `duplicate` and `malformed` count the packet that was just received, on the listen socket it arrived on.
- `decode_failed` and `incomplete` concern a whole group. They count the packets of that group that were received but never led to a delivered original packet: for mode 0, all received packets of the group; for mode 1, the received redundant packets plus the data packets not already delivered by `decode_fast_send`. They are counted on the listen socket of the packet whose arrival caused the failure or the slot reuse, which may be a different one when the client has switched listen addresses. This is accepted, as for RX original.
- Groups still pending in a decoder when the client is removed (timeout, `client kill`) are not counted.
- Each received packet is counted under at most one reason.
- The text table shows two columns: `FEC LATE` with `late` alone, and `FEC DROP` with the sum of all other reasons. `late` is kept out of `FEC DROP` because late packets are normal and would hide real problems; a non-zero `FEC DROP` points to a problem. JSON gives every reason separately.
- The counters follow the same rules as the other counters: from process start, only increase, kept after clients are removed. A new discard reason added later gets a new counter.

### 3.4 Scripting

- The JSON output contains all values as raw numbers: packets, bytes, milliseconds and the Unix start time. No values are rounded or formatted.
- The field names are stable, like those of the `client` commands.

## 4. Example Output (Illustrative)

The exact layout is decided during implementation.

```text
$ speederctl -S /run/speederv2.sock status
version     a522d4d6f1
started     2026-12-06 09:14:02 +0800
uptime      2d05h
clients     3 (max 200)

LISTEN               CLIENTS  RX PKT   RX BYTES  RX FEC PKT  RX FEC BYTES  TX PKT   TX BYTES  TX FEC PKT  TX FEC BYTES  DROP   FEC LATE  FEC DROP
192.168.0.1:4096     2        1208866  1.1G      1405230     1.3G          1185432  982M      1380119     1.1G          12     452110    31
192.168.0.1:5000     1        3402117  2.9G      3980021     3.6G          3519004  3.4G      4102230     4.1G          0      1120387   20457
192.168.0.1:5001     0        0        0B        0           0B            0        0B        0           0B            0      0         0
192.168.0.1:5002     0        0        0B        0           0B            0        0B        0           0B            48210  0         0
[2001:db8::10]:4096  0        15233    14M       17730       17M           14980    13M       17420       16M           0      5602      0
TOTAL                3        4626216  4.0G      5402981     4.9G          4719416  4.3G      5499769     5.2G          48222  1578099   20488

ctl version a522d4d6f1
```

Here `192.168.0.1:5001` has never received anything, which may mean the port is blocked on the path or not used by any client. `192.168.0.1:5002` receives packets, but all of them are dropped, for example a scanner or a client with the wrong key; the JSON output tells which reason. `192.168.0.1:5000` has many FEC discards beyond the normal late packets, for example groups that could not be decoded because the loss on that path is higher than the redundancy; the JSON output tells which reason.

JSON (illustrative, shortened). The `rx` / `tx` objects and the `count` / `max` fields use the same names and structure as the JSON of `client list` and `client show`:

```json
{
  "version": "a522d4d6f1c2...",
  "start_time": 1796519642,
  "uptime_ms": 191520000,
  "clients": { "count": 3, "max": 200 },
  "listen": [
    {
      "addr": "192.168.0.1:4096",
      "clients": 2,
      "rx": { "pkt": 1208866, "byte": 1180210333, "fec_pkt": 1405230, "fec_byte": 1390211024 },
      "tx": { "pkt": 1185432, "byte": 1029581233, "fec_pkt": 1380119, "fec_byte": 1201110238 },
      "drop": { "oversize": 0, "invalid": 12, "conn_limit": 0 },
      "fec_drop": { "late": 452110, "replay": 0, "duplicate": 31, "malformed": 0, "decode_failed": 0, "incomplete": 0 }
    }
  ],
  "total": { "clients": 3, "rx": { "...": "..." }, "tx": { "...": "..." }, "drop": { "...": "..." }, "fec_drop": { "...": "..." } }
}
```

```text
$ speederctl --version
speederctl a522d4d6f1
```

## 5. Implementation Guide

### 5.1 General Requirements

- Build on the existing management endpoint in `mgmt.cpp`, the reply format, the formatting helpers (`fmt_duration`, `fmt_bytes`, `fmt_table`, `json_*`) and the request handling of the `client` commands.
- Do not add threads. The command is handled in the libev loop like the others.
- Counting must not noticeably slow down the receive and send paths: a few integer additions per packet, no lookups by address.
- `ping`, the `client` commands, `--fifo` and all existing options keep working unchanged. The existing per-client counters and `--report` output do not change.
- Non-Linux builds still compile and work as today.

### 5.2 Version

- The makefile writes `git_version.h` (`const char *gitversion = "...";`). It defines a variable, not a declaration, so it can be included in only one translation unit; today that is `main.cpp`. Make the version reachable from `mgmt.cpp` without a second definition, for example by declaring `extern const char *gitversion;` in a header, or by passing it through a small accessor defined in `main.cpp`.
- Do not change how the makefile generates the file.
- `speederctl.cpp` is the only source file of `speederctl`, so it can include `git_version.h` directly. Every makefile target that builds `speederctl` already depends on `git_version`; keep it that way.
- `speederctl` stays standalone: it does not link any other project source to get its version.

### 5.3 Start Time and Uptime

- Record the start time once in server startup, before the listen sockets are bound: the wall-clock time (`time()`) for display, and `get_current_time()` (monotonic, milliseconds) for the uptime.

### 5.4 Per-Listen-Address Counters

- Add counters to `listen_sock_t` in `tunnel_server.cpp`: RX and TX, each with original and FEC packets and bytes. Reuse `inner_stat_t` if it fits.
- Update the counters next to the existing `stat_t` updates, not in `my_send()` or the delay manager: at send time only the fd in `dest_t` is known, and finding the listen socket from it would need a lookup.
- RX: `local_listen_cb` gets `listen_sock_t *` from the watcher; count RX FEC and RX original there, around the call to `from_fec_to_normal()`.
- TX: store a pointer to the client's `listen_sock_t` in `conn_info_t` next to `local_listen_fd`, and update it where `local_listen_fd` is updated (new client, listen address change). Count TX original and TX FEC through it around the call to `from_normal_to_fec()`, including the FEC timeout path that calls it without data.
- `listen_socks` is sized once at startup and never resized, so pointers into it stay valid for the life of the process.
- Expose the list of listen sockets and their counters read-only to `mgmt.cpp` through a small function, rather than making `listen_socks` global.
- Count drops in `local_listen_cb` at the three existing `return` points listed in section 3.3, on `ls`, which is already at hand there. Do not change the log messages or their levels.
- FEC decoder discards: `fec_decode_manager_t::input()` returns only `-1` or `0` today, without a reason. Let the caller pass a pointer to the counters of the current listen socket, for example as an optional argument of `from_fec_to_normal()` and `input()`, and increment the matching counter at each discard point listed in section 3.3. The pointer is null in client mode and in every other caller, which then count nothing. Do not change the decoder's return values, its log messages or their levels.
- For `decode_failed` and `incomplete`, the number of undelivered packets is taken from the group's `group_mp` when the group fails or its slot is reused, minus the data packets already delivered in mode 1. Track delivery per group if the existing state does not tell it.
- The client count per listen address is computed when the command runs, by walking `conn_manager` once, as `client list` does.

### 5.5 Logging

- No new log output is needed. `status` requests are not logged above debug level.
- Counting drops and FEC decoder discards does not replace or change the existing log messages or their levels.

### 5.6 Testing

- Use `tools/udp_test.py` for traffic through the tunnel, against a server with several `--listen-address` / `--listen-port` addresses, and compare the reported counters with what the script sent and received.
- Cover at least: traffic on one address only; a client switching addresses; FEC on and off (`--disable-fec`); packets with a wrong key (`drop.invalid`); `max_conn_num` reached (`drop.conn_limit`); oversized packets (`drop.oversize`); FEC with redundancy and no loss (only `fec_drop.late` grows); loss higher than the redundancy (`fec_drop.incomplete`); duplicated packets (`fec_drop.duplicate`); packets replayed inside the anti-replay window (`fec_drop.replay`); packets replayed after the window, which end up in `fec_drop.incomplete`; a client killed with `client kill` and its counters still present.

## 6. Relation to Other User Stories

- `client-management-cli.md`: `status` is a new command on the same endpoint and tool, using the same protocol, output style, error handling and exit codes. The per-client counters stay as they are; `status` adds counters per listen address that survive client removal.
- `port-hopping-phase1-multi-listen.md`: that story left listing listen sockets and per-socket statistics in `speederctl` out of scope. This story adds them. It relies on the fixed set of listen addresses and on clients moving between them (section 3.3 there).
- Later port hopping phases: per-listen-address counters show whether client-side hopping spreads traffic over the ports as intended, which ports are blocked, and which ports receive only invalid packets.

## 7. Decisions

- Traffic is counted per IP:port listen address; nothing is combined per IP or per port.
- Counters count from process start and are never reset; resetting is out of scope.
- Dropped packets are counted per listen address and per reason: oversized, failed `de_cook`, `max_conn_num` reached. Only packet counts, no bytes.
- `speederctl` reports its own version: with `--version`, in `-h`, and in the text output of `status` next to the server version. A version difference is shown, not treated as an error.
- The version of both programs is the git commit from `git_version.h`.
- Listen-address counters have the same meaning as the per-client `stat_t` counters and are updated at the same points. Packets the FEC decoder discards after `de_cook` count as RX FEC, not as drops, and are also counted separately by discard reason.
- Late redundant packets of an already decoded group are counted as `fec_drop.late`, separate from real replays. In the text output they have their own `FEC LATE` column and are left out of the `FEC DROP` column, because they are normal.
- Drop and FEC decoder discard counters exist per listen address only, not per client; `client-management-cli.md` is not changed.
- The JSON of `status` follows the structure and field names of the `client` commands.

## 8. Acceptance Criteria

- [ ] `speederctl status` shows the server version, start time, uptime, current number of clients and the `max_conn_num` limit.
- [ ] The version is the git commit from `git_version.h`; text output shows 10 characters, JSON the full string, `unknown` when empty.
- [ ] Uptime does not change when the system clock is changed.
- [ ] `status` lists every listen address the server bound at startup, in startup order, including IPv6 addresses.
- [ ] Each IP:port pair is a separate row with its own counters; nothing is combined per IP or per port.
- [ ] For each listen address it shows the current number of clients, and RX and TX original and FEC packets and bytes; a total row sums them.
- [ ] Traffic is counted on the listen address it actually arrives on or leaves from; after a client switches listen address, new traffic is counted on the new one.
- [ ] Counters keep the traffic of clients that have timed out or been killed.
- [ ] Dropped packets are not counted in RX.
- [ ] Packets dropped as oversized, as failing `de_cook` and because `max_conn_num` is reached are counted per listen address, each under its own reason, and each packet under exactly one reason.
- [ ] The text output shows the total drops per listen address; the JSON output shows each reason separately.
- [ ] Drop counters are kept after clients are removed, and the existing drop log messages are unchanged.
- [ ] Packets discarded by the FEC decoder are counted per listen address under `late`, `replay`, `duplicate`, `malformed`, `decode_failed` or `incomplete`, and still counted in RX FEC.
- [ ] The text output shows `FEC LATE` (late packets only) and `FEC DROP` (all other FEC decoder reasons) as separate columns.
- [ ] With redundancy and no loss, only `fec_drop.late` grows: the text `FEC LATE` column grows and `FEC DROP` stays 0.
- [ ] `decode_failed` and `incomplete` count the received packets of the failed group that were never delivered.
- [ ] With `--disable-fec`, all FEC decoder counters stay 0.
- [ ] The FEC decoder's return values, log messages and client-mode behavior are unchanged.
- [ ] `--json status` gives all values as raw numbers with stable field names, using the same `rx` / `tx` structure and names as `client list`.
- [ ] A server started with `-l` only shows one row with the `-l` address.
- [ ] The listen-address counters use the same counting points as the per-client counters; with FEC disabled, original and FEC counts are equal.
- [ ] `status` with arguments fails with a usage error; on a client-mode instance it fails with a clear error.
- [ ] Counting does not noticeably change forwarding latency or CPU use.
- [ ] `ping`, `client` commands, `--report`, `--fifo` and all existing options behave as before.
- [ ] Non-Linux builds still compile.
- [ ] `speederctl --version` prints the tool's git commit without `-S` and without connecting to the server, whatever other arguments are given, and `speederctl -h` shows it too.
- [ ] The `ctl version` line is printed only for a successful `status` in text mode.
- [ ] The scenarios in section 5.6 are tested with `tools/udp_test.py`.
- [ ] The text output of `status` shows both the server version and the `speederctl` version; the JSON output is the server's reply, unchanged.
- [ ] `speederctl` gets its version from `git_version.h` and is still built standalone by the makefile.
- [ ] `speederctl -h` and the usage documentation describe `status`, the drop counters and `--version` with examples.
