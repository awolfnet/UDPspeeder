# UDPspeeder 连接模型分析

本文基于当前代码（`tunnel_client.cpp`、`tunnel_server.cpp`、`connection.h`、`common.h`），整理 UDPspeeder 在客户端、服务端之间如何建立和管理连接与会话，以及这些机制对 `userstory/p2p-policy-based-ip-tunnel.md` 中 TUN 隧道需求的影响。

## 1. 总体结构

```
应用A ─┐                                                     ┌─ socket#1 ─► 目标服务(-r)
应用B ─┼─► 客户端(-l) ══ 1 个 UDP socket（隧道）══► 服务端(-l) ─┼─ socket#2 ─► 目标服务(-r)
应用C ─┘   按来源地址分配 conv                  按 conv 建 socket └─ socket#3 ─► 目标服务(-r)
```

涉及三个层级的概念：

| 层级 | 代码中的对象 | 标识方式 | 所在位置 |
|---|---|---|---|
| 客户端实例（连接） | `conn_info_t`，由服务端的 `conn_manager_t` 管理 | 客户端的来源 IP:端口 | 服务端 |
| 会话 | conv，由 `conv_manager_t` 管理 | 32 位 conv ID | 客户端与服务端各一份映射 |
| 隧道 socket | `conn_info.remote_fd64` | — | 客户端，只有 1 个 |

## 2. 服务端：支持多个客户端

服务端可以同时接受多个客户端，各客户端之间互相隔离。

处理流程（`tunnel_server.cpp:122-255`，`local_listen_cb`）：

1. 所有客户端共用同一个监听 socket（`-l`）。
2. 收到包后先调用 `de_cook()` 做校验和检查与 XOR 解密，失败就丢弃。
3. 按包的来源 IP:端口查 `conn_manager`：不存在就新建一个 `conn_info_t`，日志输出 `new connection from ...`。
4. 每个 `conn_info_t` 独立拥有：
   - FEC 编码器、解码器（`fec_encode_manager`、`fec_decode_manager`）
   - 防重放窗口
   - 定时器与统计（`stat`）
   - `conv_manager`（conv 与连到目标服务的 socket 之间的映射）
5. 回程方向：`remote_cb` 通过 fd 找到所属的 `conn_info_t`，再按 `conn_info.addr` 发回对应的客户端。

### 写死的限制（`common.h`）

| 常量 | 值 | 含义 |
|---|---|---|
| `max_conn_num` | 200 | 服务端最多同时有 200 个客户端，超出的新客户端被丢弃 |
| `max_conv_num` | 10000 | 每个客户端最多 10000 个 conv |
| `conv_timeout` | 180 秒 | conv 空闲超过这个时间就被回收 |
| `server_conn_timeout` | 200 秒 | 客户端连接空闲超过这个时间就被清理（`conv_timeout + 20000` 毫秒） |

清理由 `conn_manager_t::clear_inactive()`（`connection.cpp:80`）分批进行，每次只清一部分，以免造成延迟抖动。

## 3. conv：隧道内的 UDP 会话

conv（conversation）表示：**在客户端这一侧，一个本地来源地址（IP:端口）对应一个 conv。**

### 客户端：分配 conv

代码在 `tunnel_client.cpp:64-80`。

- 本机上任何程序往客户端的 `-l` 地址发 UDP 包，客户端都按包的来源地址查表：新地址分配新的 conv ID，已有地址沿用原来的 conv。
- 用 `put_conv()` 把 conv ID 加到数据前面，再交给 FEC 编码器。
- 回程包用 `get_conv()` 取出 conv，再按 conv 查回原来的来源地址，发回对应的应用。

### 服务端：每个 conv 一个 socket

代码在 `tunnel_server.cpp:203-238`。

- 遇到新的 conv，就调用 `new_connected_socket2()` 新建一个连到 `-r` 目标的 UDP socket。
- 目标服务因此看到多个不同的来源端口，和应用直接连过来时一样。
- 目标服务回包时，服务端根据收包的 socket 判断它属于哪个 conv。

### `max_conv_num = 10000` 的含义

