#!/usr/bin/env python3
"""Tests of the client connection pool, sessions and speederctl, with real speederv2 processes.

Needs Linux, root (network namespaces, iptables) and the binaries built by make. Every test runs in its own
network namespace, so they run in parallel and do not touch the network of the machine.

    python3 tools/pool_test.py              # all tests
    python3 tools/pool_test.py rotate kill  # some tests
    python3 tools/pool_test.py --list
Standard library only.
"""

import argparse
import collections
import fcntl
import json
import os
import random
import re
import resource
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.environ.get("SPEEDER_BIN", os.path.join(ROOT, "speederv2"))
CTL = os.environ.get("SPEEDER_CTL", os.path.join(ROOT, "speederctl"))
KEY = "0123456789abcdef0123456789abcdef"
PORTS = "5000-5099"
TESTS = collections.OrderedDict()


def test(f):
    TESTS[f.__name__] = f
    return f


def check(cond, msg):
    if not cond:
        raise AssertionError(msg)


def lo_up():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    fcntl.ioctl(s, 0x8914, struct.pack("16sH14x", b"lo", 0x1 | 0x40))  # SIOCSIFFLAGS, IFF_UP | IFF_RUNNING
    s.close()


def has_ipv6():
    try:
        s = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
        s.bind(("::1", 0))
        s.close()
        return True
    except OSError:
        return False


def ipt(*args):
    subprocess.run(["iptables", "-w"] + [str(a) for a in args], check=True)


