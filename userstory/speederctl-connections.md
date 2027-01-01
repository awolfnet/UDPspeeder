# User Story: speederctl Support for Sessions and the Connection Pool

Status: implemented, see `implementation-plan/client-connection-pool.md` for what was tested. Extends `client-management-cli.md` and `server-status-query.md` for the features of `client-session.md` and `connection-pool.md`. Each part is delivered together with the feature it shows. Section 5 was added for `key-rotation.md`, see also `implementation-plan/key-rotation.md`.

## 1. User Story

As an administrator running UDPspeeder2 with a pool of connections,

I want `speederctl` to show and manage clients by session and connection,

So that I can see whether connections are replaced as planned, how traffic is spread and which ports are blocked, without reading logs or capturing packets.

## 2. Background

`speederctl` identifies a client by its address and shows one address per client. With the new features the address changes whenever a connection is replaced, and a client has up to 16 addresses at once. On a client-mode instance only `ping` works, so the side that manages the connections cannot be queried at all.

## 3. Server Commands

| Command | Change |
|---|---|
| `client list` | Same rows, one per client. New columns `ID`, which comes first because several clients behind one NAT have the same address, and `CONNS` (slots in use / known). `ADDRESS` is the IP address of the most recent valid data or keepalive packet without the source port, because a client uses several ports at once. If its connections in use come from other IP addresses too, their number follows, for example `203.0.113.7 (+1)`. The column `LISTEN` is gone for the same reason. JSON still gives `addr` with port and `listen`; `client show` lists them for every connection |
| `client show <id\|ip:port>` | Accepts the session ID or any current address of the client. Adds the session ID, the number of address changes, and one row per slot. The `address` line at the top of the text is as in `client list`, without a port, and there is no `listen` line; the rows show both for each connection. JSON keeps `addr` and `listen` |
| `client kill <id\|ip:port>` | Accepts the same. Removes the whole client with all its connections; the client comes back with its next data packet, as today. The text reply names the session ID: `killed 9f3c0a1be27d5846` |
| `status` | New drop reasons `drop.replay` and `drop.unknown_session`, included in `DROP`. Traffic is counted on the listen address each packet really uses. The text has no column `CLIENTS` per listen address any more, because a client uses several of them; the line `clients` shows how many there are |

- The ID is written as 16 hex digits.
- In the JSON of `status`, `clients` of a listen address still counts each client once, on its most recent listen address, so that the total stays the number of clients.
- The existing column `SESSIONS` keeps its meaning (convs) and is not the session ID.

Example of `client list` (illustrative):

```text
ID                ADDRESS      CONNS  FIRST SEEN  LAST RECV  SESSIONS  RX PKT   RX BYTES  TX PKT   TX BYTES
9f3c0a1be27d5846  203.0.113.7  4/4    2h13m       0.2s       1         1203345  1.1G      1180022  980M
51d2e07c3b98a6f4  192.0.2.44   0/1    1d03h       37m12s     1         3402117  2.9G      3519004  3.4G
2 clients (max 200)
```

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

## 5. Keys and Probing

Added on 2026-12-31 for `key-rotation.md`. New columns and lines:

| Command | Text | JSON | Meaning |
|---|---|---|---|
| `status` on a client | line `probing` | `probing`: `wait_min_ms`, `wait_max_ms`, `interval_ms`, `count` | The probing values in effect |
| | `KEY` | `key_number` | Key number of the connection. A new connection has a new one |
| | `CONFIRMED` | `confirmed_ms` | Time since the connection was last known to work in both directions, `-` or `null` if never |
| | `PROBE` | `probes_sent` | Probes without an answer in the running check or test, for example `2/5`; `-` or 0 if none is running |
| `status` on a server | line `confirm window` | `confirm_window_ms` | The value of `--confirm-window` |
| `client show` | `KEY` | `key_number` | Key number the slot uses now |
| | `REPORTS` | `reports` | What the server's data on this slot tells the client: `ok` (type `0x81`, received something within the confirm window) or `no recv` (`0x82`) |

Example with 4 connections, where the way to the server has just been blocked for slot 2 (illustrative, traffic columns left out):

```text
probing   wait 3-7s, interval 500ms, count 5

SLOT  KEY  STATE   SOURCE PORT  DESTINATION        AGE  LIFETIME  LEFT  REPLACED  LAST RECV  CONFIRMED  PROBE
0     217  in use  41822        198.51.100.5:5012  12s  43s       31s   time      0.1s       0.1s       -
1     214  in use  53907        198.51.100.5:5077  40s  48s       8s    time      0.1s       0.1s       -
2     215  in use  60114        198.51.100.5:5021  35s  53s       18s   time      0.1s       8.2s       2/5
3     216  in use  38250        198.51.100.5:5064  21s  47s       26s   time      0.1s       0.1s       -
```

```text
SLOT  KEY  ADDRESS            LISTEN             STATE   AGE  LAST RECV  REPORTS
2     215  203.0.113.7:60114  198.51.100.5:5021  in use  35s  11s        no recv
```

The same key number in the same slot on both ends means that both show the same connection. In an idle tunnel, `CONFIRMED` grows and `REPORTS` shows `no recv` without anything being wrong: nothing is probed there.

Only the number is shown, never a key.

## 6. Single Connections on the Server

Added on 2027-01-01.

| Command | Meaning |
|---|---|
| `conns list` | All connections of all clients, one row each, in use or stale |
| `conns kill <client id>:<slot>` | Ends the connection that is in this slot now. The client replaces it |

Example (illustrative):

