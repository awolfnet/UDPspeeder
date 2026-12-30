# User Story: speederctl Support for Sessions and the Connection Pool

Status: implemented, see `implementation-plan/client-connection-pool.md` for what was tested. Extends `client-management-cli.md` and `server-status-query.md` for the features of `client-session.md` and `connection-pool.md`. Each part is delivered together with the feature it shows.

## 1. User Story

As an administrator running UDPspeeder2 with a pool of connections,

I want `speederctl` to show and manage clients by session and connection,

So that I can see whether connections are replaced as planned, how traffic is spread and which ports are blocked, without reading logs or capturing packets.

## 2. Background

`speederctl` identifies a client by its address and shows one address per client. With the new features the address changes whenever a connection is replaced, and a client has up to 16 addresses at once. On a client-mode instance only `ping` works, so the side that manages the connections cannot be queried at all.

## 3. Server Commands

| Command | Change |
|---|---|
| `client list` | Same rows, one per client. New columns `ID` and `CONNS` (slots in use / known). `ADDRESS` and `LISTEN` are those of the most recent valid data or keepalive packet |
| `client show <id\|ip:port>` | Accepts the session ID or any current address of the client. Adds the session ID, the number of address changes, and one row per slot |
| `client kill <id\|ip:port>` | Accepts the same. Removes the whole client with all its connections; the client comes back with its next data packet, as today |
| `status` | New drop reasons `drop.replay` and `drop.unknown_session`, included in `DROP`. Traffic is counted on the listen address each packet really uses |

- The ID is written as 16 hex digits.
- `CLIENTS` in `status` counts each client once, on its most recent listen address, so that the total stays the number of clients.
- The existing column `SESSIONS` keeps its meaning (convs) and is not the session ID.

Example of the slot rows in `client show` (illustrative):

```text
SLOT  ADDRESS              LISTEN             STATE   AGE  LAST RECV  RX FEC PKT  RX FEC BYTES  TX FEC PKT  TX FEC BYTES
0     203.0.113.7:41822    198.51.100.5:5012  in use  12s  0.1s       30211       37.1M         29874       36.8M
1     203.0.113.7:53907    198.51.100.5:5077  in use  40s  0.1s       30198       37.0M         29880       36.8M
2     203.0.113.7:60114    198.51.100.5:5003  stale   55s  21s        8120        10.0M         8011        9.9M
```

`stale` means nothing valid was received for 15 seconds, so the server does not send on it while others are in use. `AGE` is the time since the slot got its current address (`age_ms` in JSON). It starts again when the client replaces the connection, and also when a NAT changes the address. The server does not know the planned lifetime: the client alone decides about it, and sending it would only cost space in the packets. Use `status` on the client to see it. The counters belong to the slot and continue when a connection is replaced.

## 4. Client Command

`status` on a client-mode instance started with `--mgmt-sock` shows the client's own pool, instead of the error it returns today:

```text
version   1a2b3c4d5e
started   2026-12-31 09:14:02 +0800
uptime    2h13m
id        9f3c0a1be27d5846
pool      3 connections, lifetime 30-60s
replaced  214 (time 211, failed 3)
avoided   198.51.100.5:5003 (4m12s left)

SLOT  STATE     SOURCE PORT  DESTINATION        AGE  LIFETIME  LEFT  REPLACED  LAST RECV  TX FEC PKT  TX FEC BYTES  RX FEC PKT  RX FEC BYTES
0     in use    41822        198.51.100.5:5012  12s  43s       31s   time      0.1s       3024        3.7M          2986        3.7M
1     in use    53907        198.51.100.5:5077  40s  48s       8s    failed    0.1s       10071       12.4M         9957        12.3M
2     in use    60114        198.51.100.5:5021  4s   53s       49s   time      0.1s       1002        1.2M          991         1.2M
2     draining  38250        198.51.100.5:5064  51s  47s       -     time      3.8s       12820       15.8M         12702       15.6M
```

- One row per connection, so a slot can appear twice while its connection is being replaced. States are those of `connection-pool.md`: `testing`, `in use`, `draining`, plus `failed` for a connection that stopped working and has no successor yet.
- `AGE` is the time since the connection was opened, `LIFETIME` the random lifetime it was given within `--conn-lifetime`, and `LEFT` the time until it is due for replacement. Without a limit, `LIFETIME` and `LEFT` show `-`. A connection that is due but still waits for its successor shows `LEFT` as `0s`; `AGE` can exceed `LIFETIME`. `REPLACED` is why its predecessor ended: `time` or `failed`, and `-` for the first connection of a slot. More reasons may be added later.
- JSON gives `age_ms`, `lifetime_ms` and `left_ms` per connection; `lifetime_ms` and `left_ms` are `null` where the text shows `-`. `"mode": "client"` tells the reply apart from that of a server.
- Only the client knows lifetimes, reasons and avoided destinations, because it decides about them.
- `client` commands stay server-only.

## 5. General Rules

- Text output may gain columns. JSON output only gains fields; existing names and meanings do not change. JSON contains the drop reasons, connections and avoided destinations in full.
- Commands stay read-only except `client kill`, are handled in the libev loop, and must not delay forwarding.
- The key is never shown. The session ID is shown, because the socket is only accessible to its owner (mode 0600).
- `speederctl` itself mostly passes text through. Its `-h` and argument checks have to accept the new forms, and it reads the mode of the instance from the reply, not from an option.
- An old `speederctl` with a new server, and the reverse, keep working for the commands both know.

## 6. Relation to Other User Stories

- Replaces two decisions: clients identified only by IP:port (`client-management-cli.md`), and `status` being server-only (`server-status-query.md`).

## 7. Decisions

- `status` also works on a client-mode instance and shows its connection pool (decided on 2026-12-31).

## 8. Open Questions

- Whether a command to replace a connection at once is useful, for example `speederctl renew [<slot>]`. Proposed: not in the first version.

## 9. Acceptance Criteria

- [x] `client show` and `client kill` find a client by session ID and by each of its current addresses, also right after a connection was replaced.
- [x] `client list` shows one row per client with any number of connections, and its ID does not change when connections are replaced.
- [x] `client show` lists every slot with address, listen address, state and counters; the counters add up to the client's FEC totals.
- [x] Blocking one connection turns its row to `stale` on the server, and back to `in use` after it is replaced.
- [x] Repeated and too old packets appear as `drop.replay` in `status` and its JSON.
- [x] On the client, `AGE` and `LEFT` match the replacements in the log. On the server, `AGE` starts again when a connection is replaced.
- [x] An unknown ID or address fails with a clear error and a non-zero exit status.
- [x] All information the existing commands give today is still there, and existing JSON fields are unchanged.
- [x] `status` on a client shows each connection's ports, state, age, lifetime, time left and reason, and the avoided destinations, matching the log and captured packets.
- [x] `speederctl -h`, `README.md` and `doc/README.zh-cn.md` describe the new forms and output.
