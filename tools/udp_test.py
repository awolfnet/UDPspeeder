#!/usr/bin/env python3
"""
UDP 收发一致性测试脚本

脚本在本地端口(--listen)上打开 UDP socket，并从这个 socket 向目标地址(--connect)
循环发送报文，然后等待监听端口收到数据，逐字节比较收到的内容和发送的内容。
测试结束后打印测试报告。

因为报文从监听端口发出，以下两种场景都能用：
  1) 回显(echo)：对端把报文原样发回源地址
  2) 转发：隧道 / 转发程序把报文送到本机的监听端口

报文格式：前 8 字节为 序号(uint32) + 校验魔数(uint32)，其余为随机数据。
如果 --size 小于 8，就不带序号，按发送顺序逐个比较。

示例：
  # 本地自测：先开一个 echo 服务，再运行测试
  python3 udp_test.py --echo-server --listen 9000
  python3 udp_test.py --listen 8000 --connect 127.0.0.1:9000 --size 1200 --count 1000

  # 测试隧道：数据发往隧道入口 7777，隧道出口把数据转发到本机 8000
  python3 udp_test.py --listen 8000 --connect 127.0.0.1:7777 --size 500 --count 100

双向测试 (-b)：
  另开一个发送 socket（随机端口）向 --connect 发送；监听端口收到报文后原样发回
  报文的来源地址，发送 socket 收到回程报文后进行比较。这样报文正反两个方向都会经过隧道。

  # 本地自测：发送 socket -> 监听端口 8000 -> 原样返回 -> 发送 socket
  python3 udp_test.py -b --listen 8000 --connect 127.0.0.1:8000 --count 1000

  # 测隧道：隧道入口 7777，出口转发到本机 8000，回程原路返回
  python3 udp_test.py -b --listen 8000 --connect 127.0.0.1:7777 --size 500 --count 100
"""

import argparse
import os
import select
import socket
import struct
import sys
import time

HEADER = struct.Struct("!II")  # seq, magic
MAGIC = 0x5544_5054  # "UDPT"


def parse_addr(text, default_host="127.0.0.1"):
    """把 'host:port' 或 'port' 解析成 (host, port)。"""
    if text.startswith("["):  # [ipv6]:port
        host, _, port = text[1:].partition("]:")
    elif text.count(":") == 1:
        host, _, port = text.partition(":")
    elif text.isdigit():
        host, port = default_host, text
    else:
        raise argparse.ArgumentTypeError(f"地址格式错误: {text}，应为 host:port 或 port")
    try:
        port = int(port)
    except ValueError:
        raise argparse.ArgumentTypeError(f"端口不是数字: {text}")
    if not 0 < port < 65536:
        raise argparse.ArgumentTypeError(f"端口超出范围: {port}")
    return host or default_host, port