```text
$ speederctl -S /run/server.sock conns list
ID:SLOT             CLIENT             SERVER             KEY  STATE   AGE  LAST RECV
9f3c0a1be27d5846:0  203.0.113.7:41822  198.51.100.5:5012  217  in use  12s  0.1s
9f3c0a1be27d5846:1  203.0.113.7:53907  198.51.100.5:5077  214  in use  40s  0.1s
2 connections, 1 client

$ speederctl -S /run/server.sock conns kill 9f3c0a1be27d5846:1
killed 9f3c0a1be27d5846:1, 203.0.113.7:53907 -> 198.51.100.5:5077, key 214
```

- `ID:SLOT` is the name `conns kill` takes. It is always unique, also behind a NAT, and stays the same when the connection is replaced. The output of `conns kill` therefore names the addresses and the key number of the connection it has ended.
- `CLIENT` is the address the server sees, `SERVER` the listen address as in `status`. JSON gives `connections` with the fields of the connections in `client show` plus the client's `id`, with `id` and `slot` as separate fields, and `count` and `clients`.
- An unknown ID or slot fails with a clear error and exit status 1. `client kill` still removes a whole client.

**What `conns kill` does.** If the server only forgot the connection, the client's next packet would bring it back. So:

1. The server stops sending on the connection and drops everything that arrives on it, including probes, without an answer. These packets are counted as `drop.killed`, included in `DROP`.
2. The client finds that the connection has failed and opens a new one, with other ports and another key number, after at most 9.5 s with the default values (`key-rotation.md`, section 2.5: maximum probe wait plus test time).
3. Until then, the client's packets on it are lost: a quarter of them with 4 connections, which FEC has to repair. A client with a single connection is interrupted for that time.

The server remembers the key number of the killed connection in its slot, so there is at most one per slot and nothing grows. It forgets it when another connection takes over the slot, or 60 seconds after the first packet it has dropped. The limit is for clients that cannot replace a connection, because they have a fixed port in `--out-addr`: their connection works again after 60 seconds. It also ends the kill early if a client is set to need more than 60 seconds to notice. A client that sends nothing keeps the connection until it sends again.

## 7. General Rules

- Text output may gain columns. JSON output only gains fields; existing names and meanings do not change. JSON contains the drop reasons, connections and avoided destinations in full.
- Commands stay read-only except `client kill` and `conns kill`, are handled in the libev loop, and must not delay forwarding.
- Keys are never shown. The session ID is shown, because the socket is only accessible to its owner (mode 0600).
- `speederctl` itself mostly passes text through. Its `-h` and argument checks have to accept the new forms, and it reads the mode of the instance from the reply, not from an option.
- An old `speederctl` with a new server, and the reverse, keep working for the commands both know.

## 8. Relation to Other User Stories

- Replaces two decisions: clients identified only by IP:port (`client-management-cli.md`), and `status` being server-only (`server-status-query.md`).

## 9. Decisions

- `status` also works on a client-mode instance and shows its connection pool (decided on 2026-12-31).
- The text of `client list` shows no source port and no listen address, because one of several would be misleading, and starts with the ID (decided on 2027-01-01).
- The text of `client show` has only the IP address at the top, and `client kill` replies with the ID, for the same reason (decided on 2027-01-01).
- The text of `status` on a server shows no number of clients per listen address, for the same reason (decided on 2027-01-01).
- `conns list` and `conns kill`, including how a kill works (section 6, decided on 2027-01-01). `conns kill` takes `<client id>:<slot>`, not addresses. With `conns list`, `status` needs no column with the number of connections.

## 10. Open Questions

- Whether a command to replace a connection at once is useful, for example `speederctl renew [<slot>]`. Proposed: not in the first version.

## 11. Acceptance Criteria

- [x] `client show` and `client kill` find a client by session ID and by each of its current addresses, also right after a connection was replaced.
- [x] `client list` shows one row per client with any number of connections, and its ID does not change when connections are replaced.
- [x] `client show` lists every slot with address, listen address, state and counters; the counters add up to the client's FEC totals.
- [x] Blocking one connection turns its row to `stale` on the server, and back to `in use` after it is replaced.
- [x] Repeated and too old packets appear as `drop.replay` in `status` and its JSON.
- [x] On the client, `AGE` and `LEFT` match the replacements in the log. On the server, `AGE` starts again when a connection is replaced.
- [x] An unknown ID or address fails with a clear error and a non-zero exit status.
- [x] All information the existing commands give today is still there (since 2027-01-01, ports and listen addresses only in `client show` and JSON), and existing JSON fields are unchanged.
- [x] `status` on a client shows each connection's ports, state, age, lifetime, time left and reason, and the avoided destinations, matching the log and captured packets.
- [x] `speederctl -h`, `README.md` and `doc/README.zh-cn.md` describe the new forms and output.
- [x] Both ends show the same key number for a slot, and it changes when the connection is replaced.
- [x] While the way to the server is blocked, `CONFIRMED` grows and `PROBE` counts on the client, and `REPORTS` changes to `no recv` on the server.
- [x] `status` shows the probing values and the confirm window given with options.
- [x] The text of `client list` starts with the ID and shows the IP address without a port and the number of further addresses if there are any. Its JSON is unchanged.
- [x] The top of the text of `client show` has no port and no listen address, its rows have both, and `client kill` replies with the ID. Their JSON is unchanged.
- [x] The text of `status` on a server has no column `CLIENTS`. Its JSON is unchanged.
- [x] `conns list` shows every connection of every client with both addresses, matching captured packets.
- [x] After `conns kill`, the server sends nothing on that connection, the client replaces it within the calculated time, and the other connections go on. With 4 connections and `-f20:10`, no packet is lost.
- [x] `conns kill` ends exactly the connection in the given slot, also if several have the same client address. With an unknown ID or slot it kills nothing and fails with a clear error.
- [x] A killed connection with a fixed source port works again after 60 seconds.
