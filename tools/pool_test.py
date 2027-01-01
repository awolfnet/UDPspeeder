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
import functools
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


# the packet format, to craft and read packets. see userstory/key-rotation.md
M64 = (1 << 64) - 1


def siphash(key, data):
    def rounds(n):
        nonlocal a, b, c, d
        for _ in range(n):
            a = (a + b) & M64
            b = ((b << 13 | b >> 51) & M64) ^ a
            a = (a << 32 | a >> 32) & M64
            c = (c + d) & M64
            d = ((d << 16 | d >> 48) & M64) ^ c
            a = (a + d) & M64
            d = ((d << 21 | d >> 43) & M64) ^ a
            c = (c + b) & M64
            b = ((b << 17 | b >> 47) & M64) ^ c
            c = (c << 32 | c >> 32) & M64
    k0, k1 = struct.unpack("<QQ", key)
    a, b, c, d = k0 ^ 0x736f6d6570736575, k1 ^ 0x646f72616e646f6d, k0 ^ 0x6c7967656e657261, k1 ^ 0x7465646279746573
    data += bytes(7 - len(data) % 8) + bytes([len(data) & 255])
    for (m,) in struct.iter_unpack("<Q", data):
        d ^= m
        rounds(2)
        a ^= m
    c ^= 0xff
    rounds(4)
    return a ^ b ^ c ^ d


