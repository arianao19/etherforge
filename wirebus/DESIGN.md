# wirebus

English | [Bahasa Indonesia](DESIGN.id.md)

C11 prototype for UDP (IPv4 and IPv6) on a trusted LAN. The probe supports v1 RTT and v2 stream measurement with an adaptive jitter buffer, SACK, retransmission and XOR parity. `LOCAL_IP` and `PEER_IP` must be the same family; IPv6 link-local uses a zone (`fe80::1%en0`). The transport itself does not encrypt; `semfsd --sync-key` adds encryption + authentication on top of it.

## Running

From the module folder:

```sh
cd wirebus
make test
```

Loopback test in a single terminal.

```sh
./probe serve 127.0.0.1 127.0.0.1 &
pid=$!
sleep 1
./probe ping 127.0.0.1 127.0.0.1
wait "$pid"
```

For a LAN test (example: this host is 192.0.2.10, peer 192.0.2.5 reachable over SSH as `peer`), run this in the first terminal. The command copies the source code to a temporary directory on the peer, compiles it, then removes the copy when done.

```sh
COPYFILE_DISABLE=1 tar -cf - Makefile frame.h monotime.h probe.c test_frame.c transport.h transport.c test_transport.c |
ssh peer '
  set -e
  dir=$(mktemp -d)
  cd "$dir"
  cleanup() {
    for f in probe test_frame test_transport Makefile frame.h monotime.h probe.c test_frame.c transport.h transport.c test_transport.c; do
      if test -f "$f"; then unlink "$f"; fi
    done
    cd /
    rmdir "$dir"
  }
  trap cleanup EXIT
  tar -xf -
  make test
  ./probe serve 192.0.2.5 192.0.2.10
'
```

As soon as `ready` appears, run this in the second terminal within 15 seconds.

```sh
./probe ping 192.0.2.10 192.0.2.5
```

The argument order is always local IP then peer IP. The UDP server on 39471 only accepts packets from the given client address and port 39472. The server stops after 20 replies or 15 seconds. The client waits at most 300 ms per ACK, then pauses 100 ms. Exit code 0 means 20/20. Jitter is the mean absolute change in RTT between valid replies, measured with the client's monotonic clock. This sequential probe does not test throughput or reordering in a continuous stream.

## Probe v2 and load test

Run from the `wirebus` folder. `make test` builds the probe and runs the unit tests. `make test-probe` adds v1 and v2 loopback for all three patterns with seed 42, IPv6 loopback `::1` when available, and rejection of mixed-family addresses. These tests use UDP ports 39471 and 39472, so run them separately from the LAN test.

```sh
make test
make test-probe
```

The one-way CLI is `./probe v2 serve|ping LOCAL_IP PEER_IP clean|random|burst SECONDS SEED`. Start the receiver first, then start the sender within 15 seconds. Both sides must use the same pattern, duration (1-120 seconds) and seed (1-65535). These three values form the session ID. Avoid overlapping sessions on the same address pair.

```sh
# Peer terminal, after make test
./probe v2 serve 192.0.2.5 192.0.2.10 random 30 42
# This host's terminal
./probe v2 ping 192.0.2.10 192.0.2.5 random 30 42
```

### Three nodes at once

This host must be able to SSH to both peers (host keys already known). The script uses one SSH connection per peer, copies the sources to a temporary directory, runs `make test`, waits for all three receivers to be ready, and removes the copies when done. Addresses are given through the environment ("pi" and "bsd" are only node names):

```sh
MAC_IP=192.0.2.10 PI_IP=192.0.2.5 BSD_IP=192.0.2.3 sh mesh.sh 30 42
# SSH targets other than the IP: PI_SSH=user@host BSD_SSH=user@host
```

Each pattern runs three concurrent streams for 30 seconds: host → pi, pi → bsd, and bsd → host. Every node sends and receives. The sender targets 400 DATA/second × 1024 bytes = 3.2768 Mbit/s per stream before injection. XOR4, retry, the Wi-Fi profile and a 150 ms budget are active on all paths. The load comes from the competing streams. This test does not measure the maximum link capacity.

