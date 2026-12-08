# UDPspeeder

A Tunnel which Improves your Network Quality on a High-latency Lossy Link by using Forward Error Correction.

When used alone, UDPspeeder improves only UDP connection. Nevertheless, if you used UDPspeeder + any UDP-based VPN together,
you can improve any traffic(include TCP/UDP/ICMP), currently OpenVPN/L2TP/ShadowVPN are confirmed to be supported。

![](/images/en/udpspeeder.PNG)

or

![image_vpn](/images/en/udpspeeder+openvpn3.PNG)

Assume your local network to your server is lossy. Just establish a VPN connection to your server with UDPspeeder + any UDP-based VPN, access your server via this VPN connection, then your connection quality will be significantly improved. With well-tuned parameters , you can easily reduce IP or UDP/ICMP packet-loss-rate to less than 0.01% . Besides reducing packet-loss-rate, UDPspeeder can also significantly improve your TCP latency and TCP single-thread download speed.

[UDPspeeder Wiki](https://github.com/wangyu-/UDPspeeder/wiki)

[简体中文](/doc/README.zh-cn.md)

# Efficacy
tested on a link with 100ms latency and 10% packet loss at both direction

### Ping Packet Loss
![](/images/en/ping_compare_mode1.png)

### SCP Copy Speed
![](/images/en/scp_compare2.PNG)

# Supported Platforms
Linux host (including desktop Linux,Android phone/tablet, OpenWRT router, or Raspberry PI).

For Windows and MacOS You can run UDPspeeder inside [this](https://github.com/wangyu-/udp2raw-tunnel/releases/download/20171108.0/lede-17.01.2-x86_virtual_machine_image.zip) 7.5mb virtual machine image.

# How does it work

UDPspeeder uses FEC(Forward Error Correction) to reduce packet loss rate, at the cost of additional bandwidth. The algorithm for FEC is called Reed-Solomon.

![image0](/images/en/fec.PNG)

### Reed-Solomon

`
In coding theory, the Reed–Solomon code belongs to the class of non-binary cyclic error-correcting codes. The Reed–Solomon code is based on univariate polynomials over finite fields.
`

`
It is able to detect and correct multiple symbol errors. By adding t check symbols to the data, a Reed–Solomon code can detect any combination of up to t erroneous symbols, or correct up to ⌊t/2⌋ symbols. As an erasure code, it can correct up to t known erasures, or it can detect and correct combinations of errors and erasures. Reed–Solomon codes are also suitable as multiple-burst bit-error correcting codes, since a sequence of b + 1 consecutive bit errors can affect at most two symbols of size b. The choice of t is up to the designer of the code, and may be selected within wide limits.
`

![](/images/en/rs.png)

Check wikipedia for more info, https://en.wikipedia.org/wiki/Reed–Solomon_error_correction

# Getting Started

### Installing
Download binary release from https://github.com/wangyu-/UDPspeeder/releases

### Building with Docker Compose
Build the project using the included Docker Compose configuration:

```bash
docker compose run --build --rm builder
```

The resulting `speederv2` binary is written to the project directory.

### Running and debugging with Docker Compose
Start the development container and build a debug binary:

```bash
docker compose up -d --build dev
docker compose exec dev make fast
```

Run the program in the container, replacing the example arguments as needed:

```bash
docker compose exec dev ./speederv2 -s -l0.0.0.0:4096 -r 127.0.0.1:7777 -f20:10 -k passwd
```

To debug with GDB, pass the same program arguments and set breakpoints in GDB:

```bash
docker compose exec dev gdb --args ./speederv2 -s -l0.0.0.0:4096 -r 127.0.0.1:7777 -f20:10 -k passwd
```

In GDB, use `break main` and `run`. The development service publishes UDP port 4096; change the port mapping in `compose.yaml` to match the port used by `-l`. Stop the service with `docker compose down`.

### Running and debugging in VS Code
When VS Code is attached to the `dev` container and the repository is open as the workspace, select **UDP Speeder (server)** in Run and Debug and press F5. VS Code builds the debug binary before launching it. Set breakpoints in the source files as usual.

The launch configuration uses UDP port 4096 and forwards to `127.0.0.1:7777`; edit `args` in `.vscode/launch.json` for your endpoints or options. Ensure the local port is available and update the `dev` service port mapping in `compose.yaml` if you change it.

### Running (improves UDP traffic only)
Assume your server ip is 44.55.66.77, you have a service listening on udp port 7777.

```bash
# Run at server side:
./speederv2 -s -l0.0.0.0:4096 -r 127.0.0.1:7777  -f20:10 -k "passwd"

# Run at client side
./speederv2 -c -l0.0.0.0:3333  -r44.55.66.77:4096 -f20:10 -k "passwd"
```

Now connecting to UDP port 3333 at the client side is equivalent to connecting to port 7777 at the server side, and the connection has been boosted by UDPspeeder.

##### Note

`-f20:10` means sending 10 redundant packets for every 20 original packets.

`-k` enables simple XOR encryption


# Improves all traffic with OpenVPN + UDPspeeder

See [UDPspeeder + openvpn config guide](https://github.com/wangyu-/UDPspeeder/wiki/UDPspeeder-openvpn-config-guide).

# Advanced Topic

### Full Options
```
UDPspeeder V2
git version: 3e248b414c    build date: Aug  5 2018 21:59:52
repository: https://github.com/wangyu-/UDPspeeder

usage:
    run as client: ./this_program -c -l local_listen_ip:local_port -r server_ip:server_port  [options]
    run as server: ./this_program -s -l server_listen_ip:server_port -r remote_ip:remote_port  [options]

common options, must be same on both sides:
    -k,--key              <string>        key for simple xor encryption. if not set, xor is disabled
main options:
    -f,--fec              x:y             forward error correction, send y redundant packets for every x packets
    --timeout             <number>        how long could a packet be held in queue before doing fec, unit: ms, default: 8ms
    --report              <number>        turn on send/recv report, and set a period for reporting, unit: s
advanced options:
    --mode                <number>        fec-mode,available values: 0,1; mode 0(default) costs less bandwidth,no mtu problem.
                                          mode 1 usually introduces less latency, but you have to care about mtu.
    --mtu                 <number>        mtu. for mode 0, the program will split packet to segment smaller than mtu value.
                                          for mode 1, no packet will be split, the program just check if the mtu is exceed.
                                          default value: 1250. you typically shouldn't change this value.
    -q,--queue-len        <number>        fec queue len, only for mode 0, fec will be performed immediately after queue is full.
                                          default value: 200. 
    -j,--jitter           <number>        simulated jitter. randomly delay first packet for 0~<number> ms, default value: 0.
                                          do not use if you dont know what it means.
    -i,--interval         <number>        scatter each fec group to a interval of <number> ms, to protect burst packet loss.
                                          default value: 0. do not use if you dont know what it means.
    -f,--fec              x1:y1,x2:y2,..  similar to -f/--fec above,fine-grained fec parameters,may help save bandwidth.
                                          example: "-f 1:3,2:4,10:6,20:10". check repo for details
    --random-drop         <number>        simulate packet loss, unit: 0.01%. default value: 0.
    --disable-obscure     <number>        disable obscure, to save a bit bandwidth and cpu.
developer options:
    --fifo                <string>        use a fifo(named pipe) for sending commands to the running program, so that you
                                          can change fec encode parameters dynamically, check readme.md in repository for
                                          supported commands.
    --mgmt-sock           <path>          open a management socket (Linux only) for speederctl, to show status,
                                          and list and disconnect clients at runtime. The socket is created with mode 0600.
    -j ,--jitter          jmin:jmax       similar to -j above, but create jitter randomly between jmin and jmax
    -i,--interval         imin:imax       similar to -i above, but scatter randomly between imin and imax
    --decode-buf          <number>        size of buffer of fec decoder,u nit: packet, default: 2000
    --fix-latency         <number>        try to stabilize latency, only for mode 0
    --delay-capacity      <number>        max number of delayed packets
    --disable-fec         <number>        completely disable fec, turn the program into a normal udp tunnel
    --sock-buf            <number>        buf size for socket, >=10 and <=10240, unit: kbyte, default: 1024
log and help options:
    --log-level           <number>        0: never    1: fatal   2: error   3: warn 
                                          4: info (default)      5: debug   6: trace
    --log-position                        enable file name, function name, line number in log
    --disable-color                       disable log color
    -h,--help                             print this help message

```
#### `--fifo` option
Use a fifo(named pipe) for sending commands to the running program. For example `--fifo fifo.file`, you can use following commands to change parameters dynamically:
```
echo fec 19:9 > fifo.file
echo mtu 1100 > fifo.file
echo timeout 5 > fifo.file
echo queue-len 100 > fifo.file
echo mode 0 > fifo.file
```

#### Client management: `--mgmt-sock` and `speederctl`
On a Linux server, `--mgmt-sock <path>` opens a local management socket. The `speederctl` tool, built together with `speederv2`, uses it to show the server status and connected clients, and to disconnect clients at runtime:
```
./speederv2 -s -l0.0.0.0:4096 -r127.0.0.1:7777 -k "passwd" --mgmt-sock /run/speederv2.sock

./speederctl -S /run/speederv2.sock ping                         # check that the socket is reachable
./speederctl -S /run/speederv2.sock status                       # version, uptime, traffic per listen address
./speederctl -S /run/speederv2.sock client list                  # list all clients
./speederctl -S /run/speederv2.sock client show 203.0.113.7:51820
./speederctl -S /run/speederv2.sock client kill 203.0.113.7:51820
./speederctl -S /run/speederv2.sock --json client list           # JSON for scripts and monitoring
./speederctl --version                                           # version of speederctl itself
```
Example of `client list`:
```
ADDRESS            LISTEN        FIRST SEEN  LAST RECV  SESSIONS  RX PKT   RX BYTES  TX PKT   TX BYTES
203.0.113.7:51820  0.0.0.0:4096  2h13m       0.2s       1         1203345  1.1G      1180022  980M
192.0.2.44:60001   0.0.0.0:4096  1d03h       37m12s     1         3402117  2.9G      3519004  3.4G
2 clients (max 200)
```
- Clients are identified by their address exactly as printed here and in the `new connection from ...` log line, including `[...]` for IPv6.
- `LAST RECV` is the time since the last packet *from the client*. Traffic from the `-r` target does not count. A client that has gone away keeps a session open as long as the target keeps sending to it, so the idle timeouts never remove it; a large `LAST RECV` shows such a dead connection.
- RX and TX are seen from the server: RX is received from the client, TX is sent to it. They count original packets; `client show` and the JSON output also show the FEC packets on the wire.
- `client kill` frees the client's FEC state, sessions and sockets at once. It is meant for cleaning up dead connections: the address is not blocked, and if the client keeps sending it is accepted again as a new client.
- The socket is created with mode 0600, so only the user running `speederv2` can use it. It is removed on exit; a stale socket left by a crash is replaced at the next start.
- Only Linux is supported. Only `ping` works on a client (`-c`) instance; `status` and `client` commands are server only.
- `speederctl` exit status: 0 success, 1 the server rejected the command, 2 cannot connect, 3 usage error or timeout. See `speederctl -h`.

Example of `status`:
```
version  a522d4d6f1
started  2026-12-06 09:14:02 +0800
uptime   2d05h
clients  3 (max 200)

LISTEN               CLIENTS  RX PKT   RX BYTES  RX FEC PKT  RX FEC BYTES  TX PKT   TX BYTES  TX FEC PKT  TX FEC BYTES  DROP   FEC LATE  FEC DROP
192.168.0.1:4096     2        1208866  1.1G      1405230     1.3G          1185432  982M      1380119     1.1G          12     452110    31
192.168.0.1:5000     1        3402117  2.9G      3980021     3.6G          3519004  3.4G      4102230     4.1G          0      1120387   20457
192.168.0.1:5001     0        0        0B        0           0B            0        0B        0           0B            0      0         0
TOTAL                3        4610983  4.0G      5385251     4.9G          4704436  4.3G      5482349     5.2G          12     1572497   20488

ctl version a522d4d6f1
```
- One row per listen address (IP:port), in startup order. The counters start when the server starts and are kept after clients are removed, unlike those of `client list`.
- `version` is the git commit of the server, `ctl version` the one of `speederctl`; they may differ.
- `DROP`: packets dropped on receive: larger than the maximum packet size, failing the key/checksum check (wrong `-k`, garbage), or from a new client when the client limit is reached.
- `FEC LATE`: redundant packets that arrived after their FEC group was already decoded. This is normal with FEC and grows with the redundancy.
- `FEC DROP`: other packets the FEC decoder discarded: replays inside the anti-replay window, duplicates, malformed FEC headers, and packets of groups that could not be decoded or were incomplete. A growing value points to a problem, for example more loss than the redundancy covers.
- `--json status` gives every reason separately, under `drop` and `fec_drop`, and raw numbers for scripts.


# wiki
Check wiki for more info:

https://github.com/wangyu-/UDPspeeder/wiki

# Related repo

You can also try tinyfecVPN, a lightweight high-performance VPN with UDPspeeder's function built-in, repo:

https://github.com/wangyu-/tinyfecVPN

You can use udp2raw with UDPspeeder together to get better speed on some ISP with UDP QoS(UDP throttling), repo: 

https://github.com/wangyu-/udp2raw-tunnel