class Tunnel:
    """echo target <- server <- client <- traffic of this script"""

    def __init__(self, client=(), server=(), common=("-f20:10",), listen=PORTS, dest=True, ip="127.0.0.1", key=KEY):
        self.dir = tempfile.mkdtemp(prefix="pooltest")
        self.common = ["-k", key, "--disable-color", "--log-level", "5"] + list(common)
        self.server_args = ["-s", "--listen-address", ip, "--listen-port", listen, "-r", "127.0.0.1:7777"] + list(server)
        dest_args = ["--server-address", ip, "--server-port", listen] if dest is True else list(dest)
        self.client_args = ["-c", "-l", "127.0.0.1:3333"] + dest_args + list(client)
        self.procs = {}
        self.target = Echo.get()
        self.start("server")
        self.start("client")

    def start(self, name, binary=BIN):
        args = self.server_args if name == "server" else self.client_args
        log = open(os.path.join(self.dir, name + ".log"), "ab")
        extra = ["--mgmt-sock", os.path.join(self.dir, name + ".sock")]
        self.procs[name] = subprocess.Popen([binary] + args + self.common + extra, stdout=log, stderr=log)
        time.sleep(0.4)
        check(self.procs[name].poll() is None, name + " did not start: " + self.log(name)[-500:])

    def stop(self, name):
        self.procs[name].terminate()
        self.procs[name].wait()

    def log(self, name):
        return open(os.path.join(self.dir, name + ".log"), errors="replace").read()

    def ctl(self, name, *args, ok=True):
        r = subprocess.run([CTL, "-S", os.path.join(self.dir, name + ".sock")] + list(args), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if ok:
            check(r.returncode == 0, "speederctl %s: %s" % (args, r.stderr.decode()))
        return r

    def js(self, name, *args):
        return json.loads(self.ctl(name, "--json", *args).stdout.decode())

    def pool(self):
        return self.js("client", "status")

    def current(self):
        return [c for c in self.pool()["connections"] if c["state"] in ("in use", "failed")]

    def clients(self):
        return self.js("server", "client", "list")["clients"]

    def fds(self, name):
        return len(os.listdir("/proc/%d/fd" % self.procs[name].pid))

    def close(self):
        for name, p in self.procs.items():
            check(p.poll() is None, name + " has crashed: " + self.log(name)[-800:])
            p.terminate()
            p.wait()


class Echo(threading.Thread):
    instance = None

    @classmethod
    def get(cls):
        if cls.instance is None:
            cls.instance = cls()
        cls.instance.peers = []
        return cls.instance

    def __init__(self):
        super().__init__(daemon=True)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
        self.sock.bind(("127.0.0.1", 7777))
        self.peers = []
        self.start()

    def run(self):
        while True:
            data, addr = self.sock.recvfrom(65536)
            if data == b"":
                continue
            if addr not in self.peers:
                self.peers.append(addr)
            self.sock.sendto(data, addr)


class Traffic(threading.Thread):
    """sends numbered packets through the tunnel and collects the echoes"""

    def __init__(self, pps=500, size=1200, start=True):
        super().__init__(daemon=True)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
        self.sock.connect(("127.0.0.1", 3333))
        self.pps, self.size = pps, size
        self.sent, self.got, self.bad = {}, {}, 0
        self.stop_flag = False
        if start:
            self.start()

    def payload(self, n):
        return struct.pack(">I", n) + random.Random(n).getrandbits(8 * (self.size - 4)).to_bytes(self.size - 4, "big")

    def receive(self, timeout):
        while select.select([self.sock], [], [], timeout)[0]:
            timeout = 0
            data = self.sock.recv(65536)
            n = struct.unpack(">I", data[:4])[0]
            if data != self.payload(n):
                self.bad += 1
            self.got.setdefault(n, time.time())

    def run(self):
        begin = time.time()
        n = 0
        while not self.stop_flag:
            while n < (time.time() - begin) * self.pps:
                self.sent[n] = time.time()
                self.sock.send(self.payload(n))
                n += 1
            self.receive(0.002)
        end = time.time() + 1.5
        while time.time() < end:
            self.receive(0.1)

    def finish(self):
        self.stop_flag = True
        self.join()
        check(self.bad == 0, "%d packets with wrong content" % self.bad)
        return self.lost()

    def lost(self, begin=0, end=1e18):
        return [n for n, t in list(self.sent.items()) if n not in self.got and begin <= t < end]


# the packet format, to craft packets
def xor(data, key):
    return bytes(b ^ key[i % len(key)] for i, b in enumerate(data))


def cook(data, key=KEY):
    data += struct.pack(">I", zlib.crc32(data) & 0xffffffff)
    iv = os.urandom(random.randint(4, 32))
    return xor(xor(data, iv) + iv + bytes([len(iv)]), key.encode())


def decook(data, key=KEY):
    data = xor(data, key.encode())
    n = data[-1]
    iv, body = data[-1 - n:-1], data[:-1 - n]
    return xor(body, iv)[:-4]


def header(type_, slot, session, number):
    return struct.pack(">BBQQ", type_, slot, session, number)


@test
def rotate():
    """connections are replaced all the time, without loss, in both directions"""
    t = Tunnel(["--connections", "4", "--conn-lifetime", "5-7"])
    traffic = Traffic(pps=800)
    time.sleep(3)
    fds = None
    ports, dests = set(), set()
    for i in range(38):
        for c in t.current():
            ports.add(c["source_port"])
            dests.add(c["destination"])
        if i == 20:
            fds = t.fds("client"), t.fds("server")
        time.sleep(1)
    lost = traffic.finish()
    p = t.pool()
    check(p["replaced"]["time"] >= 20 and p["replaced"]["failed"] == 0, "replaced %s" % p["replaced"])
    check(not lost, "%d of %d lost" % (len(lost), len(traffic.sent)))
    check(len(ports) >= 24 and len(dests) >= 15, "%d source ports, %d destinations" % (len(ports), len(dests)))
    check(len(t.target.peers) == 1, "target saw %s" % t.target.peers)
    cl = t.clients()
    check(len(cl) == 1 and cl[0]["id"] == p["id"], "clients %s" % cl)
    check(cl[0]["addr_changes"] == p["replaced"]["time"], "address changes %d" % cl[0]["addr_changes"])
    for d in ("rx", "tx"):
        share = [c[d]["fec_pkt"] for c in cl[0]["connections"]]
        check(len(share) == 4 and max(share) - min(share) < 0.02 * max(share), "%s shares %s" % (d, share))
        check(sum(share) == cl[0][d]["fec_pkt"], "%s sum %s, total %s" % (d, sum(share), cl[0][d]))
        total = t.js("server", "status")["total"][d]
        check(total["fec_pkt"] == cl[0][d]["fec_pkt"], "listen total %s" % total)
    now = t.fds("client"), t.fds("server")
    check(abs(now[0] - fds[0]) <= 6 and now[1] == fds[1], "sockets %s -> %s" % (fds, now))
    check(sum(j["clients"] for j in t.js("server", "status")["listen"]) == 1, "client count")
    t.close()
    return "%d packets, %d replacements" % (len(traffic.sent), p["replaced"]["time"])


@test
def delayed():
    """the same with packets waiting in the delay queue"""
    t = Tunnel(["--connections", "3", "--conn-lifetime", "5"], common=["-f20:10", "-j", "0:300", "-i", "20"])
    traffic = Traffic(pps=300)
    time.sleep(25)
    lost = traffic.finish()
    check(not lost, "%d lost" % len(lost))
    n = t.pool()["replaced"]["time"]
    check(n >= 10, "%d replacements" % n)
    t.close()
    return "%d replacements" % n


def blocked(direction):
    t = Tunnel([])
    traffic = Traffic()
    time.sleep(3)
    port = t.current()[0]["destination"].split(":")[1]
    begin = time.time()
    ipt("-A", "INPUT", "-p", "udp", "--dport" if direction == "up" else "--sport", port, "-j", "DROP")
    time.sleep(16)
    end = time.time()
    check(not traffic.lost(0, begin - 0.1), "loss before blocking")
    lost = traffic.finish()
    outage = max(traffic.sent[n] for n in lost) - begin
    p = t.pool()
    check(outage < 15, "outage %.1f s" % outage)
    check(p["replaced"]["failed"] == 1 and p["connections"][0]["replaced"] == "failed", "%s" % p)
    check(any(a["addr"].endswith(":" + port) for a in p["avoided"]), "avoided %s" % p["avoided"])
    check(len(t.clients()) == 1 and len(t.target.peers) == 1, "client identity")
    t.close()
    return "outage %.1f s" % outage


@test
def blocked_up():
    """one connection, its port gets blocked towards the server"""
    return blocked("up")


@test
def blocked_down():
    """one connection, its port gets blocked towards the client"""
    return blocked("down")


@test
def one_of_four():
    """blocking one of 4 connections loses nothing with -f20:10, and it is replaced"""
    t = Tunnel(["--connections", "4"])
    traffic = Traffic(pps=2500)  # full groups
    time.sleep(3)
    port = t.current()[2]["destination"].split(":")[1]
    ipt("-A", "INPUT", "-p", "udp", "--dport", port, "-j", "DROP")
    ipt("-A", "INPUT", "-p", "udp", "--sport", port, "-j", "DROP")
    stale = False
    for _ in range(32):
        time.sleep(0.5)
        stale = stale or t.current()[2]["state"] == "failed" or t.pool()["replaced"]["failed"] == 1
    lost = traffic.finish()
    check(not lost, "%d of %d lost" % (len(lost), len(traffic.sent)))
    check(stale and t.pool()["replaced"]["failed"] == 1, "not replaced")
    c = t.clients()[0]["connections"]
    check(all(x["state"] == "in use" for x in c), "%s" % c)
    t.close()
    return "%d packets" % len(traffic.sent)


@test
def blocked_ports():
    """half of the ports are blocked from the start, replacements to them lose nothing"""
    t = Tunnel(["--connections", "1", "--conn-lifetime", "5"], listen="5000-5019")
    ipt("-A", "INPUT", "-p", "udp", "--dport", "5000:5009", "-j", "DROP")
    traffic = Traffic()
    time.sleep(8)  # the first connection is used without a test and may be blocked
    begin = time.time()
    time.sleep(35)
    traffic.finish()
    lost = traffic.lost(begin)
    log = t.log("client")
    failed = len(re.findall("test of port", log))
    p = t.pool()
    check(failed >= 1, "no test failed, nothing was tested")
    check(not lost, "%d lost" % len(lost))
    check(p["replaced"]["time"] >= 3, "%s" % p["replaced"])
    t.close()
    return "%d failed tests, %d replacements" % (failed, p["replaced"]["time"])


@test
def idle():
    """an idle tunnel sends nothing; with -r only, one connection is used"""
    t = Tunnel([], dest=["-r", "127.0.0.1:5000"])
    traffic = Traffic(pps=100)
    time.sleep(2)
    check(not traffic.finish(), "loss")
    time.sleep(11)

    def udp_in():
        rows = [l.split() for l in open("/proc/net/snmp") if l.startswith("Udp:")]
        return int(rows[1][rows[0].index("InDatagrams")])
    a = udp_in()
    time.sleep(12)
    check(udp_in() == a, "%d packets while idle" % (udp_in() - a))
    c = t.pool()
    check(len(c["connections"]) == 1 and c["connections"][0]["lifetime_ms"] is None and c["connections"][0]["left_ms"] is None, "%s" % c)
    traffic = Traffic(pps=100)
    time.sleep(1)
    check(not traffic.finish(), "loss after idle time")
    t.close()


@test
def server_restart():
    """traffic resumes after a restart of the server, and of the client"""
    t = Tunnel(["--connections", "2"])
    traffic = Traffic()
    time.sleep(2)
    t.stop("server")
    time.sleep(6)
    t.start("server")
    begin = time.time()
    time.sleep(12)
    traffic.finish()
    lost = traffic.lost(begin + 8)
    check(not lost, "%d lost" % len(lost))
    old = t.pool()["id"]
    check([c["id"] for c in t.clients()] == [old], "clients %s" % t.clients())
    t.stop("client")
    t.start("client")
    traffic = Traffic()
    time.sleep(2)
    check(not traffic.finish(), "loss after client restart")
    check(len(t.clients()) == 2 and t.pool()["id"] != old, "new id")
    t.close()


@test
def kill():
    """client show and kill by id and address, with packets waiting in the delay queue"""
    t = Tunnel(["--connections", "4"], common=["-f20:10", "-j", "50:200"])
    traffic = Traffic()
    time.sleep(2)
    c = t.clients()[0]
    check(len(c["connections"]) == 4, "%s" % c)
    for name in [c["id"]] + [x["addr"] for x in c["connections"]]:
        check(t.js("server", "client", "show", name)["id"] == c["id"], "show " + name)
    for name in ("0" * 16, "127.0.0.1:1", "x"):
        r = t.ctl("server", "client", "show", name, ok=False)
        check(r.returncode == 1 and b"no such client" in r.stderr, "%s" % r)
    for i in range(10):
        c = t.clients()[0]
        t.ctl("server", "client", "kill", c["id"] if i % 2 else random.choice(c["connections"])["addr"])
        time.sleep(0.5)
    time.sleep(1)
    begin = time.time()
    time.sleep(2)
    traffic.finish()
    check(not traffic.lost(begin), "loss after kill")
    check(len(t.clients()) == 1, "clients")
    r = t.ctl("client", "client", "list", ok=False)
    check(r.returncode == 1, "client list on a client")
    for name, args in (("client", ["status"]), ("server", ["status"]), ("server", ["client", "list"]), ("server", ["client", "show", c["id"]])):
        out = t.ctl(name, *args).stdout.decode()
        check("SLOT" in out or "ID" in out or "TOTAL" in out, out)
    t.close()


@test
def replay():
    """recorded packets sent again from another address are dropped and do not move the client"""
    t = Tunnel([], dest=["-r", "127.0.0.1:4000"])
    relay = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    relay.bind(("127.0.0.1", 4000))
    out = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(3)]
    for s in out:
        s.bind(("127.0.0.1", 0))
    recorded, state = [], {"client": None, "out": 0, "stolen": 0}

    def run():
        while True:
            for s in select.select([relay] + out, [], [])[0]:
                data, addr = s.recvfrom(65536)
                if s is relay:
                    state["client"] = addr
                    recorded.append(data)
                    out[state["out"]].sendto(data, ("127.0.0.1", 5000))
                elif s is out[2]:
                    state["stolen"] += 1
                else:
                    relay.sendto(data, state["client"])
    threading.Thread(target=run, daemon=True).start()
    traffic = Traffic()
    time.sleep(2)
    n = len(recorded)
    for i, data in enumerate(recorded[:n]):
        out[2].sendto(data, ("127.0.0.1", 5001))
        if i % 100 == 0:
            time.sleep(0.01)  # do not overflow the socket buffer
    time.sleep(0.5)
    st = t.js("server", "status")["total"]["drop"]
    check(st["replay"] == n, "%d sent again, %s" % (n, st))
    check(state["stolen"] == 0, "replies went to the wrong address")
    state["out"] = 1  # like a NAT that changes the source port
    time.sleep(1)
    check(not traffic.finish(), "loss")
    c = t.clients()
    check(len(c) == 1 and c[0]["addr_changes"] == 1 and c[0]["connections"][0]["addr"] == "127.0.0.1:%d" % out[1].getsockname()[1], "%s" % c)
    check(len(t.target.peers) == 1, "target saw a new port")
    # a late packet from the old address: a new number, but lower than the highest
    session = int(c[0]["id"], 16)
    top = max(struct.unpack(">BBQQ", decook(d)[:18])[3] for d in recorded)
    out[2].sendto(cook(header(2, 0, session, top + 10)), ("127.0.0.1", 5000))
    out[1].sendto(cook(header(2, 0, session, top + 5)), ("127.0.0.1", 5000))
    time.sleep(0.2)
    c = t.clients()[0]
    check(c["connections"][0]["addr"] == "127.0.0.1:%d" % out[2].getsockname()[1], "a late packet moved the client")
    # the header must not show up as constant bytes
    for i in range(18):
        check(len(set(d[i] for d in recorded)) > 100, "byte %d is nearly constant" % i)
    t.close()
    return "%d packets sent again" % n


