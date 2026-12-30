# User Story: speederctl Support for Sessions, Port Hopping and Multiple Connections

Status: draft for review. Extends `client-management-cli.md` and `server-status-query.md` for the features of `client-session.md`, `port-hopping-phase2-client-hop.md` and `multi-connection.md`. Each part is delivered together with the feature it shows.

## 1. User Story

As an administrator running UDPspeeder2 with port hopping and several connections,

I want `speederctl` to show and manage clients by session and connection,

So that I can see whether hopping works, how traffic is spread and which ports are blocked, without reading logs or capturing packets.

## 2. Background

`speederctl` identifies a client by its address and shows one address per client. With the new features the address changes at every hop, and a client has up to 16 addresses at once. On a client-mode instance only `ping` works, so the side that decides about hops cannot be queried at all.

## 3. Server Commands

| Command | Change |
|---|---|
| `client list` | Same rows, one per client. New columns `ID` and `CONNS` (connections in use / known). `ADDRESS` and `LISTEN` are those of the most recent valid data or keepalive packet |
| `client show <id\|ip:port>` | Accepts the session ID or any current address of the client. Adds the session ID, the number of address changes, and one row per connection |
| `client kill <id\|ip:port>` | Accepts the same. Removes the whole client with all its connections; the client comes back with its next data packet, as today |
| `status` | New drop reason `drop.replay`, included in `DROP`. Shows the wire format. Traffic is counted on the listen address each packet really uses |

- The ID is written as 16 hex digits. With `--wire-format legacy`, `ID` and `CONNS` show `-`, and all commands work by address as today.
- `CLIENTS` in `status` counts each client once, on its most recent listen address, so that the total stays the number of clients.
- The existing column `SESSIONS` keeps its meaning (convs) and is not the session ID.

Example of the connection rows in `client show` (illustrative):

```text
CONN  ADDRESS              LISTEN             STATE   LAST RECV  RX FEC PKT  RX FEC BYTES  TX FEC PKT  TX FEC BYTES
0     203.0.113.7:41822    198.51.100.5:5012  in use  0.1s       30211       37.1M         29874       36.8M
1     203.0.113.7:53907    198.51.100.5:5077  in use  0.1s       30198       37.0M         29880       36.8M
2     203.0.113.7:60114    198.51.100.5:5003  stale   21s        8120        10.0M         8011        9.9M
```

`stale` means nothing valid was received for 15 seconds, so the server does not send on it while others are in use. Counters belong to the connection index and continue across hops.

## 4. Client Command

`status` on a client-mode instance started with `--mgmt-sock` shows the client's own state, instead of the error it returns today:

```text
version    1a2b3c4d5e
uptime     2h13m
format     session, id 9f3c0a1be27d5846
hopping    both, every 30-60s, 214 hops, 3 because of a dead port
avoided    198.51.100.5:5003 (4m12s left)

CONN  SOURCE PORT  DESTINATION        STATE    LAST HOP  REASON  NEXT HOP  LAST RECV  TX FEC PKT  RX FEC PKT
0     41822        198.51.100.5:5012  working  12s       timer   31s       0.1s       30240       29860
1     53907        198.51.100.5:5077  working  40s       dead    8s        0.1s       30221       29871
2     60114        198.51.100.5:5021  testing  3s        dead    -         -          0           0
```

- States: `working`, `testing` (a new flow is being probed and the connection has no working one) and `failed` (being replaced).
- `REASON` is why the last hop happened: `timer`, or `dead` when the port stopped working.
- The client is where hops are decided, so only it knows the reason, the next hop time and the avoided destinations.
- With `legacy`, it shows one connection without the hopping lines.
- `client` commands stay server-only.

## 5. General Rules

- Text output may gain columns. JSON output only gains fields; existing names and meanings do not change. JSON contains the drop reasons, connections and avoided destinations in full.
- Commands stay read-only except `client kill`, are handled in the libev loop, and must not delay forwarding.
- The key is never shown. The session ID is shown, because the socket is only accessible to its owner (mode 0600).
- `speederctl` itself mostly passes text through. Its `-h` and argument checks have to accept the new forms, and it reads the mode of the instance from the reply, not from an option.
- An old `speederctl` with a new server, and the reverse, keep working for the commands both know.

## 6. Relation to Other User Stories

- Replaces two decisions for the new format only: clients identified only by IP:port (`client-management-cli.md`), and `status` being server-only (`server-status-query.md`).

## 7. Decisions

- `status` also works on a client-mode instance and shows its connections and hops (decided on 2026-12-31).

## 8. Open Questions

- Whether a command to hop immediately is useful, for example `speederctl hop [<conn>]`. Proposed: not in the first version.

## 9. Acceptance Criteria

- [ ] `client show` and `client kill` find a client by session ID and by each of its current addresses, also right after a hop.
- [ ] `client list` shows one row per client with any number of connections, and its ID does not change across hops.
- [ ] `client show` lists every connection with address, listen address, state and counters; the counters add up to the client's FEC totals.
- [ ] Blocking one connection turns its row to `stale` on the server, and back to `in use` after it is replaced.
- [ ] Repeated and too old packets appear as `drop.replay` in `status` and its JSON.
- [ ] An unknown ID or address fails with a clear error and a non-zero exit status.
- [ ] With `legacy`, all existing commands give the same information as before, and existing JSON fields are unchanged.
- [ ] `status` on a client shows each connection's ports, state, last hop with its reason, next hop, and avoided destinations, matching the log and captured packets.
- [ ] `speederctl -h`, `README.md` and `doc/README.zh-cn.md` describe the new forms and output.