def expand(key, label, data, n):
    return b"".join(struct.pack("<Q", siphash(key, bytes([label, i]) + data)) for i in range((n + 7) // 8))[:n]


@functools.lru_cache(None)
def fixed_keys(key):
    root = expand(bytes(16), 0, key.encode(), 16)
    return root, expand(root, 1, b"", 32), expand(root, 2, b"", 16)


@functools.lru_cache(None)
def conn_key(key, client_and_number):
    return expand(fixed_keys(key)[0], 3, client_and_number, 32)


def xor(data, key):
    return bytes(b ^ key[i % len(key)] for i, b in enumerate(data))


def cook(data, key=KEY):
    """data starts with a header; if it is shorter, the result is only like a packet"""
    _, header_key, mask_key = fixed_keys(key)
    data += struct.pack(">I", zlib.crc32(data) & 0xffffffff)
    iv = os.urandom(random.randint(4, 32))
    masks = expand(mask_key, 0, iv, 18), conn_key(key, data[2:12])
    data = xor(data, iv)
    tail = iv + bytes([len(iv) ^ iv[-1]])
    return xor(data[:18], masks[0]) + xor(data[18:], masks[1]) + xor(tail[::-1], header_key)[::-1]


def cook_old(data, key=KEY):
    """the format before connection keys"""
    data += struct.pack(">I", zlib.crc32(data) & 0xffffffff)
    iv = os.urandom(random.randint(4, 32))
    return xor(xor(data, iv) + iv + bytes([len(iv)]), key.encode())


def decook(data, key=KEY):
    """returns header and payload, None if the packet is not valid"""
    _, header_key, mask_key = fixed_keys(key)
    tail = xor(data[:-34:-1], header_key)[::-1]
    n = tail[-1] ^ tail[-2]
    if not 4 <= n <= 32 or len(data) < 18 + 4 + n + 1:
        return None
    iv, body = tail[-1 - n:-1], xor(data[:-1 - n], tail[-1 - n:-1])
    head = xor(body[:18], expand(mask_key, 0, iv, 18))
    body = head + xor(body[18:], conn_key(key, head[2:12]))
    if struct.pack(">I", zlib.crc32(body[:-4]) & 0xffffffff) != body[-4:]:
        return None
    return body[:-4]


def header(type_, slot, session, number, key_number=0):
    return struct.pack(">BBQQ", type_, slot, session, key_number << 48 | number)


Header = collections.namedtuple("Header", "type slot session key_number number")


def parse(data):
    type_, slot, session, number = struct.unpack(">BBQQ", data[:18])
    return Header(type_, slot, session, number >> 48, number & (1 << 48) - 1)


class Capture(threading.Thread):
    """records the UDP packets on the loopback interface as (time, source port, destination port, payload)"""

    def __init__(self):
        super().__init__(daemon=True)
        self.sock = socket.socket(socket.AF_PACKET, socket.SOCK_DGRAM, socket.htons(0x0800))
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16 << 20)
        self.packets = []
        self.start()

    def run(self):
        while True:
            p, addr = self.sock.recvfrom(65536)
            if addr[2] == 4 or p[9] != 17:  # PACKET_OUTGOING: every packet is seen twice on lo
                continue
            udp = p[(p[0] & 15) * 4:]
            sport, dport = struct.unpack(">HH", udp[:4])
            self.packets.append((time.time(), sport, dport, udp[8:]))

    def tunnel(self, to_server, begin=0):
        """valid tunnel packets as (time, port of the client, header)"""
        out = []
        for t, sport, dport, data in list(self.packets):
            if t < begin or not 5000 <= (dport if to_server else sport) <= 5099:
                continue
            p = decook(data)
            if p:
                out.append((t, sport if to_server else dport, parse(p)))
        return out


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
    while not traffic.got:  # the first connections are used without a test and may be blocked
        check(time.time() < traffic.sent[0] + 60, "no working port found")
        time.sleep(0.1)
    begin = time.time()
    while True:
        time.sleep(1)
        failed = len(re.findall("test of port", t.log("client")))
        p = t.pool()
        if time.time() > begin + 75 or (time.time() > begin + 25 and failed >= 1 and p["replaced"]["time"] >= 3):
            break
    traffic.finish()
    lost = traffic.lost(begin + 0.1)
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
    check("CLIENTS" not in t.ctl("server", "status").stdout.decode(), "status shows clients per listen address")
    row = t.ctl("server", "client", "list").stdout.decode().splitlines()[1]
    check(row.split()[:3] == [c["id"], "127.0.0.1", "4/4"], "list: " + row)
    show = t.ctl("server", "client", "show", c["id"]).stdout.decode().split("\n\n")
    check([x.split() for x in show[0].splitlines()[:3]][:2] == [["id", c["id"]], ["address", "127.0.0.1"]] and "listen" not in show[0], show[0])
    check(all(x["addr"] in show[1] and x["listen"] in show[1] for x in c["connections"]), show[1])
    for name in ("0" * 16, "127.0.0.1:1", "x"):
        r = t.ctl("server", "client", "show", name, ok=False)
        check(r.returncode == 1 and b"no such client" in r.stderr, "%s" % r)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.9", 0))  # a connection from another address
    s.sendto(cook(header(2, 9, int(c["id"], 16), 1 << 20)), ("127.0.0.1", 5000))
    time.sleep(0.02)
    row = t.ctl("server", "client", "list").stdout.decode().splitlines()[1]
    check(re.match(r"[0-9a-f]{16}  127\.0\.0\.[19] \(\+1\)  5/5  ", row), "two addresses: " + row)
    for i in range(10):
        c = t.clients()[0]
        out = t.ctl("server", "client", "kill", c["id"] if i % 2 else random.choice(c["connections"])["addr"]).stdout.decode()
        check(out == "killed %s\n" % c["id"], out)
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
    heads = [parse(decook(d)) for d in recorded]
    check(set(h.key_number for h in heads) == {0}, "key numbers")
    top = max(h.number for h in heads)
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
            data = cook_old(struct.pack(">IBBBB", rnd.getrandbits(32), i % 2, 20, 10, i % 30) + os.urandom(50))
        elif kind == 2:  # too short, or a bad slot, type or number
            data = cook(bytes([1, 0]) + os.urandom(rnd.randint(0, 15)))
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
    check(not select.select([s], [], [], 0)[0], "the server has answered")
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
        data = cook(header(rnd.choice([0x81, 0x82, 0x83, 1, 9]), i % 20, session if i % 3 else 5, i) + os.urandom(rnd.choice([0, 8, 30])))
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
    check(decook(good), "test packet")
    for i in range(len(good)):
        s.sendto(good[:i] + bytes([good[i] ^ 0x10]) + good[i + 1:], ("127.0.0.1", 5000))
    time.sleep(0.2)
    d = t.js("server", "status")["total"]["drop"]
    check(d["invalid"] == len(good) and not t.clients(), "%s" % d)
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
    states = []
    for _ in range(12):  # new ones are used at once, and fail again
        states += [x["state"] for x in t.current()]
        time.sleep(0.5)
    check("failed" in states, "%s" % states)
    check(b"stale" in t.ctl("server", "client", "show", t.pool()["id"]).stdout, "text output")
    ipt("-F", "INPUT")
    begin = time.time()
    time.sleep(16)
    traffic.finish()
    lost = traffic.lost(begin + 6)  # a socket that was blocked works again, but a new one may be opened just now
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
                 c + ["-r", "127.0.0.1:5000", "--out-addr", "[::1]:0"], c + d + ["--disable-obscure"], s + ["--disable-checksum"],
                 s + ["--probe-wait", "3-7"], s + ["--probe-interval", "500"], s + ["--probe-count", "5"], c + d + ["--confirm-window", "3"],
                 c + d + ["--probe-wait", "0"], c + d + ["--probe-wait", "7-3"], c + d + ["--probe-wait", "2-61"], c + d + ["--probe-interval", "99"],
                 c + d + ["--probe-interval", "5001"], c + d + ["--probe-count", "0"], c + d + ["--probe-count", "21"], s + ["--confirm-window", "0"],
                 s + ["--confirm-window", "61"], s + ["--confirm-window", "3x"]):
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