@test
def malformed():
    """random, damaged and forged packets, also of an old version, do not crash the server or create clients"""
    t = Tunnel([])
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    rnd = random.Random(1)
    for i in range(6000):
        kind = i % 6
        if kind == 0:
            data = os.urandom(rnd.randint(0, 200))
        elif kind == 1:  # old version: the FEC header comes first
            data = cook(struct.pack(">IBBBB", rnd.getrandbits(32), i % 2, 20, 10, i % 30) + os.urandom(50))
        elif kind == 2:  # too short, or a bad slot, type or number
            data = cook(os.urandom(rnd.randint(0, 17)))
        elif kind == 3:
            data = cook(header(1, rnd.randint(16, 255), 7, i) + os.urandom(30))
        elif kind == 4:
            data = cook(header(rnd.choice([0, 4, 0x81, 0x83, 255]), 0, 7, i) + os.urandom(30))
        else:
            data = cook(header(rnd.choice([2, 3]), 0, 7, i) + os.urandom(rnd.randint(0, 20)))
        s.sendto(data, ("127.0.0.1", 5000))
        if i % 200 == 0:
            time.sleep(0.01)
    time.sleep(0.3)
    d = t.js("server", "status")["total"]["drop"]
    check(not t.clients(), "clients %s" % t.clients())
    check(d["invalid"] == 5000 and d["unknown_session"] == 1000, "%s" % d)
    # a valid header with random FEC data, all slots
    for i in range(12000):
        fec = struct.pack(">IBBBB", rnd.randint(0, 50), rnd.randint(0, 2), rnd.randint(0, 6), rnd.randint(0, 4), rnd.randint(0, 12))
        s.sendto(cook(header(rnd.choice([1, 1, 1, 2, 3]), i % 16, 7, i) + fec + os.urandom(rnd.choice([0, 1, 10, 10, 10, 200]))), ("127.0.0.1", 5000 + i % 3))
        if i % 200 == 0:
            time.sleep(0.01)
    time.sleep(0.3)
    check(len(t.clients()) == 1 and len(t.clients()[0]["connections"]) == 16, "%s" % t.clients())
    traffic = Traffic()
    time.sleep(1)
    # and towards the client
    cl, session = t.current()[0], int(t.pool()["id"], 16)
    s2 = socket.socket(socket.AF_INET, socket.SOCK_RAW, socket.IPPROTO_UDP)
    for i in range(6000):
        data = cook(header(rnd.choice([0x81, 0x81, 0x83, 1, 9]), i % 20, session if i % 3 else 5, i) + os.urandom(rnd.choice([0, 8, 30])))
        s2.sendto(struct.pack(">HHHH", int(cl["destination"].split(":")[1]), cl["source_port"], 8 + len(data), 0) + data, ("127.0.0.1", 0))
    time.sleep(0.5)
    lost = traffic.finish()
    check(len(lost) < 20, "%d lost" % len(lost))
    t.close()