def make_socket(bind_host, bind_port, peer_host=None):
    family = socket.AF_INET6 if ":" in (peer_host or bind_host) else socket.AF_INET
    sock = socket.socket(family, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
    if family == socket.AF_INET6 and bind_host == "0.0.0.0":
        bind_host = "::"
    sock.bind((bind_host, bind_port))
    return sock


def build_payload(seq, size):
    if size < HEADER.size:
        return os.urandom(size)
    return HEADER.pack(seq, MAGIC) + os.urandom(size - HEADER.size)


def run_echo_server(args):
    """简单的回显服务，方便本地自测。"""
    sock = make_socket(args.bind, args.listen)
    print(f"[echo] 在 {args.bind}:{args.listen} 上回显，Ctrl+C 退出")
    n = 0
    try:
        while True:
            data, addr = sock.recvfrom(65535)
            sock.sendto(data, addr)
            n += 1
            if args.verbose:
                print(f"[echo] {len(data)} 字节 来自 {addr}")
    except KeyboardInterrupt:
        print(f"\n[echo] 退出，共回显 {n} 个报文")


class Stats:
    def __init__(self):
        self.sent = 0
        self.send_errors = 0
        self.received = 0
        self.matched = 0
        self.mismatched = 0
        self.duplicated = 0
        self.unexpected = 0  # 无法识别的报文（序号未知 / 魔数不对）
        self.out_of_order = 0
        self.rtts = []
        self.bytes_sent = 0
        self.bytes_received = 0
        self.mismatch_samples = []
        # 双向模式下监听端口(去程)的统计
        self.fwd_received = 0
        self.fwd_bytes = 0
        self.echo_errors = 0


def first_diff(a, b):
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y:
            return i
    return min(len(a), len(b))


def handle_packet(data, stats, pending, done, ordered_queue, last_seq, args):
    """处理收到的一个报文；返回最新的序号。"""
    stats.received += 1
    stats.bytes_received += len(data)
    now = time.perf_counter()

    if args.size < HEADER.size:
        # 没有序号，只能按发送顺序比较
        if not ordered_queue:
            stats.unexpected += 1
            return last_seq
        seq, sent_data, t0 = ordered_queue.pop(0)
        pending.pop(seq, None)
    else:
        if len(data) < HEADER.size:
            stats.unexpected += 1
            return last_seq
        seq, magic = HEADER.unpack_from(data)
        if magic != MAGIC:
            stats.unexpected += 1
            return last_seq
        if seq in done:
            stats.duplicated += 1
            return last_seq
        if seq not in pending:
            stats.unexpected += 1
            return last_seq
        sent_data, t0 = pending.pop(seq)

    done.add(seq)
    if seq < last_seq:
        stats.out_of_order += 1
    last_seq = max(last_seq, seq)

    if data == sent_data:
        stats.matched += 1
        stats.rtts.append((now - t0) * 1000)
    else:
        stats.mismatched += 1
        if len(stats.mismatch_samples) < 10:
            stats.mismatch_samples.append(
                (seq, len(sent_data), len(data), first_diff(sent_data, data))
            )
        if args.verbose:
            print(f"  [不一致] seq={seq} 发送 {len(sent_data)} 字节, 收到 {len(data)} 字节")
    return last_seq


def run_test(args):
    peer = args.connect
    listen_sock = make_socket(args.bind, args.listen, peer[0])
    if args.bidirectional:
        # 独立的发送 socket，比较的是它收到的回程报文
        sock = make_socket(args.bind, 0, peer[0])
        socks = [sock, listen_sock]
        print(f"模式: 双向  发送端口 {sock.getsockname()[1]} -> 目标 {peer[0]}:{peer[1]}"
              f" -> 监听 {args.bind}:{args.listen} -> 原样返回 -> 发送端口")
    else:
        # 单向：从监听 socket 发出，在监听 socket 上接收比较
        sock = listen_sock
        socks = [sock]
        print(f"模式: 单向  监听: {args.bind}:{args.listen}  ->  目标: {peer[0]}:{peer[1]}")
    for s in socks:
        s.setblocking(False)
    print(f"报文长度: {args.size} 字节, 次数: {args.count}, 间隔: {args.interval}s, "
          f"超时: {args.timeout}s, 窗口: {args.window}")
    print("-" * 60)

    stats = Stats()
    pending = {}        # seq -> (payload, send_time)
    done = set()
    ordered_queue = []  # size < 8 时使用
    last_seq = -1
    start = time.perf_counter()

    def drain(block_until, limit=1):
        """接收数据，直到 block_until 时刻，或者在途报文数少于 limit。"""
        nonlocal last_seq
        while True:
            if block_until > time.perf_counter() and len(pending) < limit:
                block_until = 0  # 条件已满足，只把已到达的数据非阻塞读完
            remaining = max(0.0, block_until - time.perf_counter())
            readable, _, _ = select.select(socks, [], [], remaining)
            if not readable:
                return
            for s in readable:
                try:
                    data, addr = s.recvfrom(65535)
                except (BlockingIOError, InterruptedError):
                    continue
                except ConnectionResetError:
                    # Windows 上收到 ICMP 端口不可达时会抛出
                    continue
                if s is listen_sock and args.bidirectional:
                    # 去程到达监听端口：原样返回给来源地址
                    stats.fwd_received += 1
                    stats.fwd_bytes += len(data)
                    try:
                        listen_sock.sendto(data, addr)
                    except OSError as e:
                        stats.echo_errors += 1
                        if args.verbose:
                            print(f"  [回送失败] {addr}: {e}")
                else:
                    last_seq = handle_packet(data, stats, pending, done, ordered_queue,
                                             last_seq, args)

    try:
        for seq in range(args.count):
            payload = build_payload(seq, args.size)
            t0 = time.perf_counter()
            try:
                sock.sendto(payload, peer)
                stats.sent += 1
                stats.bytes_sent += len(payload)
                pending[seq] = (payload, t0)
                if args.size < HEADER.size:
                    ordered_queue.append((seq, payload, t0))
            except OSError as e:
                stats.send_errors += 1
                if args.verbose:
                    print(f"  [发送失败] seq={seq}: {e}")

            # 在途报文达到窗口上限时，等待回包（最多等 timeout）
            if len(pending) >= args.window:
                drain(time.perf_counter() + args.timeout, args.window)
                # 超时仍未收到的最早报文视为丢失，腾出窗口
                while len(pending) >= args.window:
                    oldest = min(pending)
                    pending.pop(oldest)
                    done.add(oldest)
            else:
                drain(time.perf_counter() + args.interval)

            if args.progress and (seq + 1) % args.progress == 0:
                print(f"  进度 {seq + 1}/{args.count}  收到 {stats.received}  一致 {stats.matched}")

        # 发送完毕，等待剩余报文
        deadline = time.perf_counter() + args.timeout
        while pending and time.perf_counter() < deadline:
            drain(deadline)
    except KeyboardInterrupt:
        print("\n被用户中断，输出当前结果")

    elapsed = time.perf_counter() - start
    for s in set(socks):
        s.close()
    report(args, stats, elapsed)
    return stats


def report(args, stats, elapsed):
    lost = stats.sent - stats.matched - stats.mismatched
    pct = lambda n: (n * 100.0 / stats.sent) if stats.sent else 0.0

    print("=" * 60)
    print("测试报告")
    print("=" * 60)
    print(f"目标地址       : {args.connect[0]}:{args.connect[1]}")
    print(f"监听端口       : {args.listen}")
    if args.bidirectional:
        print("测试模式       : 双向 (监听端口原样返回，发送端比较)")
    else:
        print("测试模式       : 单向 (监听端口接收并比较)")
    print(f"报文长度       : {args.size} 字节")
    print(f"计划发送       : {args.count}")
    print(f"实际发送       : {stats.sent}  (发送失败 {stats.send_errors})")
    if args.bidirectional:
        print(f"去程收到       : {stats.fwd_received}  (监听端口, 回送失败 {stats.echo_errors})")
        print(f"回程收到       : {stats.received}  (发送端)")
    else:
        print(f"收到报文       : {stats.received}")
    print(f"内容一致       : {stats.matched}  ({pct(stats.matched):.2f}%)")
    print(f"内容不一致     : {stats.mismatched}  ({pct(stats.mismatched):.2f}%)")
    print(f"丢失           : {lost}  ({pct(lost):.2f}%)")
    print(f"重复           : {stats.duplicated}")
    print(f"乱序           : {stats.out_of_order}")
    print(f"无法识别       : {stats.unexpected}")
    print(f"耗时           : {elapsed:.3f} s")
    if elapsed > 0:
        print(f"发送速率       : {stats.sent / elapsed:.1f} pps, "
              f"{stats.bytes_sent * 8 / elapsed / 1e6:.3f} Mbps")
        print(f"接收速率       : {stats.received / elapsed:.1f} pps, "
              f"{stats.bytes_received * 8 / elapsed / 1e6:.3f} Mbps")
    if stats.rtts:
        rtts = sorted(stats.rtts)
        p = lambda q: rtts[min(len(rtts) - 1, int(len(rtts) * q))]
        print(f"RTT(ms)        : min {rtts[0]:.3f} / avg {sum(rtts) / len(rtts):.3f} / "
              f"p50 {p(0.5):.3f} / p99 {p(0.99):.3f} / max {rtts[-1]:.3f}")
    if stats.mismatch_samples:
        print("不一致样例(最多 10 条):")
        for seq, slen, rlen, off in stats.mismatch_samples:
            print(f"  seq={seq} 发送长度={slen} 收到长度={rlen} 首个差异偏移={off}")

    passed = stats.sent > 0 and stats.matched == stats.sent and stats.mismatched == 0
    print("-" * 60)
    print(f"结果           : {'PASS' if passed else 'FAIL'}")
    print("=" * 60)


def main():
    parser = argparse.ArgumentParser(
        description="UDP 收发一致性测试",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    parser.add_argument("-l", "--listen", type=int, required=True, help="本地监听端口")
    parser.add_argument("-c", "--connect", type=parse_addr,
                        help="目标地址 host:port（只写端口时为 127.0.0.1）")
    parser.add_argument("-s", "--size", type=int, default=1024, help="报文长度，字节 (默认 1024)")
    parser.add_argument("-n", "--count", type=int, default=100, help="循环发送次数 (默认 100)")
    parser.add_argument("-i", "--interval", type=float, default=0.0,
                        help="每次发送后的间隔，秒 (默认 0)")
    parser.add_argument("-t", "--timeout", type=float, default=1.0,
                        help="等待回包的超时，秒 (默认 1.0)")
    parser.add_argument("-w", "--window", type=int, default=1,
                        help="最多在途报文数；1 表示一发一收 (默认 1)")
    parser.add_argument("-b", "--bidirectional", action="store_true",
                        help="双向测试：监听端口把收到的报文原样返回，由发送端比较")
    parser.add_argument("--bind", default="0.0.0.0", help="监听地址 (默认 0.0.0.0)")
    parser.add_argument("-p", "--progress", type=int, default=0, help="每 N 个报文打印一次进度")
    parser.add_argument("-v", "--verbose", action="store_true", help="打印详细信息")
    parser.add_argument("--echo-server", action="store_true",
                        help="以回显服务模式运行，便于本地自测")
    args = parser.parse_args()

    if not 0 < args.listen < 65536:
        parser.error("监听端口超出范围")
    if args.echo_server:
        run_echo_server(args)
        return 0
    if not args.connect:
        parser.error("需要 --connect 指定目标地址")
    if not 0 < args.size <= 65507:
        parser.error("报文长度必须在 1 ~ 65507 之间")
    if args.count <= 0:
        parser.error("发送次数必须大于 0")
    if args.window <= 0:
        parser.error("窗口必须大于 0")

    stats = run_test(args)
    ok = stats.sent > 0 and stats.matched == stats.sent
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