def restart(client, dest=True):
    """the server is started again, the connections are older than that"""
    t = Tunnel(client, dest=dest)
    traffic = Traffic(pps=200)
    time.sleep(3)
    t.stop("server")
    time.sleep(1)
    t.start("server")
    begin = time.time()
    time.sleep(3)
    traffic.finish()
    check(not traffic.lost(begin), "%d lost" % len(traffic.lost(begin)))
    check(t.pool()["replaced"] == {"time": 0, "failed": 0}, "%s" % t.pool()["replaced"])
    t.close()


@test
def restart_1():
    """server restart, one connection: traffic goes on at once"""
    restart([])


@test
def restart_4():
    """the same with 4 connections"""
    restart(["--connections", "4"])


@test
def restart_fixed():
    """the same with a fixed source port"""
    restart(["--out-addr", "127.0.0.1:40000"], ["-r", "127.0.0.1:5000"])


@test
def keys():
    """every connection has its own key number, in both directions, and packets have no fixed relation"""
    capture = Capture()
    t = Tunnel(["--connections", "2", "--conn-lifetime", "5"])
    traffic = Traffic(pps=100, size=300)
    time.sleep(14)
    check(not traffic.finish(), "loss")
    numbers = {}
    for to_server in (True, False):
        for _, port, h in capture.tunnel(to_server):
            numbers.setdefault(port, set()).add(h.key_number)
    check(len(numbers) >= 5 and all(len(n) == 1 for n in numbers.values()), "%s" % numbers)
    shown = {c["key_number"] for c in t.current()}
    check(shown == {c["key_number"] for c in t.clients()[0]["connections"]} and len(shown) == 2 and max(shown) > 1, "speederctl shows %s" % shown)
    check(sorted(min(n) for n in numbers.values()) == list(range(len(numbers))), "%s" % numbers)
    sizes = collections.defaultdict(set)
    for _, sport, dport, data in capture.packets:
        if 5000 <= dport <= 5099:
            sizes[len(data)].add(data[-1])
    n, last = max((len(v), k) for k, v in sizes.items())
    check(n > 20, "the last byte has only %d values" % n)
    t.close()
    return "%d connections" % len(numbers)


def quiet(client, pps, seconds=30):
    capture = Capture()
    t = Tunnel(client)
    traffic = Traffic(pps=pps, size=100)
    time.sleep(seconds)
    check(not traffic.finish(), "loss")
    replaced = t.pool()["replaced"]  # before decoding, which takes seconds while connections go on being replaced
    types = collections.Counter(h.type for _, _, h in capture.tunnel(False))
    check(types[0x81] > 0 and replaced["failed"] == 0, "%s %s" % (types, replaced))
    t.close()
    return types[0x83], replaced["time"]


@test
def quiet_busy():
    """the server answers no probes while data flows in both directions"""
    n, _ = quiet(["--connections", "4"], 50)
    check(n == 0, "%d probe replies" % n)


@test
def quiet_sparse():
    """nor with a packet every 4 seconds that is answered"""
    n, _ = quiet(["--connections", "4"], 0.25)
    check(n == 0, "%d probe replies" % n)


@test
def quiet_lifetime():
    """one reply for each new connection"""
    n, replaced = quiet(["--connections", "4", "--conn-lifetime", "8-12"], 50)
    check(replaced > 4 and replaced <= n <= replaced + 1, "%d probe replies, %d replacements" % (n, replaced))
    return "%d replies, %d replacements" % (n, replaced)