def burst(n):
    t = Tunnel(["--connections", str(n)], common=["-f20:10", "--mtu", "1250", "--timeout", "50"])
    traffic = Traffic(pps=2500)
    time.sleep(2)
    port = t.current()[0]["destination"].split(":")[1]
    for i in range(10):
        # every rule drops the next 20 full packets of one connection
        ipt("-I", "INPUT", "-p", "udp", "--dport", port, "-m", "length", "--length", "1000:1500", "-m", "quota", "--quota", str(20 * 1300), "-j", "DROP")
        time.sleep(0.5)
    dropped = sum(int(l.split()[0]) for l in subprocess.check_output(["iptables", "-w", "-nvxL", "INPUT"]).decode().splitlines() if "quota" in l)
    lost = traffic.finish()
    t.close()
    return dropped, len(lost), len(traffic.sent)


@test
def burst_4():
    """20 packets in a row lost on one of 4 connections can be repaired"""
    dropped, lost, sent = burst(4)
    check(dropped >= 190, "dropped %d" % dropped)
    check(lost == 0, "%d lost" % lost)
    return "%d dropped, %d of %d lost" % (dropped, lost, sent)


@test
def burst_1():
    """the same with one connection, for comparison"""
    dropped, lost, sent = burst(1)
    check(dropped >= 190 and lost > 0, "dropped %d, lost %d" % (dropped, lost))
    return "%d dropped, %d of %d lost" % (dropped, lost, sent)


