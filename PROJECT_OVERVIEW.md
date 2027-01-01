# UDPspeeder Project Overview

## Purpose

UDPspeeder is a C++11 UDP tunnel that uses Reed-Solomon Forward Error Correction (FEC) to reduce packet loss on high-latency or lossy network links. It can improve UDP traffic directly or be combined with a UDP-based VPN to improve UDP, TCP, ICMP, and other tunneled traffic.

## Project Structure

- `main.cpp` - application entry point, signal handlers, initialization, argument processing, and client/server loop selection.
- `misc.cpp` / `misc.h` - command-line parsing and shared FEC-to-network and network-to-FEC transformations.
- `tunnel_client.cpp` - client-side UDP listener and remote-tunnel socket event loop.
- `tunnel_server.cpp` - server-side listening loop and per-client connection management.
- `fec_manager.cpp` / `fec_manager.h` - FEC queueing, grouping, encoding, decoding, replay filtering, and dynamic parameter handling.
- `lib/fec.cpp` / `lib/fec.h` - low-level Vandermonde Reed-Solomon FEC implementation.
- `lib/rs.cpp` / `lib/rs.h` - Reed-Solomon support implementation.
- `packet.cpp` / `packet.h` - packet header, checksum, obscuring, and conversation ID handling.
- `packet_key.cpp` / `packet_key.h` - SipHash, and the keys and header masks calculated from `-k`.
- `connection.cpp` / `connection.h` - client/server connection and UDP conversation tracking.
- `delay_manager.cpp` / `delay_manager.h` - delayed packet sending.
- `fd_manager.cpp` / `fd_manager.h` - socket and file descriptor tracking.
- `my_ev.cpp` / `my_ev.h` - libev integration and event-loop support.
- `common.cpp` / `common.h` - addresses, sockets, time, and shared constants.
- `crc32/Crc32.cpp` - CRC32 checksum support.
- `libev/` - bundled libev event library sources.
- `makefile` - native and cross-platform build targets.
- `CMakeLists.txt` - experimental CMake configuration primarily for `compile_commands.json` generation.
- `README.md` - usage, options, efficacy, and integration documentation.
- `doc/` - Chinese documentation and OpenVPN integration guidance.

## Execution Model

The executable supports client and server modes:

```text
speederv2 -c -l <local_address>:<local_port> -r <server_address>:<server_port> [options]
speederv2 -s -l <server_address>:<server_port> -r <remote_address>:<remote_port> [options]
```

At startup, `main()` initializes Windows sockets where needed, creates the libev loop, installs signal handlers, processes command-line options, and starts either:

- `tunnel_client_event_loop()` for client mode
- `tunnel_server_event_loop()` for server mode

### Client mode

The client listens for local UDP packets and maintains one `conn_info_t` object. It sends each packet through the FEC encoder and forwarder, then receives encoded tunnel packets from the remote endpoint, decodes them, and forwards recovered packets to the original local UDP address.

### Server mode

The server listens on the public tunnel address and creates a separate connection context for each detected client address. Each context contains FEC encoder/decoder state and conversation tracking. The server forwards recovered packets to the configured remote UDP service and returns packets from that service through FEC back to the client.

## Packet and FEC Flow

1. A UDP packet arrives at the local listener.
2. The packet is assigned a conversation ID and wrapped with protocol metadata.
3. The FEC manager queues packets according to the configured timeout or queue length.
4. Reed-Solomon redundant packets are generated.
5. Packet sequencing, obscuring, optional XOR encryption, and checksum processing are applied.
6. The packet is sent through a UDP socket, optionally after simulated jitter or interval delay.
7. The receiving side validates the packet and removes its protocol wrapping.
8. The FEC decoder reconstructs missing packets and delivers recovered original payloads.

The implementation supports two FEC modes:

- Mode 0: groups packets into blobs and splits content more conservatively around MTU limits.
- Mode 1: carries packets individually and checks MTU limits without splitting packets.

## Key Configuration

Important shared options include:

- `-k, --key` - XOR encryption key.
- `-f, --fec` - FEC ratio or fine-grained `x:y` profiles.
- `--timeout` - FEC queue timeout in milliseconds.
- `-q, --queue-len` - FEC queue length for mode 0.
- `--mode` - FEC mode, `0` or `1`.
- `--mtu` - packet size limit.
- `-j, --jitter` - simulated packet jitter.
- `-i, --interval` - scatter FEC packets across an interval.
- `--report` - periodic send/receive statistics interval.
- `--fifo` - named-pipe interface for dynamic FEC parameter updates.
- `--random-drop` - simulated packet-loss percentage.
- `--disable-fec` - disable FEC and operate as a normal UDP tunnel.
- `--sock-buf` - UDP socket buffer size.

Dynamic FIFO commands documented by the project include:

```text
fec 19:9
mtu 1100
timeout 5
queue-len 100
mode 0
```

## Build

The recommended native build is through the Makefile:

```bash
make
```

This invokes `g++` and creates `speederv2`. The Makefile also contains targets for:

- `debug` and `fast`
- Windows/MinGW
- macOS
- FreeBSD
- ARM, ARM64, MIPS, x86, and AMD64 cross-compilation
- Release archive creation

The CMake file defines `speederv2` as a C++11 executable and is marked experimental; the project documentation recommends using the Makefile instead.

## Platform Support

The code is primarily targeted at Linux and Linux-based routers, devices, and Android environments. The Makefile and README also describe Windows, macOS, FreeBSD, OpenWrt, Raspberry Pi, and cross-compiled use cases.

## Repository State Observed

- Branch: `branch_libev`
- Worktree: clean
- Latest observed commit: `580add4 Merge branch 'wangyu-:branch_libev' into branch_libev`
