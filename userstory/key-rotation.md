# User Story: Time-Based Rotation of the XOR Key

Status: design draft for review, not implemented. Builds on `client-session.md`.

## 1. User Story

As an administrator running UDPspeeder2 with WireGuard inside,

I want both ends to change the XOR key regularly, calculated from the shared `-k` and the current time,

So that the obfuscation does not use the same key forever, without negotiation, extra packets or a new packet format.

## 2. Background

Today `-k` is applied to every packet as it is, for as long as it is configured. XOR is weak by design (`client-session.md`, section 6): someone who knows the packet format can compute the key from captured packets, and it then opens all earlier and later traffic of the tunnel's outer layer.

With rotation, both ends derive a key per time slot, like TOTP derives codes.

| | Effect of rotation |
|---|---|
| A key computed from captured packets | Works only for its time slot. `-k` itself and other keys cannot be derived from it |
| Constant relations between the bytes of a client's packets, caused by the fixed key and client ID | Last for one time slot instead of forever |
| Recorded packets after a server restart | Rejected once their slot is over. Today a restarted server accepts them |
| An observer who does not know the packet format | No visible difference: the random IV already makes every packet look random |
| An observer who computes the key of every slot again | Not stopped. They can still read the header and forge packets |

This is obfuscation, not security. Confidentiality and authentication are left to WireGuard.

### Scope

In scope: key derivation, an option for the period, handling of clock differences, `speederctl` output.

Out of scope: authenticated encryption, forward secrecy, keys per client, setting the clock or measuring time over the tunnel.

### Terms

| Term | Meaning |
|---|---|
| Master key | The string given with `-k` |
| Period | Length of a time slot in seconds, T |
| Time slot | Unix time divided by T, rounded down. Not to be confused with the slots of the connection pool |
| Slot key | The 32-byte XOR key of one time slot |

## 3. Workflow

### 3.1 Option

```text
--key-rotate <seconds>    Change the XOR key every <seconds>, 60-86400. Must be the same on both sides. Default: 0, off.
```

- Recommended: 600.
- Off by default, because rotation makes the tunnel depend on both clocks. Without the option, packets are exactly as in `client-session.md`.
- Both ends need the same value. Turning it on or off, or changing the value, has to happen on the server and all its clients at the same time.
- Rejected without `-k` and together with `--disable-xor`.
- `-k` should be random, for example 32 hex digits. A short password can be guessed offline from one slot key.

### 3.2 Slot Key

```text
slot number = floor(Unix time / T)
slot key    = HMAC-SHA256(master key, "udpspeeder-xor" || slot number as 8 bytes, big endian)
```

All 32 bytes are used. The packet format, its size and the header do not change.

### 3.3 Sending and Receiving

- A packet is encoded with the key of the sender's time slot at the moment it is sent. This is also right for packets delayed by `-j` or `-i`.
- The receiver accepts the keys of its current, previous and next slot. The CRC32 shows which one is right. A packet that fits none is dropped as `drop.invalid`, as with a wrong key today.
- No packet is lost at a change of slot, whatever the order of arrival.
- Replacing connections and changing keys are independent.

### 3.4 Clock Differences

The clocks may differ by up to one period, less the network delay: with T = 600, almost 10 minutes. Time zones do not matter. A larger difference stops the tunnel completely, in both directions, until the clocks are right. No restart is needed then.

Rules for operation, also for the documentation:

- Both ends need NTP or another time source, and it must not depend on the tunnel. Otherwise a device with a wrong clock can never correct it.
- Devices without a battery-backed clock, such as many routers, start with a wrong time. The tunnel comes up after their first time synchronization.

There is no automatic fallback to the fixed key, and no packet carries a time slot in clear. The first would bring back the fixed key whenever somebody blocks packets, the second would add a visible pattern.

### 3.5 Diagnosis

The server's drop counter alone cannot tell a wrong clock from a wrong key. Therefore:

- **While the tunnel works:** when the peer changes to a new slot, the receiver compares its own clock with the start of that slot. This gives the clock difference to about the time between two packets plus the network delay, once per period, without extra data. If it exceeds a quarter of T, a warning is logged.
- **When it does not work:** at most once every 10 seconds, a packet that fits no accepted key is also tried with the 100 slots before and after. If one fits, the clock difference is known. The packet is still dropped. With T = 600 this covers about 16 hours each way, enough for a clock that was set to local time instead of UTC. A clock that is off by years is not recognized.
- **On the client:** if the server's clock differs too much, or its own does, the client receives nothing it could check, because the server drops its packets. Its warning about unanswered connections then mentions the clock.