@test
def variants():
    """FEC mode 1, no FEC, IPv6, no key, 16 connections"""
    skipped = ""
    for kw in (dict(common=["-f20:10", "--mode", "1"]), dict(common=["--disable-fec"]), dict(ip="::1"), dict(common=["-f2:4", "--disable-xor"]),
               dict(client=["--connections", "16", "--conn-lifetime", "5-6"], common=["-f20:10", "--mode", "1"])):
        if kw.get("ip") == "::1" and not has_ipv6():
            skipped = "IPv6 not tested, this kernel does not have it"
            continue
        t = Tunnel(**dict(dict(client=["--connections", "3", "--conn-lifetime", "5"]), **kw))
        traffic = Traffic()
        time.sleep(7)
        lost = traffic.finish()
        check(not lost, "%s: %d lost" % (kw, len(lost)))
        check(t.pool()["replaced"]["time"] >= 3, "%s: %s" % (kw, t.pool()))
        t.close()
    return skipped


@test
def lossy():
    """20% random loss: connections may be replaced early, FEC still repairs everything"""
    t = Tunnel(["--connections", "4", "--conn-lifetime", "5-8"], common=["-f20:20"])
    ipt("-A", "INPUT", "-p", "udp", "-m", "multiport", "--ports", "5000:5099", "-m", "statistic", "--mode", "random", "--probability", "0.2", "-j", "DROP")
    traffic = Traffic(pps=500)
    time.sleep(30)
    lost = traffic.finish()
    p = t.pool()["replaced"]
    check(len(lost) < len(traffic.sent) * 0.001, "%d of %d lost" % (len(lost), len(traffic.sent)))
    check(p["time"] >= 10, "%s" % p)
    t.close()
    return "%d of %d lost, replaced %s" % (len(lost), len(traffic.sent), p)


