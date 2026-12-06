# User Story: Runtime Client Management CLI (Server Mode)

## 1. User Story

As a network administrator operating a UDPspeeder2 server,

I want a command-line tool that connects to the running server and lets me see which clients are connected and disconnect a client,

So that I know who is using the server and how much traffic each client sends and receives, and can remove a dead client connection at once, without waiting for the timeout, restarting the process or interrupting other clients.

## 2. Background

The server can serve up to `max_conn_num` (200) clients at once. Each client has its own `conn_info_t` in `conn_manager_t`, identified by its observed source IP:port. See `CONNECTION_MODEL.md`, section 2.

Today the administrator cannot work with clients at runtime:

- Clients are visible only through `new connection from ...` and `inactive conn cleared` log lines.
- Per-client traffic is printed to the log only periodically, and only when `--report` is set.
- A client cannot be removed by hand. Its state is released only after it has had no sessions and no traffic for `server_conn_timeout` (200 seconds).
- The only runtime interface, `--fifo`, is one-way and can only change global parameters.

### Scope

This story covers only the management endpoint, the CLI tool and client commands on the server. The following are out of scope and will be covered by later stories, which will build on the same endpoint and tool:

- Viewing or changing FEC parameters, globally or per client.
- Listing or closing sessions (conv).
- Resetting statistics.
- Commands for the client-mode instance.

### Terms

| Term | Meaning | Code |
|---|---|---|
| Server | A running `speederv2` process started with `-s` | `program_mode == server_mode` |
| Client | A remote peer as seen by the server, identified by its observed IP:port | `conn_info_t` in `conn_manager_t` |
| Session | One conversation inside a client, identified by a 32-bit conv ID | `conv_manager_t` entry in `conn_info_t` |

## 3. Workflow

### 3.1 Connecting to the Server

- The administrator starts `speederv2 -s` with a new option that enables a local management endpoint, for example `--mgmt-sock /run/speederv2.sock`.
- The administrator runs a separate tool, for example `speederctl`, on the same host and points it at that endpoint, for example `speederctl -S /run/speederv2.sock client list`.
- Each command gets a reply. On success, the tool prints the result and exits with 0. On failure, it prints an error message and exits with a non-zero status.
- If the process is not running or the endpoint is not reachable, the tool says so clearly.
- If the endpoint is enabled on a client-mode instance, client commands are rejected with a clear error saying they are only available on the server.

### 3.2 Listing Clients

`client list` shows one row per client, with:

- Address (IP:port).
- Local listen address the client's packets arrive on.
- Time since first seen.
- Time since the last packet.
- Number of active sessions.
- Packets and bytes in each direction (client to server, server to client), from the existing `stat_t` counters.

A summary line shows the number of clients and the `max_conn_num` limit.

### 3.3 Showing One Client

`client show <ip:port>` shows everything from `client list` for that client, plus the original and FEC packet and byte counts in each direction, as `stat_t` records them.

If no client has that address, the command fails with a clear error.

### 3.4 Disconnecting a Client

`client kill <ip:port>` removes the client immediately. Its purpose is to clean up dead connections, for example a client that has stopped sending, or the stale entry left behind when a client's address changed after NAT rebinding, without waiting for `server_conn_timeout`. It is not an access-control feature:

- Its FEC encoder and decoder state, anti-replay window, timers and statistics are freed.
- All of its sessions are removed, and the sockets the server opened to the `-r` target for those sessions are closed.
- Other clients are not affected.
- If the client keeps sending, its next valid packet is accepted again as a new client, logged as `new connection from ...`, exactly as after a timeout today.

The address is not blocked after a kill. Blocking or refusing clients is out of scope; it belongs to client authentication and authorization, which this story does not cover.

### 3.5 Scripting

- Every read command supports machine-readable output (JSON) in addition to the default human-readable table.
- Command names and output fields must be stable, so they can be used by scripts and monitoring.

## 4. Command Overview (Illustrative)

The exact syntax is decided during implementation.

```text
speederctl [-S <socket>] [--json] <command>

client list                  list all clients
client show <ip:port>        details of one client
client kill <ip:port>        disconnect one client
```

Example output of `client list` (illustrative):

```text
ADDRESS              LISTEN          FIRST SEEN  LAST PKT  SESSIONS  C->S PKT  C->S BYTES  S->C PKT  S->C BYTES
203.0.113.7:51820    0.0.0.0:4096    2h13m       0.2s      1         1203345   1.1G        1180022   980M
198.51.100.20:40112  0.0.0.0:4096    5m02s       12s       3         5521      2.3M        5410      2.0M
2 clients (max 200)
```

