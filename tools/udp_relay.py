#!/usr/bin/env python3
"""UDP relay for tunnel tests: sits between a speederv2 client and server and impairs traffic.

    client --> relay (--listen) --> server (--target, one or more)
    client <-- relay            <-- server

Only the client -> server direction is impaired. The relay talks to the server from one socket,
so the server always sees the same source address, even when the relay switches the server port
(--switch-every), which looks like client-side port hopping to the server.

Standard library only. Stop with Ctrl-C or SIGTERM; a summary is printed on exit.

Examples:
    # 30% loss towards the server
    python3 tools/udp_relay.py -l 13400 -t 127.0.0.1:15000 --loss 30
    # duplicate every packet, and resend each packet again 3000 packets later
    python3 tools/udp_relay.py -l 13400 -t 127.0.0.1:15000 --dup 100 --replay-after 3000
    # switch between two server ports every 500 packets
    python3 tools/udp_relay.py -l 13400 -t 127.0.0.1:15000 -t 127.0.0.1:15001 --switch-every 500
"""

import argparse
import collections
import random
import selectors
import signal
import socket
import sys


def parse_addr(s):
    if s.startswith("["):
        host, _, port = s[1:].rpartition("]:")
    else:
        host, _, port = s.rpartition(":")
    if not host or not port.isdigit():
        raise argparse.ArgumentTypeError("expected HOST:PORT or [IPv6]:PORT, got %r" % s)
    return host, int(port)


def family_of(host):
    return socket.AF_INET6 if ":" in host else socket.AF_INET


def main():
    ap = argparse.ArgumentParser(description="UDP relay that impairs client -> server traffic")
    ap.add_argument("-l", "--listen", type=int, required=True, help="local port the client sends to")
    ap.add_argument("--bind", default="127.0.0.1", help="local address for --listen (default 127.0.0.1)")
    ap.add_argument("-t", "--target", type=parse_addr, action="append", required=True,
                    help="server address; give several with --switch-every")
    ap.add_argument("--switch-every", type=int, default=0, metavar="N",
                    help="move to the next --target after every N client packets (default 0: never)")
    ap.add_argument("--loss", type=float, default=0.0, metavar="PCT", help="drop PCT%% of client packets")
    ap.add_argument("--dup", type=float, default=0.0, metavar="PCT",
                    help="send PCT%% of client packets twice in a row")
    ap.add_argument("--replay-after", type=int, default=0, metavar="N",
                    help="send every client packet again after N more client packets (default 0: off)")
    ap.add_argument("--seed", type=int, default=1, help="random seed (default 1)")
    args = ap.parse_args()

    targets = args.target
    fams = {family_of(h) for h, _ in targets}
    if len(fams) != 1:
        ap.error("all --target addresses must be of the same family")
    rnd = random.Random(args.seed)

    down = socket.socket(family_of(args.bind), socket.SOCK_DGRAM)
    down.bind((args.bind, args.listen))
    up = socket.socket(fams.pop(), socket.SOCK_DGRAM)
    up.bind(("::" if up.family == socket.AF_INET6 else "0.0.0.0", 0))

    sel = selectors.DefaultSelector()
    sel.register(down, selectors.EVENT_READ)
    sel.register(up, selectors.EVENT_READ)

    stat = collections.Counter()
    history = collections.deque()  # packets waiting for --replay-after
    client = None
    target_idx = 0
    n_from_client = 0

    def summary(*_):
        print("relay: from client %d, to server %d (lost %d, duplicated %d, replayed %d, switches %d); "
              "from server %d, to client %d"
              % (stat["c_in"], stat["s_out"], stat["lost"], stat["dup"], stat["replay"], stat["switch"],
                 stat["s_in"], stat["c_out"]), file=sys.stderr, flush=True)
        sys.exit(0)

    signal.signal(signal.SIGINT, summary)
    signal.signal(signal.SIGTERM, summary)
    print("relay: listening on %s:%d -> %s" % (args.bind, args.listen,
          ", ".join("%s:%d" % t for t in targets)), file=sys.stderr, flush=True)

    while True:
        for key, _ in sel.select():
            sock = key.fileobj
            data, addr = sock.recvfrom(65535)
            if sock is down:
                client = addr
                stat["c_in"] += 1
                n_from_client += 1
                if args.switch_every and n_from_client % args.switch_every == 0 and len(targets) > 1:
                    target_idx = (target_idx + 1) % len(targets)
                    stat["switch"] += 1
                dst = targets[target_idx]
                if args.replay_after:
                    history.append(data)
                    if len(history) > args.replay_after:
                        up.sendto(history.popleft(), dst)
                        stat["replay"] += 1
                if rnd.random() * 100 < args.loss:
                    stat["lost"] += 1
                    continue
                up.sendto(data, dst)
                stat["s_out"] += 1
                if rnd.random() * 100 < args.dup:
                    up.sendto(data, dst)
                    stat["dup"] += 1
            else:
                stat["s_in"] += 1
                if client is not None:
                    down.sendto(data, client)
                    stat["c_out"] += 1


if __name__ == "__main__":
    main()