- 一个客户端最多同时有 10000 个本地来源地址，超出的新地址被丢弃，日志输出 `max_conv_num exceed`。
- 服务端相应地最多为这个客户端开 10000 个 socket。最坏情况下是 200 × 10000 个 fd，实际上会先受限于系统的 fd 上限。
- 典型场景：
  - **UDPspeeder + OpenVPN/WireGuard 等 VPN**：VPN 客户端通常只用一个 UDP socket，整条隧道只有 1 个 conv。VPN 里面有多少 TCP/UDP 连接都和这个上限无关。
  - **直接加速多个 UDP 应用**：比如游戏、DNS 这类每次请求换来源端口的应用，才会产生大量 conv。

## 4. 客户端：所有会话复用一个隧道 socket

客户端后面的应用发起新会话时，客户端**不会新建 UDP 连接**，而是复用现有的隧道 socket。

- 连到服务端的 socket 只在 `tunnel_client_event_loop()` 启动时建一次（`tunnel_client.cpp:287-288`），之后不会新建或重建：

  ```cpp
  assert(new_connected_socket2(remote_fd, remote_addr, out_addr, out_interface) == 0);
  remote_fd64 = fd_manager.create(remote_fd);
  ```

- 新会话只会分配一个新的 conv ID，然后和其他会话一起进入**同一个** FEC 编码器，从**同一个** `remote_fd64` 发出。

由此带来的影响：

- 服务端看到的客户端来源始终是同一个 IP:端口，所以服务端上只有 1 个对应的 `conn_info_t`。`max_conn_num` 限制的是客户端机器或实例的数量，与应用数量无关。
- 所有会话共用一个 FEC 队列和一组参数（`-f`、`--timeout`、`-q`）。不同应用的包可能被编进同一个 FEC 组，互相帮着恢复丢包；但如果某个应用流量很大，也会影响其他会话的分组和延迟。

## 5. 需要注意的问题

1. **客户端身份就是来源 IP:端口。** 客户端如果因为 NAT 重绑定或漫游换了地址，服务端会把它当作一个新客户端，新建一套 FEC 状态与 conv 映射。旧状态要等 `server_conn_timeout`（200 秒）后才会被清理，期间原有 conv 对应的服务端 socket 也会失效，目标服务看到的来源端口会变化。
2. **没有真正的认证。** 所有客户端共用同一个 `-k` 密钥。只要包能通过 `de_cook()` 校验，就会被接受为一个新客户端，服务端无法限定"指定的那个客户端"。
3. **限制都是编译期常量。** `max_conn_num`、`max_conv_num` 和各个超时都无法通过命令行调整。

## 6. 对 TUN 点对点隧道需求的影响

对照 `userstory/p2p-policy-based-ip-tunnel.md`：

| 需求 | 现状 | 差距 |
|---|---|---|
| 只有两个对等端 | 服务端可接受最多 200 个客户端 | 需要限制为只有一个对端，或者只服务一个对端 |
| 客户端地址变化时，服务端更新地址（NAT 重绑定、漫游） | 地址变化会被当作新客户端，并新建状态 | 需要改为原地更新 `conn_info.addr`，并沿用原有的 FEC 状态 |
| 无状态，没有握手和心跳 | 当前也没有握手，但有 200 秒的连接超时清理 | 需要考虑是否取消超时清理，或者让清理后能透明地重建状态 |
| 从 TUN 设备收发 IP 包 | 只支持本地 UDP 监听，并按来源地址分配 conv | TUN 模式下没有"本地来源地址"，conv 机制基本用不上，可以用一个固定的 conv，或者绕开 conv 层 |
| 记录客户端地址的学习与变化 | 只记录 `new connection from ...` | 需要补充记录地址变化前后的旧值和新值 |

代码中还留着 TUN 模式的半成品，可以作为切入点：

- `common.h:161`：`working_mode_t { tunnel_mode, tun_dev_mode }`，但 `main()` 把模式写死成 `tunnel_mode`。
- `misc.cpp`：已经能解析 `--tun-dev`、`--tun-mtu`、`--persist-tun`、`--manual-set-tun`；`sub_net` 相关代码被注释掉了。
- `misc.cpp:890`：已经有 `tun_dev_mode` 下的参数检查分支。
- `main.cpp`：`#include "tun_dev.h"` 被注释掉了。