- `clean` sends all original DATA.
- `random` uses a 32-bit hash over seed and seq. Values below 3 modulo 100 are skipped.
- `burst` skips three consecutive DATA out of every 100. The first position in a block, numbered from one, is `2 + seed % 97`.

The sender withholds the original DATA after encoding, so XOR and retry are still available. Seq 1 is always sent. The same seed produces the same pattern on all nodes. Changes in timing and network conditions can change the recovery results.

### Reading the results

The `tx` line belongs to the sender and `played` to the receiver on the printed node. For Mac → Pi, combine `mac/tx` and `pi/played`. Times are measured with each node's own monotonic clock.

- `offered_mbps` counts payload bits created before injection per send duration. `goodput_mbps` counts correct, on-time payload from the first DATA received to the last playout, including buffer fill. Headers, parity and retries do not add to goodput.
- `loss_pct` is the percentage of all scheduled DATA that did not come out on time with correct content. `recovery_pct` is the percentage of deliberately skipped DATA that was still played. Without injection, this percentage does not apply. `fec` counts XOR reconstructions, including recovery of packets that were not deliberately skipped. `late` can also include late copies. `gaps` counts empty playout slots; `dup`, `resyncs`, `outside`, and `invalid` separate duplicates, schedule shifts, out-of-window packets, and corrupt packets. `bad` counts payloads that failed verification.
- `ack_avg_ms`, `ack_max_ms` and `jitter_ms` measure RTT up to the first SACK that names the seq as the highest number. Only active slots without retry and without injection are counted. Jitter is the mean absolute difference between consecutive RTTs. The numbers include SACK wait time. Do not compare them directly with v1 PING/PONG. `paced` counts the spacing pauses the sender applied before sending parity or a retry.
- Partial loss is a measurement result. A nonzero exit code signals bad arguments, an I/O failure, an incomplete session, a corrupt payload, no ACK samples, or no DATA played successfully.

### Measurement results (December 2026)

Three nodes: Mac (Wi-Fi 802.11n 2.4 GHz), Raspberry Pi and a FreeBSD PC (both 1 GbE Ethernet), `sh mesh.sh 30 42`, 12,000 DATA per path per pattern. One measurement per version; Wi-Fi conditions vary between repeats, so small differences are not proof.

The table is the run after the P1/P2 transport changes, without pacing; the bullets below also cite later runs.

| Pattern | Path | Played | Failed % | Recovery |
|---|---|---:|---:|---:|
| clean | Mac → Pi | 11605 | 3.292 | n/a |
| clean | Pi → FreeBSD | 12000 | 0.000 | n/a |
| clean | FreeBSD → Mac | 11928 | 0.600 | n/a |
| random | Mac → Pi | 11928 | 0.600 | 338/349 (96.848%) |
| random | Pi → FreeBSD | 12000 | 0.000 | 349/349 (100.000%) |
| random | FreeBSD → Mac | 11979 | 0.175 | 336/349 (96.275%) |
| burst | Mac → Pi | 11984 | 0.133 | 346/360 (96.111%) |
| burst | Pi → FreeBSD | 12000 | 0.000 | 360/360 (100.000%) |
| burst | FreeBSD → Mac | 11986 | 0.117 | 346/360 (96.111%) |

- The wired Pi → FreeBSD path played 12,000/12,000 in all patterns. All receivers reported `bad=0`.
- The burst-specific retry reserve was raised from 30 to 75 ms after the first attempt: burst recovery FreeBSD → Mac rose from 160/360 (44.4%) to 346/360 (96.1%).
- The `gaps`, `late` and `outside` counters show that loss in the clean pattern on the Wi-Fi paths comes mostly from lateness and jitter, not from physically lost packets (`late` and `outside` exceed `gaps`).
- In later runs, parity/retry pacing in the probe (150-900 µs pauses that follow jitter; DATA is not delayed) lowered clean loss Mac → Pi from 2.275% to 0.592% and FreeBSD → Mac from 0.983% to 0.758%, with burst at 360/360 on all paths.
- Interleaved FEC with K = 4 and depth 3 was tried: burst recovered 360/360, but retries went up and random recovery went down (97.994% → 91.117%), so it is not enabled.

## v1 datagram format

