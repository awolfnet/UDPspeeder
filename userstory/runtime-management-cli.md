# User Story: Runtime Management CLI for FEC Parameters, Sessions and Clients

## 1. User Story

As a network administrator operating UDPspeeder2,

I want a command-line tool that connects to a running UDPspeeder2 instance and lets me inspect and change FEC parameters, sessions and clients,

So that I can tune the tunnel for current link conditions, see who is connected and what they are doing, and remove unwanted sessions or clients without restarting the process or interrupting other traffic.

## 2. Background

Today the only runtime interface is the `--fifo` named pipe. It has these limitations:

- It is one-way. A command gets no reply; the result appears only in the program log.
- It can only change parameters: `fec`, `mtu`, `queue-len`, `mode`, `timeout`. It cannot read anything.
- The parameters are global (`g_fec_par`) and apply to every client at once.
- Clients (`conn_info_t` on the server) and sessions (conv entries in `conv_manager_t`) can be seen only through `new connection from ...` and `new conv ...` log lines, and cannot be removed by hand.
- Statistics are only printed periodically to the log when `--report` is set.

Terms used below:

| Term | Meaning | Code |
|---|---|---|
| Instance | One running `speederv2` process, in client or server mode | — |
| Client | A remote peer as seen by the server, identified by its observed IP:port | `conn_info_t` in `conn_manager_t` |
| Session | One conversation inside a client, identified by a 32-bit conv ID | `conv_manager_t` entry |

## 3. Workflow

### 3.1 Connecting to an Instance

- The administrator starts `speederv2` with a new option that enables a local management endpoint, for example `--mgmt-sock /run/speederv2.sock`.
- The administrator runs a separate tool, for example `speederctl`, on the same host and points it at that endpoint, for example `speederctl -S /run/speederv2.sock <command>`.
- Each command returns a reply and an exit status. On success, the tool prints the result and exits with 0. On failure, it prints an error message and exits with a non-zero status.
- If the instance is not running or the endpoint is not reachable, the tool says so clearly.

### 3.2 Instance Information

- Show the instance mode (client or server), the listen address (`-l`), the remote address (`-r`), uptime, version and the main options in effect.
- Show totals: number of clients, number of sessions, packets and bytes sent and received, and FEC recovery counts.

### 3.3 FEC Parameter Management

- Show the current FEC parameters: the `-f` string, mode, MTU, queue length and timeout, plus the parameter version.
- Change any of these parameters at runtime, with the same validation rules as the command-line options.
- Change parameters for the whole instance (the default for all clients).
- On the server, change parameters for one client only, without affecting other clients.
- Reset a client back to the instance defaults.
- Changing parameters must not drop or reset existing sessions.
- A change on one side affects only the packets that side sends. The tool must state this in its help text, so the administrator knows to apply the change on both sides when both directions need it.
- Runtime changes are not saved. They are lost on restart unless the administrator also updates the start command. This must be documented.

### 3.4 Client Management (Server Mode)

- List all clients with: address (IP:port), time since first seen, time since last packet, number of sessions, packets and bytes in each direction, FEC recovery counts, and whether the client uses its own FEC parameters.
- Show details for one client, including its FEC parameters and its sessions.
- Disconnect a client: free its FEC state, sessions and sockets immediately. If the client keeps sending, it is accepted again as a new client.
- Clients are selected by their address in IP:port form, which is the same identity the server already uses.

### 3.5 Session Management

- List sessions, on the server for all clients or for one client, and on the client for the single tunnel.
- For each session show: conv ID, the local address (client side) or the socket to the `-r` target (server side), time since last activity, and packets and bytes in each direction.
- Close a session: remove the conv entry and close its socket on the server side. Later packets for the same conv are handled as a new session, as happens today after `conv_timeout`.

### 3.6 Statistics

- Show statistics on demand, independent of `--report`.
- Reset statistics counters for the instance or for one client.

### 3.7 Scripting

- Every read command supports machine-readable output (JSON) in addition to the default human-readable table.
- Output fields and command names must be stable, so they can be used by scripts and monitoring.

## 4. Command Overview (Illustrative)

The exact syntax is decided during implementation. This list shows the intended scope.