## 5. Implementation Guide

### 5.1 General Requirements

- Build on the existing code: `conn_manager_t`, `conn_info_t`, `conv_manager_t` and `stat_t`.
- Do not add threads. The management endpoint must be handled inside the existing libev loop, like the current FIFO watcher in `tunnel_server_event_loop()`.
- Handling a command must not block packet forwarding. Listing 200 clients must not cause visible latency spikes.
- Keep `--fifo` and all existing options working unchanged.
- Follow the project's coding conventions, architecture and build system. The CLI tool is built by the same `makefile`.
- Design the endpoint protocol and the tool so that later stories can add FEC, session and statistics commands without changing what is defined here.

### 5.2 Management Endpoint

- The endpoint is a Unix domain socket only. No TCP or other transport is provided.
- The endpoint and the CLI tool are Linux only. Builds for other platforms must still compile and run as today; there, the option is unavailable and is rejected with a clear error.
- The endpoint is disabled unless the option is given.
- Create the socket with owner-only permissions (0600) by default, because the endpoint can disconnect clients.
- Use a simple request/reply protocol, for example one line of text per request and one JSON object per reply.
- Reject requests that are too large or malformed, and never let a bad request crash or stall the process.
- Remove the socket file on clean exit, and replace a stale one at startup.

### 5.3 Data Needed for Listing

- `conn_info_t` already has `addr`, `last_active_time`, `stat` and `local_listen_fd`. The listen address can be found from `local_listen_fd` with `getsockname()`, or recorded when the client is created.
- Add the time the client was first seen, set where `local_listen_cb` creates a new `conn_info_t`.
- The session count comes from `conn_info.conv_manager.s.get_size()`.
- If multiple listen ports are added later, the listen address column already shows which port each client uses. No other change to this story is needed.

### 5.4 Removing a Client

- Reuse the cleanup path of `conn_manager_t::clear_inactive0()` (`conn_manager_t::erase()` and the `conn_info_t` destructor), so that sockets, fd64 entries, libev watchers and timers are released the same way. Unlike `clear_inactive0()`, a kill removes the client even when it still has sessions, so all sessions must be cleared first through `conv_manager`, using `server_clear_function` to close their sockets.
- `conn_manager_t::clear_it` must stay valid after a kill. If it points to the removed client, move it before erasing.
- Removing a client while packets for it are queued in the delay manager or FEC encoder must be safe. Packets for a removed client or a closed session are dropped, not sent to a reused fd.

### 5.5 Logging

- Log every `client kill` with the client address and its traffic totals at the time of removal.
- Do not log packet contents or the `-k` key.

## 6. Relation to Other User Stories

- For the peer-to-peer tunnel in `p2p-policy-based-ip-tunnel.md`, `client list` is how the administrator sees the currently learned client endpoint. `client kill` there means "forget the learned endpoint"; the next valid packet learns it again.
- FEC parameter management, session management and statistics reset are left for later stories that extend this endpoint and tool.

## 7. Decisions

- `client kill` does not block the address. Its purpose is cleaning up dead connections, not access control.
- The management feature is for the server on Linux only.
- The endpoint is reachable only through a Unix domain socket, not over TCP.

## 8. Acceptance Criteria

- [ ] A management endpoint can be enabled by a command-line option and is disabled by default.
- [ ] The endpoint is a Unix domain socket with owner-only permissions by default; no TCP endpoint exists.
- [ ] Builds for platforms other than Linux still compile and work as before, and reject the management option with a clear error.
- [ ] A separate CLI tool connects to the endpoint, gets a reply for every command and exits with a meaningful status.
- [ ] `client list` shows every client with address, listen address, first-seen time, time since last packet, session count and per-direction packets and bytes.
- [ ] `client show` shows one client in detail and fails clearly for an unknown address.
- [ ] `client kill` releases all of the client's resources immediately, including its sessions' sockets, without affecting other clients.
- [ ] A killed client that keeps sending is accepted again as a new client.
- [ ] Client commands on a client-mode instance are rejected with a clear error.
- [ ] All read commands support JSON output.
- [ ] Commands do not block or noticeably delay packet forwarding.
- [ ] Malformed or oversized requests do not crash or stall the process.
- [ ] Every `client kill` is logged. Packet contents and keys are never logged.
- [ ] `--fifo` and all existing command-line options keep working unchanged.
- [ ] The CLI tool is built by the project makefile.
- [ ] Usage documentation and examples are provided.