One frame per datagram. Multibyte integers are big-endian. The payload length is the datagram length minus 12. The receiver must detect truncated datagrams before decoding.

| Offset | Bytes | Field | Rule |
|---|---:|---|---|
| 0 | 2 | magic | ASCII WB |
| 2 | 1 | version | 1 |
| 3 | 1 | type | DATA 1, PING 2, PONG 3 |
| 4 | 4 | seq | Per sender per endpoint pair, 1…4294967295 then 1 |
| 8 | 4 | ack | One specific sequence number from the peer. Zero means no ACK |
| 12 | variable | payload | DATA only. PING and PONG are exactly 12 bytes |

PING uses ack 0. PONG uses its own seq and an ack equal to the PING seq. ACKs are not cumulative. Keep the active window well below 2³¹ and use modulo differences on wrap. One active session per endpoint pair. Avoid quick reuse because v1 has no session ID yet.

`wb_encode` writes the header directly into the caller's buffer. `wb_decode` borrows the payload until the buffer is reused. The codec does no heap allocation and no payload copies. A normal socket may still copy data in the kernel.

An IPv4 MTU of 1500 without options gives 1472 bytes of UDP and 1460 bytes of data after the header. Start with 1200 bytes of UDP, or 1188 bytes of data. Increase only after validating the path. Reduce the data space when adding FEC metadata.

## Stage 2: transport v2

The implementation is in [transport.h](transport.h) and [transport.c](transport.c). Use the `v2` subcommand to measure this transport. The transport v2 tests are in [test_transport.c](test_transport.c). Use v2 only when both peers agree on the version, session ID, fixed interval T, application deadline and recovery mode before starting. One stream per session and direction. C11, one state owner per direction, no dependencies or allocation on the packet path.

### Initial profile

An initial three-node audit measured Mac to Pi UDP jitter at 2.534 ms on the baseline and 7.216 ms on the repeat. After the PF fix, Mac to FreeBSD recorded p95 72.987 ms, a UDP peak of 121.212 ms and jitter of 25.265 ms. ICMP in the reverse direction reached 126.512 ms. FreeBSD to Pi recorded UDP jitter of 0.329 ms and p95 of 1.088 ms. These are short-sample RTTs. Use them as test scenarios and initial values, without assuming symmetry or halving the RTT.

| Path | Min / initial / max buffer | Initial RTT for retry | Reason |
|---|---|---|---|
| Ethernet Pi-FreeBSD | 2 / 4 / 10 ms | 2 ms | UDP maximum 2.472 ms |
| Wi-Fi, including overlay | 10 / 30 / 130 ms | 75 ms | Earlier p95 30.255 ms, new tail above 120 ms |

Initial values are selected through `WbConfig.wifi` and capped by the application budget. The application sets a smaller limit when needed. With a 20 ms audio budget, cap the buffer at 20 ms and count late frames. Do not wait 130 ms for that audio. Reject the profile if the budget is below the minimum. Use the local monotonic clock for all differences. Wall-clock differences between nodes of up to about 220 seconds were observed.

### Packets and memory

Keep offsets 0-11 and change the version byte to 2. Add a nonzero `session_id:u32` at offset 12. All integers are big-endian. Use a new ID for every session. The DATA seq does not wrap: a sender that reaches UINT32_MAX must start a new stream (new ID, or the same ID once the receiver has closed the old stream after 1 s of silence, which is what `semfsd` does). DATA starts at 1. Do not accept another ID without opening a new session. PING/PONG stay in the separate v1 probe.

| v2 type | seq / ack | Content after offset 15 |
|---|---|---|
| DATA 1 | DATA number / 0 | 1-1184 bytes, or 1-1182 with FEC |
| SACK 4 | 0 / highest DATA number received | u64 mask, exactly 8 bytes. Bit i acknowledges ack − 1 − i. Bits for numbers ≤ 0 must be zero |
| XOR 5 | first DATA number of the group / 0 | XOR of the K u16 lengths, then XOR of the payloads zero-padded to the largest length |

