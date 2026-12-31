# UDPspeeder
![image0](/images/cn/speedercn.PNG)

双边网络加速工具，软件本身的功能是加速UDP；不过，配合vpn可以加速全流量(包括TCP/UDP/ICMP)。通过合理配置，可以加速游戏，降低游戏的丢包和延迟；也可以加速下载和看视频这种大流量的应用。用1.5倍的流量，就可以把10%的丢包率降低到万分之一以下。跟 kcptun/finalspeed/BBR 等现有方案比，主要优势是可以加速 UDP 和 ICMP，现有方案几乎都只能加速 TCP。

我自己稳定用了几个月，用来加速美服的Brawl Stars和亚服的Mobile Legend，效果不错，加速前卡得几乎没法玩，加速后就没怎么卡过了。用来看视频也基本满速。

最新的版本是v2版，在v1版的基础上增加了FEC功能，更省流量。如果你用的是v1版（路由器固件里自带的集成版很可能是v1版的），请看[v1版主页](/doc/README.zh-cn.v1.md)

配合vpn加速全流量的原理图(已测试支持VPN的有OpenVPN、L2TP、$\*\*\*VPN):

![image0](/images/Capture2.PNG)

[English](/README.md)

[UDPspeeder Wiki](https://github.com/wangyu-/UDPspeeder/wiki)

##### 提示

如果你嫌UDPspeeder+OpenVPN麻烦，你可以尝试tinyfecVPN，一个集成了UDPspeeder功能的VPN：

tinyfecVPN的repo:

https://github.com/wangyu-/tinyfecVPN


#### 效果
![image0](/images/cn/ping_compare_cn.PNG)

![image0](/images/cn/scp_compare.PNG)


#### 原理简介
主要原理是通过冗余数据来对抗网络的丢包，发送冗余数据的方式支持FEC(Forward Error Correction)和多倍发包，其中FEC算法是Reed-Solomon。

FEC方式的原理图:

![image0](/images/en/fec.PNG)

#### 其他功能
对包的内容和长度做随机化（可以理解为混淆），从抓包看不出你发送了冗余数据，不用担心vps被封。

在多个冗余包之间引入延迟（时间可配）来对抗突发性的丢包，避开中间路由器因为瞬时buffer长度过长而连续丢掉所有副本。

模拟一定的延迟抖动（时间可配），这样上层应用计算出来的RTT方差会更大，以等待后续冗余包的到达，不至于发生在冗余包到达之前就触发重传的尴尬。

输出UDP收发情况报告，可以看出丢包率。

模拟丢包，模拟延迟，模拟jitter。便于通过实验找出应用卡顿的原因。

client支持多个udp连接，server也支持多个client

#### 关键词

UDP加速器、双边UDP加速、全流量加速、开源加速器、游戏加速、网游加速器

# 简明操作说明

### 环境要求
Linux主机，可以是桌面版，可以是android手机/平板，可以是openwrt路由器，也可以是树莓派。Release中提供了`amd64`、`x86`、`arm`、`mips_be`、`mips_le`的预编译binary.

对于windows和mac用户，在虚拟机中可以稳定使用（speeder跑在Linux里，其他应用照常跑在window里，桥接模式测试可用）。可以使用[这个](https://github.com/wangyu-/udp2raw-tunnel/releases/download/20171108.0/lede-17.01.2-x86_virtual_machine_image.zip)虚拟机镜像，大小只有7.5mb，免去在虚拟机里装系统的麻烦；虚拟机自带ssh server，可以scp拷贝文件，可以ssh进去，可以复制粘贴，root密码123456。

android版需要通过terminal运行。

##### 注意
在使用虚拟机时，建议手动指定桥接到哪个网卡，不要设置成自动。否则可能会桥接到错误的网卡。

### 安装
下载编译好的二进制文件，解压到本地和服务器的任意目录。

https://github.com/wangyu-/UDPspeeder/releases

### 运行
假设你有一个server，ip为44.55.66.77，有一个服务监听在udp 7777端口。 假设你需要加速本地到44.55.66.77:7777的流量。
```
在server端运行:
./speederv2 -s -l0.0.0.0:4096 -r127.0.0.1:7777  -f20:10 -k "passwd" --mode 0

在client端运行:
./speederv2 -c -l0.0.0.0:3333 -r44.55.66.77:4096 -f20:10 -k "passwd" --mode 0
```

现在client和server之间建立起了tunnel。想要连接44.55.66.77:7777，只需要连接 127.0.0.1:3333。来回的所有的udp流量会被加速。

##### 备注

`-f20:10`表示对每20个原始数据发送10个冗余包。`-f20:10` 和`-f 20:10`都是可以的，空格可以省略，对于所有的单字节option都是如此。对于双字节option，例如后面会提到的`--mode 0`，空格不可以省略。

`-k` 指定一个字符串，开启简单的异或加密

推荐使用`--mode 0`选项，否则你可能需要考虑MTU问题。

这里推荐的参数是给日常/非游戏情况下使用的；玩游戏请用 [使用经验](https://github.com/wangyu-/UDPspeeder/wiki/使用经验) 里推荐的参数。

##### 提示

对于某些运营商，UDPspeeder跟udp2raw配合可以达到更好的速度，udp2raw负责把UDP伪装成TCP，来绕过运营商的UDP限速。

udp2raw的repo:

https://github.com/wangyu-/udp2raw-tunnel

# 进阶操作说明

### 命令选项
```
UDPspeeder V2
git version: 3e248b414c    build date: Aug  5 2018 21:59:52
repository: https://github.com/wangyu-/UDPspeeder

usage:
    run as client: ./this_program -c -l local_listen_ip:local_port -r server_ip:server_port  [options]
    run as client: ./this_program -c -l local_listen_ip:local_port --server-address ip [--server-address ip ...]
                   --server-port port|from-to [--server-port port|from-to ...]  [options]
    run as server: ./this_program -s -l server_listen_ip:server_port -r remote_ip:remote_port  [options]

common options, must be same on both sides:
    -k,--key              <string>        key to obscure the packets, 32 random hex digits are recommended.
                                          this is no strong encryption. without it, anyone can read the packets
main options:
    -f,--fec              x:y             forward error correction, send y redundant packets for every x packets
    --timeout             <number>        how long could a packet be held in queue before doing fec, unit: ms, default: 8ms
    --report              <number>        turn on send/recv report, and set a period for reporting, unit: s
    --server-address      <ip>            client only. IPv4/IPv6 address of the server, no port, no brackets.
                                          can be given multiple times. must be used with --server-port.
    --server-port         <port|from-to>  client only. UDP port or inclusive range (e.g. 5000-5099) of the server.
                                          can be given multiple times. must be used with --server-address.
                                          connections go to random address x port combinations;
                                          when both options are given, -r is optional and ignored.
    --connections         <number>        client only. number of parallel connections to the server, 1-16, default: 1.
                                          the packets of each fec group are spread over all of them.
    --conn-lifetime       <min>[-<max>]   client only. replace each connection after a random time in this range,
                                          unit: s, at least 5, e.g. 30-60. the new one has a new source port and a new
                                          destination. default: no limit, connections are replaced only if they fail.
advanced options:
    --probe-wait          <min>[-<max>]   client only. check a connection if data was sent on it and nothing confirmed that it
                                          works for a random time in this range, unit: s, 1-60, default: 3-7.
    --probe-interval      <number>        client only. time between two probes of a check, unit: ms, 100-5000, default: 500.
    --probe-count         <number>        client only. a connection has failed after this many probes without an answer,
                                          1-20, default: 5.
    --confirm-window      <number>        server only. tell the client that a connection works if something was received on it
                                          within this time, unit: s, 1-60, default: 3.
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
developer options:
    --fifo                <string>        use a fifo(named pipe) for sending commands to the running program, so that you
                                          can change fec encode parameters dynamically, check readme.md in repository for
                                          supported commands.
    --mgmt-sock           <path>          open a management socket (Linux only) for speederctl, to show the status
                                          of a client or server, and list and disconnect clients at runtime.
                                          The socket is created with mode 0600.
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
### 包发送选项，两端设置可以不同。 只影响本地包发送。
##### `-f` 选项
设置fec参数，影响数据的冗余度。
##### `--timeout` 选项
指定fec编码器在编码时候最多可以引入多大的延迟。越高fec越有效率，调低可以降低延迟，但是会牺牲效率。
#####  `--mode` 选项 和 `--mtu`选项

简单来说`--mode 0`更省流量，没有mtu问题；`--mode 1`可以稍微降低一点延迟，需要考虑mtu；另外还有个`--mode 0 -q1`模式，多倍发包专用，没有延迟，也没有mtu问题，适合游戏，但是最耗流量。

具体见，https://github.com/wangyu-/UDPspeeder/wiki/mode和mtu选项

对于新手，建议不要纠结这些参数的具体含义，就用我在`使用经验`里推荐的设置，不要乱改参数，尤其是不要改`--mtu`。

##### `--report`  选项
数据发送和接受报告。开启后可以根据此数据推测出包速和丢包率等特征。`--report 10`表示每10秒生成一次报告。

##### `-i` 选项
指定一个时间窗口，长度为n毫秒。同一个fec分组的数据在发送时候会被均匀分散到这n毫秒中，可以对抗突发性的丢包，默认值是0(也就是不开启此功能)。 这个功能很有用，在推荐的参数效果不理想时可以尝试打开，比如用`-i 10`、`-i 20`。这个选项的跟通信原理上常说的`交错fec` `交织fec`的原理是差不多的。

##### `-j` 选项
为原始数据的发送，增加一个延迟抖动值。这样上层应用计算出来的RTT方差会更大，以等待后续冗余包的到达，不至于发生在冗余包到达之前就触发重传的尴尬。配合-t选项使用。正常情况下跨国网络本身的延迟抖动就很大，可以不用设-j。这个功能也需要时钟，默认关掉了，不过一般情况应该不需要这个功能。

-j选项不但可以模拟延迟抖动，也可以模拟延迟。

##### `--random-drop` 选项
随机丢包。模拟高丢包的网络环境时使用。 `--random-drop`和`-j`选项一起用，可以模拟高延迟（或者高延迟抖动）高丢包的网络，可用于测试FEC参数在各种网络环境下的表现。

##### `-q` 选项
仅对mode 0模式有用。设置fec编码器的最大队列长度。 比如`-q5`的意思是，在编码器积攒了5个数据包后，就立即发送。合理使用可以改善延迟。在下文的`使用经验`里有提到用`--mode 0 -q1` 来多倍发包。 

`-q`和 `--timeout`的作用类似。`-q`决定fec编码器积攒了多少个数据包之后，立即发送。`--timeout`决定编码器收到第一个数据包以后，最多延迟多少毫秒后发送。

默认值是200，也就是尽可能多得积攒数据。 

建议不要自己调整这个参数，除非是用我在`使用经验`里推荐给你的形式。

#### 端口跳跃和多连接并行
客户端可以同时使用多条 UDP 连接，并且每条连接用满一段随机时间后，换成一条源端口和目的端口都不同的新连接：
```bash
# 服务端：监听 100 个端口，防火墙要全部放行
./speederv2 -s --listen-address 203.0.113.5 --listen-port 5000-5099 -r 127.0.0.1:7777 -f20:10 -k "passwd"

# 客户端：4 条连接，每条用 30-60 秒后更换
./speederv2 -c -l 127.0.0.1:3333 --server-address 203.0.113.5 --server-port 5000-5099 \
            --connections 4 --conn-lifetime 30-60 -f20:10 -k "passwd"
```
- 每个 FEC 分组的包平均分到所有连接上，两个方向都是如此。这样可以避开针对单条连接的限速，单条连接上的连续丢包也只影响每个分组里的少数几个包。
- 新连接测试通过后才替换旧连接，所以更换时不丢包，被封的端口会自动跳过。服务端后面的服务看到的源端口始终不变，WireGuard 感觉不到更换。
- 连接失效后也会被更换，最长 12.5 秒发现。不使用这些选项、只用 `-r` 时同样有效。只有在一条连接上发了数据、却没有得到它正常的确认时，客户端才会探测，所以双向有数据时服务端不需要回应探测。最长时间 = 服务端的 `--confirm-window` + `--probe-wait` 的最大值 + `--probe-count` x `--probe-interval`。
- 如果所有连接都失效，新连接不经测试直接启用。
- 推荐 4 条连接、`--conn-lifetime 30-60`，并使用 `--mode 0`。N 条连接中断掉一条时，y 不小于 (x+y)/N（向上取整）才能靠 FEC 全部恢复，`-f20:10` 至少需要 3 条连接。参数不够时客户端启动时会有警告。
- 对按 IP 限速的情况没有帮助；所有连接经过的同一条线路同时丢包时也没有帮助。

##### 升级
每个包新增 18 字节的包头，里面有随机的客户端 ID，服务端靠它在任何端口上认出同一个客户端。**客户端和服务端必须一起升级**，新旧版本不能互通。原来的命令行可以继续用，只是去掉了 `--disable-obscure` 和 `--disable-checksum`。如果使用 `--mode 1`，并且线路 MTU 是 1500，隧道里的 WireGuard 接口的 MTU 最大设为 1371（IPv4）。

每条连接使用单独密钥的版本也是如此，不能和之前的版本互通。包长没有变化。

每条连接都有自己的异或密钥，由 `-k` 算出；包头在每个包里的掩码都不同。这只用来隐藏协议特征，不是加密：了解这个程序并且能抓到包的人，仍有可能算出某条连接的密钥并伪造它的包。`-k` 应当用随机值，例如 `openssl rand -hex 16` 的输出。隧道里应当使用 WireGuard 这类自带加密的协议。

#### `--fifo` option
用fifo(命名管道)向运行中的程序发送command。例如`--fifo fifo.file`，可用的command有：
```
echo fec 19:9 > fifo.file
echo mtu 1100 > fifo.file
echo timeout 5 > fifo.file
echo queue-len 100 > fifo.file
echo mode 0 > fifo.file
```
可以动态改变fec编码器参数。可以从程序的log里看到command是否发送成功。

#### 客户端管理：`--mgmt-sock` 和 `speederctl`
在 Linux 上，`--mgmt-sock <path>` 会打开一个本地管理 socket。`speederctl` 和 `speederv2` 一起编译，通过这个 socket 在运行中查看服务端或客户端的状态和已连接的客户端，或者断开某个客户端：
```
./speederv2 -s -l0.0.0.0:4096 -r127.0.0.1:7777 -k "passwd" --mgmt-sock /run/speederv2.sock

./speederctl -S /run/speederv2.sock ping                         # 检查 socket 是否可用
./speederctl -S /run/speederv2.sock status                       # 版本、运行时间、每个监听地址的流量
./speederctl -S /run/speederv2.sock client list                  # 列出所有客户端
./speederctl -S /run/speederv2.sock client show 9f3c0a1be27d5846     # 按 ID 查看一个客户端和它的连接
./speederctl -S /run/speederv2.sock client kill 203.0.113.7:51820    # 也可以用当前地址
./speederctl -S /run/speederv2.sock conns list                   # 列出所有客户端的全部连接
./speederctl -S /run/speederv2.sock conns kill 9f3c0a1be27d5846:1   # 结束其中一条连接
./speederctl -S /run/speederv2.sock --json client list           # 输出 JSON，供脚本和监控使用
./speederctl --version                                           # speederctl 自己的版本
```
`client list` 的输出示例：
```
ID                ADDRESS      CONNS  FIRST SEEN  LAST RECV  SESSIONS  RX PKT   RX BYTES  TX PKT   TX BYTES
9f3c0a1be27d5846  203.0.113.7  4/4    2h13m       0.2s       1         1203345  1.1G      1180022  980M
51d2e07c3b98a6f4  192.0.2.44   0/1    1d03h       37m12s     1         3402117  2.9G      3519004  3.4G
2 clients (max 200)
```
- `ID` 在客户端重启之前保持不变。`client show` 和 `client kill` 可以用 ID，也可以用这个客户端任意一条连接的当前地址，写法和显示的完全一样，IPv6 地址带 `[...]`。`ADDRESS` 是最近一个包的来源 IP，后面的 `(+1)` 表示在用的连接还来自另外 1 个 IP。每条连接的端口和监听地址都不同，用 `client show` 查看。
- `CONNS` 是在用的和已知的连接数。`client show` 里每条连接一行，`stale` 表示 15 秒没有从它收到包。`KEY` 是这条连接的密钥编号，和客户端显示的一致。`REPORTS` 是服务端告诉客户端的连接状态：`ok`，或者 `no recv`，即 `--confirm-window` 时间内没有收到过包；没有流量时显示 `no recv` 是正常的。
- `LAST RECV` 是距离收到**客户端**上一个包的时间，`-r` 目标发来的包不算。客户端断掉以后，只要目标服务还在往回发包，它的 session 就一直显得活跃，空闲超时清不掉它；`LAST RECV` 很大就说明是这样的死连接。
- RX、TX 都是从服务端看：RX 是从客户端收到的，TX 是发给客户端的。统计的是原始包；`client show` 和 JSON 输出里还有线路上实际收发的 FEC 包数。
- `client kill` 立即释放这个客户端的 FEC 状态、session 和 socket，用来清理死连接。它不会封禁客户端，客户端如果继续发包，会用同一个 ID 重新接入。
- `conns kill` 只结束一条连接：服务端静默丢弃它的包，直到客户端发现并换一条新连接，默认最长 9.5 秒。有多条连接时靠 FEC 补上丢的包，只有一条连接时会中断这么久。连接用 `<客户端 ID>:<slot>` 指定，就是 `conns list` 的第一列；结束的是当时在这个 slot 里的连接。
- socket 的权限是 0600，只有运行 `speederv2` 的用户能用。程序退出时会删除它；程序崩溃留下的旧 socket 会在下次启动时被替换。
- 只支持 Linux。`client` 和 `conns` 命令只能在服务端用。
- `speederctl` 的退出码：0 成功，1 服务端拒绝了命令，2 连接不上，3 用法错误或超时。详见 `speederctl -h`。

`status` 的输出示例：
```
version         a522d4d6f1
started         2026-12-06 09:14:02 +0800
uptime          2d05h
clients         3 (max 200)
confirm window  3s

LISTEN               RX PKT   RX BYTES  RX FEC PKT  RX FEC BYTES  TX PKT   TX BYTES  TX FEC PKT  TX FEC BYTES  DROP   FEC LATE  FEC DROP
192.168.0.1:4096     1208866  1.1G      1405230     1.3G          1185432  982M      1380119     1.1G          12     452110    31
192.168.0.1:5000     3402117  2.9G      3980021     3.6G          3519004  3.4G      4102230     4.1G          0      1120387   20457
192.168.0.1:5001     0        0B        0           0B            0        0B        0           0B            0      0         0
TOTAL                4610983  4.0G      5385251     4.9G          4704436  4.3G      5482349     5.2G          12     1572497   20488

ctl version a522d4d6f1
```
- 每个监听地址（IP:端口）一行，顺序和启动时一致。计数从服务端启动开始累计，客户端被移除后也不会清零，这一点和 `client list` 不同。
- `version` 是服务端的 git commit，`ctl version` 是 `speederctl` 的，两者可能不同。
- `DROP`：接收时丢弃的包：超过最大包长、没通过 key/校验检查（`-k` 不对或垃圾包），客户端数已满时新客户端发来的包、重复收到的包，不认识的 ID 发来的包，或者已被 `conns kill` 结束的连接发来的包。
- `FEC LATE`：所在 FEC 分组已经解码完成后才到达的冗余包。开启 FEC 时这是正常现象，冗余越多越大。
- `FEC DROP`：FEC 解码器丢弃的其它包：防重放窗口内的重放包、重复包、FEC 头格式错误的包，以及无法解码或没收齐的分组里的包。这个值持续增长说明有问题，例如丢包超过了冗余能覆盖的程度。
- `--json status` 在 `drop` 和 `fec_drop` 下分别给出每种原因，数值都是原始数字，方便脚本处理。

在客户端上，`status` 显示它的每条连接：
```
version   1a2b3c4d5e
started   2026-12-31 09:14:02 +0800
uptime    2h13m
id        9f3c0a1be27d5846
pool      3 connections, lifetime 30-60s
probing   wait 3-7s, interval 500ms, count 5
replaced  214 (time 211, failed 3)
avoided   198.51.100.5:5003 (4m12s left)

SLOT  KEY  STATE     SOURCE PORT  DESTINATION        AGE  LIFETIME  LEFT  REPLACED  LAST RECV  CONFIRMED  PROBE  TX FEC PKT  TX FEC BYTES  RX FEC PKT  RX FEC BYTES
0     215  in use    41822        198.51.100.5:5012  12s  43s       31s   time      0.1s       0.1s       -      3024        3.7M          2986        3.7M
1     213  in use    53907        198.51.100.5:5077  40s  48s       8.0s  failed    0.1s       8.2s       2/5    10071       12M           9957        12M
2     216  in use    60114        198.51.100.5:5021  4s   53s       49s   time      0.1s       0.1s       -      1002        1.2M          991         1.2M
2     212  draining  38250        198.51.100.5:5064  51s  47s       -     time      3.8s       4.0s       -      12820       16M           12702       16M
```
- `AGE` 是连接已经用了多久，`LIFETIME` 是分配给它的随机寿命，`LEFT` 是离更换还有多久，`-` 表示没有限制。隧道空闲时不更换连接，所以 `LEFT` 可能停在 0。
- `REPLACED` 是这个位置上一条连接结束的原因：`time`（到期）或 `failed`（失效）。`draining` 是已被替换、还会继续接收 10 秒的旧连接。
- `KEY` 是连接的密钥编号，和服务端 `client show` 里的一致。密钥本身不会显示。
- `CONFIRMED` 是距离上次确认双向都正常有多久，`PROBE` 是正在进行的探测里没有得到回应的次数。上面的例子里，1 号连接还能收到包，但服务端似乎收不到它发的包。隧道空闲时 `CONFIRMED` 会一直变大，这是正常的。
- `avoided` 列出没有回应的服务端地址，5 分钟后会再次尝试。

### 以下设置两端必须相同。 

##### `-k`选项
指定一个字符串，server/client间所有收发的包都会用由它算出的密钥异或，每条连接的密钥不同，改变协议特征，防止UDPspeeder的协议被运营商针对。

# 推荐参数

https://github.com/wangyu-/UDPspeeder/wiki/推荐设置

# 使用经验

https://github.com/wangyu-/UDPspeeder/wiki/使用经验

# 编译教程
暂时先参考udp2raw的这篇教程，几乎一样的过程。

https://github.com/wangyu-/udp2raw-tunnel/blob/master/doc/build_guide.zh-cn.md

# wiki

更多内容请看 wiki:

https://github.com/wangyu-/UDPspeeder/wiki