@test
def no_socket():
    """a replacement that cannot open a socket keeps the old connection"""
    t = Tunnel(["--connections", "2", "--conn-lifetime", "5"])
    pid = t.procs["client"].pid
    old = resource.prlimit(pid, resource.RLIMIT_NOFILE)
    resource.prlimit(pid, resource.RLIMIT_NOFILE, (3, old[1]))
    traffic = Traffic()
    time.sleep(12)
    log = t.log("client")
    check("create udp_fd error" in log, "socket() did not fail")
    resource.prlimit(pid, resource.RLIMIT_NOFILE, old)
    check(t.pool()["replaced"]["time"] == 0, "replaced")
    time.sleep(7)
    check(not traffic.finish(), "loss")
    check(t.pool()["replaced"]["time"] >= 2, "not replaced later")
    t.close()


@test
def limited():
    """with a limit per flow, 4 connections carry clearly more than 1"""
    res = []
    for n in (1, 4):
        ipt("-F", "INPUT")
        ipt("-A", "INPUT", "-p", "udp", "--dport", "5000:5099", "-m", "hashlimit", "--hashlimit-name", "f%d" % n, "--hashlimit-mode", "srcport,dstport",
            "--hashlimit-above", "500/sec", "--hashlimit-burst", "50", "-j", "DROP")
        t = Tunnel(["--connections", str(n)], common=["--disable-fec"])
        traffic = Traffic(pps=1500)
        time.sleep(6)
        traffic.finish()
        res.append(len(traffic.got) * traffic.size * 8 / 6e6)
        t.close()
    check(res[1] > 2 * res[0], "%s" % res)
    return "%.1f Mbit/s with 1, %.1f Mbit/s with 4 connections" % tuple(res)