The 1200-byte UDP limit includes the header. A SACK is 24 bytes long. XOR is at most 16 + 2 + 1182 = 1200. SACK and parity do not consume DATA numbers. The header (version, type, size, session) is validated before state is touched. Deeper content checks (XOR reconstruction length, window) can happen after a slot is prepared; if they fail, the changes are rolled back and only counters (`invalid`, `late`, `duplicates`) increase. The session ID does not authenticate the peer.

### C11 integration

```c
#include "transport.h"

static WbTx tx;
static WbRx rx;

bool start_stream(void)
{
    WbConfig cfg = {
        .session = 42, .period_us = 2500, .budget_us = 150000,
        .group = 4, .wifi = true, .retry = true
    };
    return wb_init(&tx, &rx, cfg);
}
```

Replace the example ID every time a session is opened. Compile the application together with `transport.c`. The caller handles sockets and time. Pass monotonic timestamps in microseconds that do not go backwards per direction. All state and output pointers must be valid. Output buffers must be separate from state and input.

1. **Sender.** Call `wb_send(&tx, now, payload, len, &data, &parity)` with two `WbPacket`s. On success, send `data.bytes` with length `data.len`, followed by the parity if `parity.len > 0`. When FEC is off, the last argument may be NULL. Failure can mean a wrong size, a slot still active, or session numbers exhausted. Do not send the output buffers when the function returns false.
2. **Receiver.** Reject truncated datagrams. Feed DATA and XOR into `wb_receive(&rx, now, bytes, len)`. Call `wb_sack(&rx, now, &ack)` after each receive, including duplicates, and when the timer is due. Send only when it returns true. Pass the SACK to `wb_ack(&tx, now, bytes, len)` on the sender.
3. **Timer.** Check `wb_retry(&tx, now, &packet)` after a SACK and periodically. Resend when it returns true. Run the timer at least every 1 ms so delayed ACKs and playout do not depend on the next packet.
4. **Playout.** Call `wb_play(&rx, now, &out)` repeatedly until `WB_WAIT` or `WB_CLOSED`. `WB_PLAY` fills the caller's `WbData`. `WB_GAP` reports a lost number with zero length. After `WB_CLOSED`, initialize a new session.

All memory is fixed. TX and RX each have a 64-slot ring with full seq tags. RX keeps 33 accumulators to hold the smallest group that crosses the ring boundary. V2 copies data into slots so socket buffer lifetime does not limit recovery. No heap allocation. T is limited to 2.5-50 ms. At the minimum T, `ceil(130/2.5) + 2 = 54` slots fit. TX refuses to reuse an active slot.

### RX and jitter

1. **EMPTY → FILL** on the first valid DATA. Without FEC, the initial deadline is the arrival time of the first DATA plus the target. With FEC, start from the base of the first group and leave room to recover early members. The base deadline is moved earlier by the DATA offset × T, but no earlier than the arrival time. Accept only a forward distance of 0-63 from `rx.next`. Ignore duplicates, re-ACK them if still in history. Count duplicates, late, corrupt and out-of-window packets separately.
2. **FILL → PLAY** when the local clock reaches `rx.due`. The next schedule increases by T per number. For two new original DATA that arrive in ascending order, compute `abs(Δarrival − Δseq × T)` with signed differences. Ignore packets recovered via XOR and numbers that do not advance. A burst of late packets whose numbers still advance is counted. DATA retransmissions use identical bytes, so the receiver cannot tell them apart from the original sends. Keep 128 samples. After 16 samples, every 16 packets compute `clamp(min + p95(variation), min, min(max, budget))`. Use nearest rank on a copy of the array. Raise the target immediately and lower it by at most 1 ms per 128 samples. The p95 adjustment applies when scheduling the next number after playout.
3. **PLAY → GAP → PLAY** when there is a hole. Try XOR before requesting a resend. At the due time, output ready data exactly once or report the loss and advance `rx.next`. Packets after the due time do not change the output. After 1 second without valid DATA, close the session and wait for a new initialization. Late packets do not cancel a gap that has already been reported.

**P1: resynchronization.** Three late DATA with consecutive new numbers and arrival spacing of 0.5T-2T trigger a schedule shift if those numbers have already reached or passed the head-of-queue deadline. An on-time arrival with a new number breaks the count. Duplicates and XOR results are not counted. Packets that arrive at once do not form a run. The minimum pause between resynchronizations is 250 ms.