@test
def first_blocked():
    """all ports chosen at the start are blocked: the client finds others, although the server does not know it"""
    t = Tunnel(["--connections", "2"])
    for c in t.current():
        ipt("-A", "INPUT", "-p", "udp", "--dport", c["destination"].split(":")[1], "-j", "DROP")
    traffic = Traffic(pps=100)
    time.sleep(20)
    traffic.finish()
    check(traffic.got, "never recovered")
    first = min(traffic.got)
    check(traffic.sent[first] - traffic.sent[0] < 15, "after %.1f s" % (traffic.sent[first] - traffic.sent[0]))
    t.close()
    return "after %.1f s" % (traffic.sent[first] - traffic.sent[0])


@test
def only_down():
    """data flows only to the client: all connections stay in use, without probe replies"""
    capture = Capture()
    t = Tunnel(["--connections", "4"])
    traffic = Traffic(pps=100)
    time.sleep(1)
    check(not traffic.finish(), "loss")
    begin = time.time()
    while time.time() < begin + 30:
        t.target.sock.sendto(b"x" * 1000, t.target.peers[0])
        time.sleep(0.01)
    c = t.clients()[0]["connections"]
    check(all(x["state"] == "in use" for x in c), "%s" % c)
    late = [(port, h.type) for _, port, h in capture.tunnel(False, begin + 20)]
    share = collections.Counter(port for port, _ in late)
    check(len(share) == 4 and min(share.values()) > 0.9 * max(share.values()), "%s" % share)
    check(not any(type_ == 0x83 for _, type_ in late), "probe replies")
    t.close()
    return "%d packets from the client in 30 s" % len(capture.tunnel(True, begin))


@test
def conns_kill():
    """conns list, and conns kill for one of 4 connections"""
    capture = Capture()
    t = Tunnel(["--connections", "4"])
    traffic = Traffic(pps=2500)  # full groups
    time.sleep(2)
    j = t.js("server", "conns", "list")
    mine = {(c["key_number"], "127.0.0.1:%d" % c["source_port"], c["destination"]) for c in t.current()}
    check({(c["key_number"], c["addr"], c["listen"]) for c in j["connections"]} == mine and j["count"] == 4 and j["clients"] == 1, "%s" % j)
    text = t.ctl("server", "conns", "list").stdout.decode().splitlines()
    check(len(text) == 6 and text[0].split()[:3] == ["ID:SLOT", "CLIENT", "SERVER"] and text[5] == "4 connections, 1 client", "%s" % text)
    victim = t.current()[1]
    addr, name, begin = "127.0.0.1:%d" % victim["source_port"], t.pool()["id"] + ":1", time.time()
    check(text[2].split()[:3] == [name, addr, victim["destination"]], text[2])
    out = t.ctl("server", "conns", "kill", name).stdout.decode()
    check(out == "killed %s, %s -> %s, key %d\n" % (name, addr, victim["destination"], victim["key_number"]), out)
    check(t.ctl("server", "conns", "kill", name, ok=False).returncode == 1, "killed twice")
    check(addr not in t.ctl("server", "conns", "list").stdout.decode(), "still listed")
    while t.current()[1]["source_port"] == victim["source_port"]:
        check(time.time() < begin + 10.5, "not replaced")
        time.sleep(0.05)
    seconds = time.time() - begin
    time.sleep(1)
    lost = traffic.finish()
    check(not lost, "%d of %d lost" % (len(lost), len(traffic.sent)))
    check(not [1 for t0, port, _ in capture.tunnel(False, begin + 0.3) if port == victim["source_port"]], "the server still sent on it")
    check(t.js("server", "status")["total"]["drop"]["killed"] > 100 and t.js("server", "conns", "list")["count"] == 4, "count")
    for args in (["kill"], ["kill", "x"], ["kill", addr], ["kill", name[:-2]], ["kill", name[:-1]], ["kill", name[:-1] + "9"], ["kill", name[:-1] + "01"],
                 ["kill", name, "x"], ["list", "x"], ["x"], []):
        check(t.ctl("server", "conns", *args, ok=False).returncode == 1, "%s" % args)
    check(t.ctl("client", "conns", "list", ok=False).returncode == 1, "conns on a client")
    # one source address for two connections
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    session, addr = int(t.pool()["id"], 16), "127.0.0.1:%d" % s.getsockname()[1]
    for i in (0, 1):
        s.sendto(cook(header(2, 8 + i, session, (1 << 30) + i, 500 + i)), ("127.0.0.1", 5000 + i))
    time.sleep(0.2)
    t.ctl("server", "conns", "kill", t.pool()["id"] + ":9")
    left = [c["listen"] for c in t.js("server", "conns", "list")["connections"] if c["addr"] == addr]
    check(left == ["127.0.0.1:5000"], "%s" % left)
    # a late packet of the connection that had the slot before must not end the kill
    killed = t.js("server", "status")["total"]["drop"]["killed"]
    for number, key in (((1 << 30) - 1, 499), ((1 << 30) + 2, 501), ((1 << 30) + 3, 501)):
        s.sendto(cook(header(2, 9, session, number, key)), ("127.0.0.1", 5001))
        time.sleep(0.1)
    left = [c["listen"] for c in t.js("server", "conns", "list")["connections"] if c["addr"] == addr]
    check(left == ["127.0.0.1:5000"], "back after a late packet: %s" % left)
    check(t.js("server", "status")["total"]["drop"]["killed"] >= killed + 2, "late packets not counted")
    t.close()
    return "replaced after %.1f s" % seconds