@test
def wrong_key():
    """packets with another key, and damaged ones, are dropped and counted"""
    t = Tunnel([])
    t.client_args += ["--connections", "2"]
    t.stop("client")
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    good = cook(header(1, 0, 7, 0) + struct.pack(">IBBBB", 1, 0, 1, 0, 0) + os.urandom(100))
    for i in range(len(good) - 1):  # without the length of the IV
        s.sendto(good[:i] + bytes([good[i] ^ 0x10]) + good[i + 1:], ("127.0.0.1", 5000))
    time.sleep(0.2)
    d = t.js("server", "status")["total"]["drop"]
    check(d["invalid"] == len(good) - 1 and not t.clients(), "%s" % d)
    t.common[1] = "another key"
    t.start("client")
    traffic = Traffic(pps=100)
    time.sleep(2)
    traffic.finish()
    check(not traffic.got and not t.clients(), "accepted")
    check(t.js("server", "status")["total"]["drop"]["invalid"] > d["invalid"] + 100, "not counted")
    t.close()


@test
def stale():
    """states in speederctl while everything is blocked, and recovery when the block ends"""
    t = Tunnel(["--connections", "2", "--conn-lifetime", "60"], listen="5000-5003")
    traffic = Traffic(pps=100)
    time.sleep(2)
    for c in t.current():
        check(c["age_ms"] + c["left_ms"] == c["lifetime_ms"], "%s" % c)
    ipt("-A", "INPUT", "-p", "udp", "--dport", "5000:5003", "-j", "DROP")
    time.sleep(18)
    c = t.clients()[0]["connections"]
    check(len(c) == 2 and all(x["state"] == "stale" for x in c), "%s" % c)
    check(all(x["state"] == "failed" for x in t.current()), "%s" % t.current())
    check(b"stale" in t.ctl("server", "client", "show", t.pool()["id"]).stdout, "text output")
    ipt("-F", "INPUT")
    begin = time.time()
    time.sleep(12)
    traffic.finish()
    lost = traffic.lost(begin + 1)
    check(not lost, "%d lost after the block" % len(lost))
    check(all(x["state"] == "in use" for x in t.current() + t.clients()[0]["connections"]), "%s" % t.pool())
    t.close()