The receiver keeps the next number and recomputes its deadline from the latest arrival time, the number difference × T and the buffer target. If the head of the queue has not been reported yet, output the gap once first. The `rx.resyncs` counter records shifts. The 64-slot ring and the 128-sample history stay fixed in size.

**P2: room for recovery.** When retry is active and DATA advances past numbers that have not been played, RX raises the target to at least the initial buffer (Wi-Fi 30 ms, Ethernet 4 ms). For two or more consecutive skipped numbers on the Wi-Fi profile, the reserve reaches 75 ms. Both are capped by the application budget. Add only the difference needed. If the head of the queue is already due, apply the target to the next schedule. This can temporarily raise playout latency, including when packets are only reordered. Deadlines that have passed stay passed.

### SACK and selective retransmission

- Send a SACK immediately on a gap or recovery, otherwise every two DATA or after 2 ms, whichever comes first. When highest_rx advances by d, shift the mask left by d and then mark the old highest at bit d−1. For d ≥ 64, clear the mask without a 64-bit shift, and mark bit 63 only if d = 64. A SACK does not trigger a SACK.
- TX **FREE → SENT → ACKED / EXPIRED → FREE**. Free only numbers that are explicitly acknowledged and still match the tag. Ignore ACKs above the highest sent number. Never assume that all numbers below ack were received. Compute RTT p95 from the last 128 samples taken from the first ACK of each packet that was not resent, updated on a rolling basis after 16 samples. RTT includes ACK delay.
- **SENT → RETRIED** at most once, with identical seq and content. A packet is a candidate when two higher numbers are already acknowledged or after `max(2T, 1.5 × RTT95)` without an ACK. Use the initial RTT until the estimator is ready. Resend only if `packet_age + RTT95 + 1 ms < estimated_playout_limit`. Exactly at the limit, the retry is skipped without using up credit. Both sides of the comparison use the sender's clock. If there is not enough time, do not resend. Four new DATA give one retry credit, with a capacity of one. Before the first four DATA, retry is not available. Audio mode can turn retry off.

The sender estimates the remaining time from the age since first send. A v2 SACK stays at 24 bytes, without a receiver timestamp. Before 16 RTT samples, use the application budget. After that, when an ACK for a higher number proves a hole, use the RX reserve capped by the budget. Two adjacent missing numbers in the mask mark a burst. Without a higher ACK, use the budget until there are 128 RTT samples. Once the history is full, reduce the initial buffer estimate by 1 ms per 128 DATA since the last hole number, down to the profile's lower bound. The estimate does not know the exact RX schedule shift. A delayed packet can still be acknowledged until the original budget runs out.

### FEC and validation

`group = 0` turns XOR off. Choose K = 2-8 with `(K−1)T + 1 ms < budget`. Both peers must agree on K out of band. K is not sent in the header. One parity per K DATA adds about 25% at K = 4 for payloads of equal length. Make sure the playout target is long enough for parity to arrive. An incomplete final group produces no parity. Do not enable it because of firewall blocking. If two packets are lost, one parity is not enough.

Groups start at `1 + K × index`, with the index starting at zero. **COLLECT → RECOVER → RELEASE**. XOR each payload and length once according to the seen bitmap. Store parity once. When exactly one DATA is missing and parity is present, XOR yields the length and content. Reject zero length, a length larger than the parity width, or above the payload limit. Feed the result through RX window validation, ACK the recovered number, and ignore later duplicates. An accumulator is reused when a new group base takes its slot. Do not wait for a partial group when the session ends.

### Deterministic P1 and P2 regression

Run `make test`. [test_transport.c](test_transport.c) uses the public API, simulated time in 500 µs steps and a static packet queue. Each scenario processes 12,000 DATA carrying a 4-byte sequence number at a 2.5 ms interval. The Wi-Fi configuration, 150 ms budget, XOR4 and retry match the probe. The tests check the numbers, content and order of the output.

**P1.** With a base RTT of 9 ms, add a permanent one-way delay after frame 6,000. The RX target must already have dropped to 10 ms. The columns show frames played out of 12,000.