@test
def conns_kill_fixed():
    """a killed connection that the client cannot replace works again after 60 s"""
    t = Tunnel(["--out-addr", "127.0.0.1:40000"], dest=["-r", "127.0.0.1:5000"])
    traffic = Traffic(pps=50)
    time.sleep(1)
    t.ctl("server", "conns", "kill", t.pool()["id"] + ":0")
    begin = time.time()
    time.sleep(1)
    # a client without any connection
    client = t.clients()[0]
    check(client["connections"] == [] and t.js("server", "conns", "list")["count"] == 0, "%s" % client)
    for args in (["client", "list"], ["client", "show", client["id"]], ["conns", "list"], ["status"]):
        t.ctl("server", *args)
    time.sleep(63)
    traffic.finish()
    first = min(n for n in traffic.got if traffic.sent[n] > begin + 0.2)
    seconds = traffic.sent[first] - begin
    check(59 < seconds < 61.5 and not traffic.lost(begin + 62), "after %.1f s" % seconds)
    t.close()


def one_way(client, server, limit):
    """the way to the server is blocked while the server goes on sending"""
    t = Tunnel(client, server)
    traffic = Traffic(pps=100)
    time.sleep(2)
    c = t.current()[0]
    stop = []

    def push():  # data of the target that is no answer
        while not stop:
            t.target.sock.sendto(b"x" * 100, t.target.peers[0])
            time.sleep(0.02)
    traffic.receive = lambda timeout, f=traffic.receive: None
    threading.Thread(target=push, daemon=True).start()
    ipt("-A", "INPUT", "-p", "udp", "--dport", c["destination"].split(":")[1], "-j", "DROP")
    begin = time.time()
    seen = []
    while True:
        server, client = t.clients()[0]["connections"][0], t.current()[0]
        if client["source_port"] != c["source_port"]:
            break
        seen.append((client, server))
        check(time.time() < begin + limit + 0.5, "not detected")
        check(client["recv_idle_ms"] < 1000 or time.time() < begin + 1, "the server has stopped sending")
        time.sleep(0.05)
    seconds = time.time() - begin
    client, server = seen[-1]
    check(client["key_number"] == server["key_number"] and server["reports"] == "no recv", "%s" % (seen[-1],))
    check(client["confirmed_ms"] > 1500 and client["recv_idle_ms"] < 1000 and max(c["probes_sent"] for c, _ in seen) >= 3, "%s" % (seen[-1],))
    check(seen[0][1]["reports"] == "ok" and seen[0][0]["probes_sent"] == 0, "%s" % (seen[0],))
    stop.append(1)
    traffic.stop_flag = True
    t.close()
    return seconds


@test
def one_way_default():
    """a blocked way to the server is detected within 12.5 s, although the server goes on sending"""
    seconds = one_way([], [], 12.5)
    check(seconds > 7.5, "too early, the options have no effect: %.1f s" % seconds)
    return "%.1f s" % seconds


@test
def one_way_options():
    """the same with shorter times set by options"""
    t = Tunnel(["--probe-wait", "2-4", "--probe-interval", "300", "--probe-count", "7"], ["--confirm-window", "2"])
    check(t.pool()["probing"] == {"wait_min_ms": 2000, "wait_max_ms": 4000, "interval_ms": 300, "count": 7}, "%s" % t.pool())
    check(t.js("server", "status")["confirm_window_ms"] == 2000, "confirm window")
    check(b"wait 2-4s, interval 300ms, count 7" in t.ctl("client", "status").stdout, "text output")
    t.close()
    return "%.1f s" % one_way(["--probe-wait", "1-2", "--probe-interval", "200", "--probe-count", "6"], ["--confirm-window", "1"], 1 + 2 + 1.2)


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