@test
def many_clients():
    """12 clients at the same time, each with its own identity"""
    t = Tunnel(["--connections", "4", "--conn-lifetime", "5-6"])
    echo = t.target
    procs, socks = [], []
    for i in range(12):
        args = list(t.client_args)
        args[args.index("127.0.0.1:3333")] = "127.0.0.1:%d" % (3400 + i)
        procs.append(subprocess.Popen([BIN] + args + t.common, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("127.0.0.1", 3400 + i))
        socks.append(s)
    time.sleep(0.5)
    want = [set() for _ in socks]
    got = [set() for _ in socks]
    for n in range(1500):
        for i, s in enumerate(socks):
            if n < 1350:
                want[i].add(b"%d %d" % (i, n))
                s.send(b"%d %d" % (i, n))
        for s in select.select(socks, [], [], 0)[0]:
            while select.select([s], [], [], 0)[0]:
                got[socks.index(s)].add(s.recv(2000))
        time.sleep(0.01)
    check(got == want, "lost or mixed up: %s" % [len(w ^ g) for w, g in zip(want, got)])
    c = t.clients()
    check(len(c) == 12 and all(len(x["connections"]) == 4 for x in c) and len(echo.peers) == 12, "%d clients" % len(c))
    for p in procs:
        p.terminate()
    t.close()


@test
def options():
    """invalid options are rejected, in any order"""
    c, s = ["-c", "-l", "127.0.0.1:3333"], ["-s", "-l", "127.0.0.1:5000", "-r", "127.0.0.1:7777"]
    d = ["--server-address", "127.0.0.1", "--server-port", "5000-5009"]
    for args in (c, c + d[:2], c + d[2:], s + ["--connections", "2"], ["--conn-lifetime", "30"] + s, s + d, c + d + ["--connections", "0"],
                 c + d + ["--connections", "17"], c + d + ["--connections", "2x"], c + d + ["--conn-lifetime", "4"], c + d + ["--conn-lifetime", "60-30"],
                 c + d + ["--conn-lifetime", "30-"], c + d + ["--conn-lifetime", "-30"], c + d + d, c + ["--server-address", "0.0.0.0"] + d[2:],
                 ["--connections", "2", "--out-addr", "127.0.0.1:9999"] + c + d, c + d + ["--conn-lifetime", "30", "--out-addr", "127.0.0.1:9999"],
                 c + ["-r", "127.0.0.1:5000", "--out-addr", "[::1]:0"], c + d + ["--disable-obscure"], s + ["--disable-checksum"]):
        try:
            r = subprocess.run([BIN] + args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=1)
        except subprocess.TimeoutExpired:
            raise AssertionError("accepted: %s" % args)
        check(r.returncode not in (0, -signal.SIGABRT, -signal.SIGSEGV), "%s: exit status %d" % (args, r.returncode))
    t = Tunnel(["--out-addr", "127.0.0.1:9999"])  # fixed port: works, never replaced
    traffic = Traffic()
    time.sleep(2)
    check(not traffic.finish() and t.pool()["connections"][0]["source_port"] == 9999, "fixed port")
    check(re.search("cannot repair the loss", t.log("client")) is None, "warning")
    t.close()
    t = Tunnel(["--connections", "2"])
    check(re.search("cannot repair the loss", t.log("client")) is not None, "no warning")
    t.close()


def run_one(name):
    lo_up()
    try:
        r = TESTS[name]()
        print("PASS %-15s %s" % (name, r or ""))
        return 0
    except BaseException as e:
        print("FAIL %-15s %s: %s" % (name, type(e).__name__, e))
        return 1
    finally:
        sys.stdout.flush()


def main():
    ap = argparse.ArgumentParser(description="tests of the connection pool, needs root")
    ap.add_argument("tests", nargs="*", help="tests to run, default all")
    ap.add_argument("--list", action="store_true", help="list the tests")
    ap.add_argument("-j", type=int, default=max(2, (os.cpu_count() or 2)), help="tests to run at the same time")
    ap.add_argument("--in-namespace", action="store_true", help=argparse.SUPPRESS)
    args = ap.parse_args()
    if args.list:
        for name, f in TESTS.items():
            print("%-15s %s" % (name, f.__doc__))
        return 0
    if args.in_namespace:
        r = run_one(args.tests[0])
        os.system("pkill -KILL -P %d" % os.getpid())
        os._exit(r)

    todo = args.tests or list(TESTS)
    running, failed = [], 0
    while todo or running:
        while todo and len(running) < args.j:
            running.append(subprocess.Popen(["unshare", "-n", sys.executable, os.path.abspath(__file__), "--in-namespace", todo.pop(0)]))
        for p in list(running):
            if p.poll() is not None:
                failed += p.returncode != 0
                running.remove(p)
        time.sleep(0.05)
    print("%s" % ("all passed" if not failed else "%d failed" % failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