| Shift | Before | After | Resync | Last number after |
|---|---:|---:|---:|---:|
| +9 ms | 12,000 | 12,000 | 0 | 12,000 |
| +10 ms | 12,000 | 12,000 | 0 | 12,000 |
| +10.5 ms | 6,000 | 11,997 | 1 | 12,000 |
| +15 ms | 6,000 | 11,996 | 1 | 12,000 |

Before the fix, the last two scenarios closed the session after number 6,395, gaps included. After the fix, the test allows at most eight gaps while the target is exceeded and requires the session to stay active until the end. A separate test checks the case where the receive callback arrives before a playout that is already due.

**P2.** Skip DATA 44-46 out of every 100 numbers according to seed 42. RTT here is the simulated round-trip time, excluding SACK wait time.

| RTT | Recovered before | Recovered after | Retries before → after |
|---|---:|---:|---:|
| 1 ms | 360/360 | 360/360 | 120 → 120 |
| 5 ms | 172/360 | 360/360 | 214 → 120 |
| 9 ms | 156/360 | 360/360 | 240 → 240 |

At an RTT of 22 ms, an extra test gave 120/360 without retries on the first P2 iteration (30 ms reserve). The final version reaches 360/360 with 240 retries. At an RTT of 9 ms, the first iteration already reached 360/360 with 120 retries. A longer reserve gives extra opportunities to resend packets that XOR could sometimes recover.

With an RTT p95 of 4 ms and a 30 ms limit, the deadline test accepts a retry at a packet age of 24,999 µs and rejects it at 25,000 µs. Tests before the fix failed on this rejection case. The wire format, XOR group order and the limit of one retry per DATA did not change. P3 has not started.

### Deterministic test vectors

- The order 1, 3, 4 yields ack 4, mask 0x5. After 2 is recovered, mask 0x7. Make sure an old ACK does not free a new slot.
- The four hex payloads `01 02`, `03`, `04 05`, `06` yield an XOR length of 0 and parity bytes `00 07`. Remove each one in turn, then two at once. Only a single loss may be recovered.
- Simulate duplication, reversed order, lost ACKs, a difference of 64, the session limit, a 121 ms spike and a 20 ms deadline. Make sure there are no double sends, unbounded waits or slot overwrites. Run the v1 tests unchanged.

### Verification, 15 December 2026

`make test` builds the probe and runs the v1 framing tests and the v2 transport tests. All three nodes used the same sources, verified with `cksum`. On the Mac, Clang Static Analyzer, AddressSanitizer and UndefinedBehaviorSanitizer also pass.

| Node | Compiler | v1 framing | v2 transport |
|---|---|---|---|
| Mac mini M6 arm64 | Apple Clang 21.0.0 | Pass | Pass |
| Raspberry Pi 4 aarch64 | GCC 12.2.0 | Pass | Pass |
| M720q FreeBSD 15.1-RELEASE-p1 amd64 | FreeBSD Clang 19.1.7 | Pass | Pass |

The unit tests cover groups K = 2-8, every lost packet position, parity before and after DATA, double loss, corrupt packet validation, duplicate SACK, RTO, the session limit, full slots and reuse. A simulated 121.212 ms spike raises the Wi-Fi target to 130 ms with a 150 ms budget. The target stays capped at 20 ms with a 20 ms audio budget. Lowering is tested at 1 ms per 128 stable samples.

| UDP from Mac | Probe v1 | v1 RTT mean / max / jitter (ms) | v2 SACK + retry | v2 XOR4 |
|---|---:|---:|---:|---:|
| FreeBSD | 20/20 | 6.916 / 33.396 / 7.461 | 4/4 | 4/4 |
| Pi | 20/20 | 5.495 / 18.379 / 3.463 | 4/4 | 4/4 |

The v2 UDP test used a temporary program with the Mac as sender and a receiver on each peer. The sender created four one-byte DATA and deliberately skipped number 2. In the session without XOR, SACK 0x5 triggered a resend of number 2. In the XOR4 session, parity recovered number 2 without a retry. Both receivers output the sequence 1-4 without gaps and all DATA was acknowledged. This test checks interoperability on two short paths. Sustained measurements with the permanent CLI are in the load test results section. The temporary program has been removed. The deterministic tests remain available through `make test`.