```text
speederctl [-S <socket>] [--json] <command>

info                                   instance mode, addresses, uptime, totals
fec show [--client <ip:port>]          current FEC parameters
fec set  [--client <ip:port>] [--fec x:y,...] [--mode 0|1] [--mtu N] [--queue-len N] [--timeout ms]
fec reset --client <ip:port>           drop per-client override, use instance defaults
client list                            (server only)
client show <ip:port>                  (server only)
client kill <ip:port>                  (server only)
session list [--client <ip:port>]
session kill [--client <ip:port>] <conv>
stats [--client <ip:port>] [--reset]
```

## 5. Implementation Guide

### 5.1 General Requirements

- Build on the existing code: reuse `handle_command()` parsing and validation for FEC parameters, `conn_manager_t`, `conv_manager_t` and `stat_t`.
- Do not add threads. The management endpoint must be handled inside the existing libev loop, like the current FIFO watcher.
- Handling a management command must not block packet forwarding. Listing a large number of sessions must not cause visible latency spikes.
- Keep `--fifo` working unchanged for backward compatibility.
- Follow the existing project's coding conventions, architecture and build system (`makefile`). The CLI tool should be built by the same makefile.

### 5.2 Management Endpoint

- Use a Unix domain socket on Linux. The endpoint is disabled unless the option is given.
- Create the socket with permissions restricted to the owner (0600) by default, because the endpoint can disconnect clients and change parameters.
- Use a simple request/reply protocol, for example one line of text per request and one JSON object per reply, so that the tool and scripts can use it easily.
- Reject requests that are too large or malformed, and never let a bad request crash or stall the instance.
- Remove the socket file on clean exit and replace a stale one at startup.

### 5.3 Per-Client FEC Parameters

- Today `fec_encode_manager_t` reads the global `g_fec_par`. Add an optional per-client parameter set in `conn_info_t` that, when present, is used instead of the global one.
- Use the existing `version` field so the encoder picks up the change at the next FEC group, as it does for global changes now.
- A global change must not overwrite a per-client override.

### 5.4 Removing Clients and Sessions

- Reuse the cleanup path already used by `conn_manager_t::clear_inactive()` and `conv_manager_t::clear_inactive()`, so that sockets, fd64 entries, libev watchers and timers are released the same way.
- Removing a client or session while packets for it are queued in the delay manager or FEC encoder must be safe. Packets for a removed destination are dropped, not sent to a reused fd.

### 5.5 Logging

- Log every command that changes state (FEC change, client kill, session kill, stats reset), with the values before and after where they apply.
- Do not log packet contents or the `-k` key.

## 6. Relation to Other User Stories

- For the peer-to-peer tunnel in `p2p-policy-based-ip-tunnel.md`, `client list` / `info` is how the administrator sees the currently learned client endpoint, which that story requires.
- In that tunnel there is one client and usually one fixed session. `client kill` then means "forget the learned endpoint"; the next valid packet relearns it.

## 7. Open Questions

- Should runtime changes optionally be written back to a configuration file?
- Is a Windows/macOS management endpoint needed, or is Linux only acceptable at first?
- Should the endpoint also be reachable over TCP on localhost, or only by Unix socket?
- Should `client kill` also block the address for a time, or only clear its state?

## 8. Acceptance Criteria

- [ ] A management endpoint can be enabled by a command-line option and is disabled by default.
- [ ] The endpoint is a Unix domain socket with owner-only permissions by default.
- [ ] A separate CLI tool connects to the endpoint, gets a reply for every command and exits with a meaningful status.
- [ ] `info` shows mode, addresses, uptime, version and totals.
- [ ] Current FEC parameters can be shown at runtime.
- [ ] FEC parameters (`-f`, mode, MTU, queue length, timeout) can be changed at runtime for the whole instance.
- [ ] On the server, FEC parameters can be changed and reset for a single client without affecting others.
- [ ] Changing FEC parameters does not drop existing sessions.
- [ ] Invalid parameter values are rejected with a clear error, using the same rules as the command-line options.
- [ ] Clients can be listed and shown with address, activity times, session count and statistics.
- [ ] A client can be disconnected, releasing all of its resources immediately.
- [ ] Sessions can be listed for the instance or for one client.
- [ ] A session can be closed, releasing its server-side socket.
- [ ] Statistics can be shown on demand and reset.
- [ ] All read commands support JSON output.
- [ ] Management commands do not block or noticeably delay packet forwarding.
- [ ] Malformed or oversized requests do not crash or stall the instance.
- [ ] State-changing commands are logged; packet contents and keys are never logged.
- [ ] `--fifo` and all existing command-line options keep working unchanged.
- [ ] The CLI tool is built by the project makefile.
- [ ] Usage documentation and examples are provided.