`speederctl` output:

| Command | Addition |
|---|---|
| `status`, both ends | The system time in UTC, the period, and the time until the next change. On the client also the clock difference to the server |
| `status`, server | The last packet recognized as sent with a wrong clock: its source, the difference, and how long ago |
| `client show` | The client's clock difference |

```text
time          2026-12-31 06:10:42 UTC
key rotation  every 600s, next in 9m18s
wrong clock   203.0.113.7:41822 is 3h02m behind (4.0s ago)
```

JSON gives `time`, `key_rotation` with `period_ms` and `next_ms`, `clock_diff_ms` and `wrong_clock`; `null` where nothing is known. A positive difference means that the peer's clock is ahead. The lines are left out when rotation is off. Keys are never shown.

## 4. Implementation Guide

| Finding | Where | Consequence |
|---|---|---|
| The key is a string that ends at the first zero byte | `encrypt_0()`, `decrypt_0()` in `packet.cpp` | A slot key can contain zero bytes, about 12% of them do. Pass the length, or the key is cut short, or even empty |
| `de_cook()` decodes in place | `packet.cpp` | A failed attempt destroys the packet. Keep a copy for the other attempts |
| Only `do_cook()` and `de_cook()` use the key, both called right when a packet is sent or received | `my_send()`, `local_listen_cb()`, `remote_cb()` | The change stays in one place. `de_cook()` has to report which slot matched |
| `get_current_time()` is monotonic | `common.cpp` | Use the system time (`time()`) for the slot, at every packet, so that a corrected clock takes effect at once |
| There is no hash function in the project | - | Add a small SHA-256 and HMAC without a new library, checked with the test vectors of RFC 4231 |

Cost, measured on the development machine for a 1341-byte packet: 1.9 µs per attempt, including the CRC, and 0.01 µs for the copy.

- Normal packets fit at the first attempt, if the current slot's key is tried first. With a constant clock difference, the key that fitted last is tried first.
- Garbage and wrong keys cost three attempts instead of one. A flood of such packets costs up to three times the CPU of today.
- The search in section 3.5 takes about 200 attempts, less than 0.5 ms, once in 10 seconds.
- Keys are calculated only when the slot changes. Keep the three accepted ones.
- Three attempts triple the chance that a random packet passes the CRC32, to about 1 in 1.4 billion. The header check follows.

Calculate the slot from a time passed as a parameter, so that unit tests can cover changes and clock differences.

## 5. Relation to Other User Stories

- `client-session.md`: its limits in section 6 stay, but a computed key no longer works after its slot.
- `speederctl-connections.md`: `status` and `client show` gain the fields of section 3.5.

## 6. Decisions

- Rotation is only for obfuscation; strict encryption is left to WireGuard (decided on 2026-12-31).

Proposed with this design: option name and range, off by default, recommended period of 600 seconds, tolerance of one period.

## 7. Acceptance Criteria

- [ ] Without `--key-rotate`, packets are compatible with a version that does not have the option.
- [ ] With it, traffic runs over at least 10 key changes without loss, in both directions, also with `-j` and with 4 connections being replaced.
- [ ] A packet captured in one slot is rejected by a restarted server two slots later.
- [ ] With clocks up to 90% of a period apart, in either direction, no packet is lost.
- [ ] With clocks further apart, the server drops the packets, logs the clock difference, and `speederctl status` shows it. After correcting the clock, traffic resumes without a restart.
- [ ] Different periods, or the option on only one end, do not crash either end and are counted as `drop.invalid`.
- [ ] Slot keys with zero bytes work, including one that starts with a zero byte.
- [ ] HMAC-SHA256 passes the RFC 4231 test vectors.
- [ ] CPU use at the same packet rate is not noticeably higher than without rotation.
- [ ] Invalid values, a missing `-k`, and `--disable-xor` are rejected with a clear error.
- [ ] `-h`, `README.md` and `doc/README.zh-cn.md` describe the option and the rules for clocks.
