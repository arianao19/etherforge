# wirebus

C11 prototype for UDP (IPv4 and IPv6) on a trusted LAN. The probe measures v1 RTT and v2 streams with an adaptive jitter buffer, SACK, retransmission and XOR parity. `LOCAL_IP` and `PEER_IP` must be the same family; IPv6 link-local needs a zone (`fe80::1%en0`). The transport does not encrypt; `semfsd --sync-key` adds encryption and authentication on top.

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

LAN test, with this host at 192.0.2.10 and the peer at 192.0.2.5, reachable over SSH as `peer`. In the first terminal, this copies the sources to a temporary directory on the peer, builds them, and removes the copy when done.

```sh
COPYFILE_DISABLE=1 tar -cf - Makefile frame.h monotime.h os.h os_win.c probe.c test_frame.c transport.h transport.c test_transport.c |
ssh peer '
  set -e
  dir=$(mktemp -d)
  cd "$dir"
  cleanup() {
    for f in probe test_frame test_transport Makefile frame.h monotime.h os.h os_win.c probe.c test_frame.c transport.h transport.c test_transport.c; do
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

When `ready` appears, run this in the second terminal within 15 seconds.

```sh
./probe ping 192.0.2.10 192.0.2.5
```

Arguments are always local IP, then peer IP. The UDP server on 39471 accepts packets only from the given client address and port 39472, and stops after 20 replies or 15 seconds. The client waits at most 300 ms per ACK, then pauses 100 ms. Exit code 0 means 20/20. Jitter is the mean absolute change in RTT between valid replies, on the client's monotonic clock. This sequential probe does not test throughput or reordering in a continuous stream.

## Probe v2 and load test

Run from `wirebus`. `make test` builds the probe and runs the unit tests. `make test-probe` adds v1 and v2 loopback for all three patterns with seed 42, IPv6 loopback `::1` when available, and rejection of mixed-family addresses. These tests use UDP ports 39471 and 39472; do not run them alongside the LAN test.

```sh
make test
make test-probe
```

The one-way CLI is `./probe v2 serve|ping LOCAL_IP PEER_IP clean|random|burst SECONDS SEED`. Start the receiver, then the sender within 15 seconds. Both sides need the same pattern, duration (1-120 seconds) and seed (1-65535), which together form the session ID. Avoid overlapping sessions on the same address pair.

```sh
# Peer terminal, after make test
./probe v2 serve 192.0.2.5 192.0.2.10 random 30 42
# This host's terminal
./probe v2 ping 192.0.2.10 192.0.2.5 random 30 42
```

### Three nodes at once

This host needs SSH to both peers with host keys already known. The script uses one SSH connection per peer, copies the sources to a temporary directory, runs `make test`, waits until all three receivers are ready, and removes the copies afterwards. Addresses come from the environment ("pi" and "bsd" are only node names):

```sh
MAC_IP=192.0.2.10 PI_IP=192.0.2.5 BSD_IP=192.0.2.3 sh mesh.sh 30 42
# SSH targets other than the IP: PI_SSH=user@host BSD_SSH=user@host
```

Each pattern runs three concurrent 30-second streams (host → pi, pi → bsd, bsd → host), so every node sends and receives. The sender targets 400 DATA/second × 1024 bytes = 3.2768 Mbit/s per stream before injection. All paths use XOR4, retry, the Wi-Fi profile and a 150 ms budget. Load comes from the competing streams; maximum link capacity is not measured.

- `clean` sends every original DATA.
- `random` skips DATA whose 32-bit hash over seed and seq is below 3 modulo 100.
- `burst` skips three consecutive DATA out of every 100, starting at position `2 + seed % 97` in the block (numbered from one).

The sender withholds the original DATA after encoding, so XOR and retry still work. Seq 1 is always sent. A seed gives the same pattern on every node; timing and network conditions can still change recovery results.

### Reading the results

On each printed node, `tx` is the sender's line and `played` the receiver's. For Mac → Pi, combine `mac/tx` and `pi/played`. Each node uses its own monotonic clock.

- `offered_mbps`: payload bits created before injection per send duration. `goodput_mbps`: correct, on-time payload from the first DATA received to the last playout, buffer fill included. Headers, parity and retries do not count.
- `loss_pct`: percentage of all scheduled DATA not played on time with correct content. `recovery_pct`: percentage of deliberately skipped DATA still played; not applicable without injection. `fec` counts XOR reconstructions, including packets not deliberately skipped. `late` can include late copies. `gaps` counts empty playout slots. `dup`, `resyncs`, `outside` and `invalid` count duplicates, schedule shifts, out-of-window and corrupt packets. `bad` counts payloads that failed verification.
- `ack_avg_ms`, `ack_max_ms` and `jitter_ms` measure RTT to the first SACK naming the seq as highest, over active slots without retry or injection. Jitter is the mean absolute difference between consecutive RTTs. These include SACK wait time, so do not compare them directly with v1 PING/PONG. `paced` counts spacing pauses the sender applied before parity or a retry.
- Partial loss is a measurement result. A nonzero exit code means bad arguments, an I/O failure, an incomplete session, a corrupt payload, no ACK samples, or no DATA played successfully.

### Measurement results (December 2026)

Three nodes: Mac (Wi-Fi 802.11n 2.4 GHz), Raspberry Pi and a FreeBSD PC (both 1 GbE Ethernet), `sh mesh.sh 30 42`, 12,000 DATA per path per pattern. One measurement per version. Wi-Fi conditions vary between repeats, so small differences prove nothing.

The table is the run after the P1/P2 transport changes, without pacing. The bullets also cite later runs. All of these were measured before reordered DATA entered the jitter history and before the parity reserve (see RX and jitter); a re-run may give different `late`, `gaps` and latency numbers.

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

- Wired Pi → FreeBSD played 12,000/12,000 in all patterns. All receivers reported `bad=0`.
- Raising the burst retry reserve from 30 to 75 ms after the first attempt lifted burst recovery FreeBSD → Mac from 160/360 (44.4%) to 346/360 (96.1%).
- On the Wi-Fi paths in the clean pattern, `late` and `outside` exceed `gaps`: loss comes mostly from lateness and jitter, not physically lost packets.
- Later runs added parity/retry pacing in the probe (150-900 µs pauses that follow jitter; DATA is not delayed). In those single runs clean loss was 0.592% Mac → Pi (2.275% in an earlier run, 3.292% in the table above) and 0.758% FreeBSD → Mac (0.983% earlier), with burst at 360/360 on all paths. Wi-Fi loss varies between runs this much, so these numbers do not show an improvement on their own.
- Interleaved FEC (K = 4, depth 3) recovered 360/360 in burst, but raised retries and cut random recovery (97.994% → 91.117%), so it is not enabled.

## v1 datagram format

One frame per datagram. Multibyte integers are big-endian. Payload length is datagram length minus 12. The receiver must detect truncated datagrams before decoding.

| Offset | Bytes | Field | Rule |
|---|---:|---|---|
| 0 | 2 | magic | ASCII WB |
| 2 | 1 | version | 1 |
| 3 | 1 | type | DATA 1, PING 2, PONG 3 |
| 4 | 4 | seq | Per sender per endpoint pair, 1…4294967295 then 1 |
| 8 | 4 | ack | One specific sequence number from the peer. Zero means no ACK |
| 12 | variable | payload | DATA only. PING and PONG are exactly 12 bytes |

PING uses ack 0. PONG carries its own seq and ack = PING seq. ACKs are not cumulative. Keep the active window well below 2³¹ and use modulo differences on wrap. One active session per endpoint pair; v1 has no session ID yet, so avoid quick reuse.

`wb_encode` writes the header straight into the caller's buffer. `wb_decode` borrows the payload until the buffer is reused. The codec neither allocates on the heap nor copies payload, though a normal socket may still copy in the kernel.

A 1500-byte IPv4 MTU without options leaves 1472 bytes of UDP, 1460 bytes of data after the header. Start at 1200 bytes of UDP (1188 of data) and increase only after validating the path. Reduce the data space when adding FEC metadata.

## Stage 2: transport v2

Code in [transport.h](transport.h) and [transport.c](transport.c), tests in [test_transport.c](test_transport.c); the `v2` subcommand measures it. Use v2 only when both peers agree beforehand on version, session ID, fixed interval T, application deadline and recovery mode. One stream per session and direction. C11, one state owner per direction, no dependencies or allocation on the packet path.

### Initial profile

A first three-node audit measured Mac to Pi UDP jitter at 2.534 ms on the baseline and 7.216 ms on the repeat. After the PF fix, Mac to FreeBSD showed p95 72.987 ms, a UDP peak of 121.212 ms and jitter of 25.265 ms; reverse ICMP reached 126.512 ms. FreeBSD to Pi showed UDP jitter of 0.329 ms and p95 of 1.088 ms. These are short-sample RTTs: use them as test scenarios and initial values, without assuming symmetry or halving the RTT.

| Path | Min / initial / max buffer | Initial RTT for retry | Reason |
|---|---|---|---|
| Ethernet Pi-FreeBSD | 2 / 4 / 10 ms | 2 ms | UDP maximum 2.472 ms |
| Wi-Fi, including overlay | 10 / 30 / 130 ms | 75 ms | Earlier p95 30.255 ms, new tail above 120 ms |

`WbConfig.wifi` selects the initial values, capped by the application budget; the application can set a smaller limit. With a 20 ms audio budget, cap the buffer at 20 ms and count late frames instead of waiting 130 ms. Reject the profile if the budget is below the minimum. Use the local monotonic clock for all differences; wall clocks differed between nodes by up to about 220 seconds.

### Packets and memory

Offsets 0-11 are unchanged except the version byte, which is 2. A nonzero `session_id:u32` follows at offset 12. All integers are big-endian. Use a new ID for every session. The DATA seq does not wrap: a sender that reaches UINT32_MAX must start a new stream (new ID, or the same ID once the receiver has closed the old stream after 1 s of silence, which is what `semfsd` does). DATA starts at 1. Do not accept another ID without opening a new session. PING/PONG stay in the separate v1 probe.

| v2 type | seq / ack | Content after offset 15 |
|---|---|---|
| DATA 1 | DATA number / 0 | 1-1184 bytes, or 1-1182 with FEC |
| SACK 4 | 0 / highest DATA number received | u64 mask, exactly 8 bytes. Bit i acknowledges ack − 1 − i. Bits for numbers ≤ 0 must be zero |
| XOR 5 | first DATA number of the group / 0 | XOR of the K u16 lengths, then XOR of the payloads zero-padded to the largest length |

The 1200-byte UDP limit includes the header. A SACK is 24 bytes; XOR is at most 16 + 2 + 1182 = 1200. SACK and parity consume no DATA numbers. The header (version, type, size, session) is validated before state is touched. Deeper checks (XOR reconstruction length, window) can run after a slot is prepared; on failure the changes roll back and `invalid` increases. Late DATA increases `late` but still updates the jitter history and resync state. Duplicate DATA increases `duplicates` and only re-arms the ACK timer. A DATA longer than its group's parity increases `invalid` and makes that group unrecoverable by XOR. The session ID does not authenticate the peer.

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

Replace the example ID for every new session. Compile the application with `transport.c`. The caller owns sockets and time, passing monotonic microsecond timestamps that never go backwards per direction; on the receiver a step backwards, even 1 µs, closes the session, and on the sender it drops pending DATA as expired. All state and output pointers must be valid, and output buffers separate from state and input.

1. Sender: call `wb_send(&tx, now, payload, len, &data, &parity)` with two `WbPacket`s. On success, send `data.bytes` with length `data.len`, then the parity if `parity.len > 0`. With FEC off, the last argument may be NULL. Failure can mean a wrong size, a slot still active, or exhausted session numbers; then send nothing.
2. Receiver: reject truncated datagrams. Feed DATA and XOR to `wb_receive(&rx, now, bytes, len)`. Call `wb_sack(&rx, now, &ack)` after every receive, duplicates included, and when the timer is due; send only when it returns true. The sender passes the SACK to `wb_ack(&tx, now, bytes, len)`.
3. Timer: check `wb_retry(&tx, now, &packet)` after a SACK and periodically; resend when it returns true. Run it at least every 1 ms so delayed ACKs and playout do not depend on the next packet.
4. Playout: call `wb_play(&rx, now, &out)` until `WB_WAIT` or `WB_CLOSED`. `WB_PLAY` fills the caller's `WbData`. `WB_GAP` reports a lost number with zero length. After `WB_CLOSED`, initialize a new session.

Memory is fixed; there is no heap allocation. TX and RX each have a 64-slot ring with full seq tags. RX keeps 33 accumulators to hold the smallest group that crosses the ring boundary. V2 copies data into slots, so socket buffer lifetime does not limit recovery. T is limited to 2.5-50 ms; at the minimum T, `ceil(130/2.5) + 2 = 54` slots fit. TX refuses to reuse an active slot.

### Windows

`transport.c` does no I/O. Everything else (`probe`, `semfsd`, `chrono`, the tests) reaches the OS through POSIX calls; on Windows, `os.h` maps them to `os_win.c` (mingw-w64, Windows 10 1803 or later). On POSIX `os_win.c` compiles to an empty unit and the POSIX code paths are unchanged.

- Descriptors are the low 32 bits of a `HANDLE` or `SOCKET`, which Windows guarantees fit; 0, 1, 2 are the standard handles. `read`/`write`/`close`/`poll` look the value up in a table of open sockets to pick the Winsock or file call.
- Files: `CreateFileW` with full share mode; `pread`/`pwrite` use `OVERLAPPED` offsets and put the file pointer back; `writev` gathers into one static buffer for a single `WriteFile`; `ftruncate` is `SetFileInformationByHandle(FileEndOfFileInfo)`; `fsync` is `FlushFileBuffers` on files and fails with `EINVAL` on pipes and devices, as on POSIX; `O_NONBLOCK` on a pipe is `PIPE_NOWAIT`; `fcntl(F_SETLK)` is `LockFileEx` on one byte at 2^62; `rename` is `MoveFileExW(REPLACE_EXISTING | WRITE_THROUGH)`; `unlink` uses POSIX delete semantics. Paths are UTF-8, converted with `MultiByteToWideChar`; `/dev/null` is `NUL`. Permission bits in `open`, `chmod` and `stat` map to a DACL: owner only, or also read or read/write for Everyone.
- `RLIMIT_FSIZE` has no Windows equivalent; `setrlimit` stores the limit and `write`/`pwrite` past it write what fits, then fail with `EFBIG`, so the tests of failed appends run unchanged.
- Sockets: Winsock 2 (`WSAStartup` on first use), errors mapped to `errno` (`WSAEWOULDBLOCK` to `EAGAIN`), `ioctlsocket(FIONBIO)` for `O_NONBLOCK`, `WSAPoll` for sockets, a 1 ms `PeekNamedPipe` loop when `poll` also waits on a pipe. UDP sockets turn off `SIO_UDP_CONNRESET`, so an ICMP port unreachable does not fail the next `recvfrom`. `SO_REUSEADDR` is skipped: Windows rebinds ports in `TIME_WAIT` without it, and its Windows meaning would let another socket take a bound port.
- Time: `QueryPerformanceCounter` for `wb_monotonic_ns` and `clock_gettime(CLOCK_MONOTONIC)`, `GetSystemTimePreciseAsFileTime` for `CLOCK_REALTIME`; `nanosleep` waits on a high-resolution waitable timer and never returns early.
- Processes: tests start children with `CreateProcessW` (no `fork`) inside a job that kills them when the test exits. `kill(SIGTERM)` sends Ctrl+Break to the child's process group, `SIGKILL` is `TerminateProcess`, `SIGSTOP`/`SIGCONT` suspend and resume its threads. `waitpid` encodes exit codes as POSIX does.
- `main` converts the wide command line to UTF-8 and sets stdout and stderr to binary, so output lines end in `\n` as on POSIX.
- Programs link `-static -lws2_32 -lbcrypt` and depend only on Windows system DLLs.

### RX and jitter

1. EMPTY → FILL on the first valid DATA. Without FEC, the initial deadline is that DATA's arrival time plus the target. With FEC, start from the base of the first group to leave room for recovering early members: the base deadline moves earlier by DATA offset × T, but not before the arrival time. Accept only a forward distance of 0-63 from `rx.next`. Ignore duplicates, re-ACKing them while still in history. Count duplicate, late, corrupt and out-of-window packets separately.
2. FILL → PLAY when the local clock reaches `rx.due`. The schedule advances T per number. Each original DATA is compared with the highest number sampled so far, the reference: `abs(Δarrival − Δseq × T)` with signed differences. A DATA with a higher number becomes the new reference. A DATA up to 64 numbers behind the reference (reordered) gives `Δarrival + distance × T` and leaves the reference alone; each number is sampled once, so copies add nothing. As in RFC 3550 section 6.4.1, every arrival counts, not only those in sequence; without this, reordering never entered the history and the LAN target fell to 2 ms under sustained 2.5 ms reordering. Ignore XOR-recovered packets and duplicates; late packets count. Retransmissions are byte-identical, so the receiver cannot tell them from originals: with retry on, a retransmission that arrives is sampled like a reordered DATA, so heavy loss can raise the target by the retry delay until those samples leave the history. Keep 128 samples. After 16 samples, every 16 packets compute `clamp(min + p95(variation), min, min(max, budget))` using nearest rank on a copy of the array. Raise the target immediately; lower it by at most 1 ms per 128 samples. The p95 adjustment applies when the next number is scheduled after playout.
3. PLAY → GAP → PLAY on a hole. Try XOR before requesting a resend. At the due time, output ready data exactly once or report the loss, and advance `rx.next`. Packets after the due time do not change output, and late packets do not cancel a reported gap. After 1 second without valid DATA, close the session and wait for a new initialization.

P1, resynchronization: three late arrivals of new numbers, paced, shift the schedule. Arrivals, DATA or XOR, each less than T/2 after the one before are one batch and count once: a queued backlog, or a sender or receiver that a 100 Hz kernel wakes once per 10-20 ms tick (poll(1 ms) sleeps 20 ms on the OpenBSD and NetBSD CI VMs), eight DATA at a time, which a slow host reads over several milliseconds. So is an arrival less than T/2 per number after the batch's first, an XOR counting as its group's last number: the last slot of a tick that left on the sender's next wakeup, a few milliseconds after the rest. Batches are paced when 0.5T-2T apart per number advanced. An on-time arrival with a new number in a later batch breaks the count. Duplicates and XOR results do not count. Resynchronizations are at least 250 ms apart.

The receiver keeps the next number and recomputes its deadline from the latest arrival time, number difference × T and buffer target. If the late number is the head of the queue, it outputs that gap once first; numbers between the head and a later late number play at once, in order. `rx.resyncs` counts shifts. The 64-slot ring and 128-sample history stay fixed in size.

The other direction: three paced arrivals of new DATA, batched as above, each a whole window (64) or more past the next number to play mean the schedule fell behind the sender. Retries still land inside the window and keep the stream open, so otherwise only they would play. RX then skips to the arrival: the skipped numbers count as gaps, the arrival plays after the buffer target, and `rx.resyncs` counts the move. The layer above asks again for what it missed.

P2, room for recovery: when retry is active and DATA advances past unplayed numbers, RX raises the target to at least the initial buffer (Wi-Fi 30 ms, Ethernet 4 ms). On the Wi-Fi profile, two or more consecutive skipped numbers raise the reserve to 75 ms. With XOR on, the same skip reserves (K−1)T plus the current jitter target (floor + p95), because parity for a group's first member arrives (K−1)T after it; this applies without retry too, and the larger reserve wins. Both are capped by the application budget, and only the missing difference is added. If the head of the queue is already due, the target applies to the next schedule. This can temporarily raise playout latency, even when packets are only reordered. Passed deadlines stay passed.

### SACK and selective retransmission

- Send a SACK immediately on a gap or recovery, otherwise every two DATA or after 2 ms, whichever comes first. When highest_rx advances by d, shift the mask left by d, then mark the old highest at bit d−1. For d ≥ 64, clear the mask without a 64-bit shift and mark bit 63 only if d = 64. A SACK does not trigger a SACK.
- TX: FREE → SENT → ACKED / EXPIRED → FREE. Free only numbers explicitly acknowledged that still match the tag. Ignore ACKs above the highest sent number; never assume everything below ack arrived. RTT p95 uses the last 128 samples, each from the first ACK of a packet that was not resent, rolling after 16 samples. RTT includes ACK delay.
- SENT → RETRIED at most once, with identical seq and content. A packet is a candidate once two higher numbers are acknowledged, or after `max(2T, 1.5 × RTT95)` without an ACK (initial RTT until the estimator is ready). Resend only if `packet_age + RTT95 + 1 ms < estimated_playout_limit`, both sides on the sender's clock; exactly at the limit, the retry is skipped without using credit. Without enough time, do not resend. Four new DATA earn one retry credit, capacity one, so retry is unavailable before the first four DATA. Audio mode can turn retry off.

The sender estimates remaining time from age since first send. A v2 SACK stays 24 bytes, with no receiver timestamp. Before 16 RTT samples, use the application budget. After that, when an ACK for a higher number proves a hole, use the RX reserve capped by the budget; two adjacent missing numbers in the mask mark a burst. Without a higher ACK, use the budget until there are 128 RTT samples. Once the history is full, lower the initial buffer estimate by 1 ms per 128 DATA since the last hole number, down to the profile's lower bound. The estimate does not know the exact RX schedule shift. A delayed packet can still be acknowledged until the original budget runs out.

### FEC and validation

`group = 0` turns XOR off. Choose K = 2-8 with `(K−1)T + 1 ms < budget`. K is not in the header; both peers agree on it out of band. One parity per K DATA adds about 25% at K = 4 for equal-length payloads. The playout target must leave time for parity to arrive. An incomplete final group produces no parity. Parity does not help when a firewall blocks the traffic. One parity cannot recover two losses.

Groups start at `1 + K × index`, index from zero. States: COLLECT → RECOVER → RELEASE. XOR each payload and length once, per the seen bitmap. Store parity once. With exactly one DATA missing and parity present, XOR yields its length and content. Reject zero length, a length above the parity width, or above the payload limit. Feed the result through RX window validation, ACK the recovered number, and ignore later duplicates. An accumulator is reused when a new group base takes its slot. Do not wait for a partial group when the session ends.

### Deterministic P1 and P2 regression

Run `make test`. [test_transport.c](test_transport.c) uses the public API, simulated time in 500 µs steps and a static packet queue. Each scenario processes 12,000 DATA carrying a 4-byte sequence number at a 2.5 ms interval, with the probe's Wi-Fi configuration, 150 ms budget, XOR4 and retry. The tests check output numbers, content and order.

P1: base RTT 9 ms, permanent one-way delay added after frame 6,000, once the RX target has dropped to 10 ms. Columns show frames played out of 12,000.

| Shift | Before | After | Resync | Last number after |
|---|---:|---:|---:|---:|
| +9 ms | 12,000 | 12,000 | 0 | 12,000 |
| +10 ms | 12,000 | 12,000 | 0 | 12,000 |
| +10.5 ms | 6,000 | 11,997 | 1 | 12,000 |
| +15 ms | 6,000 | 11,996 | 1 | 12,000 |

The table shows measured counts; the test asserts at least 11,992 played. Before the fix, the last two scenarios closed the session after number 6,395, gaps included. The test now allows at most eight gaps while the target is exceeded and requires the session to stay active to the end. A separate test covers a receive callback arriving before an already-due playout.

P2: skip DATA 44-46 out of every 100 numbers, seed 42. RTT is the simulated round-trip time, excluding SACK wait.

| RTT | Recovered before | Recovered after | Retries before → after |
|---|---:|---:|---:|
| 1 ms | 360/360 | 360/360 | 120 → 120 |
| 5 ms | 172/360 | 360/360 | 214 → 120 |
| 9 ms | 156/360 | 360/360 | 240 → 240 |

An extra test at 22 ms RTT gave 120/360 without retries on the first P2 iteration (30 ms reserve); the final version reaches 360/360 with 240 retries. At 9 ms, the first P2 iteration reached 360/360 with 120 retries; the final version uses 240 (table). The test asserts recovery, not retry counts. A longer reserve gives more chances to resend packets XOR could sometimes recover.

With RTT p95 at 4 ms and a 30 ms limit, the deadline test accepts a retry at packet age 24,999 µs and rejects it at 25,000 µs; tests before the fix failed the rejection case. The wire format, XOR group order and one-retry-per-DATA limit did not change. P3 has not started.

Reordering: `test_shuffle` sends 4,000 DATA with XOR4 and no retry, about 3% lost, 4% duplicated and a quarter of ticks held back at least one period. Both profiles play every DATA outside groups with two or more losses, with no late DATA (LAN target 12 ms, Wi-Fi 20 ms at the end). Before reordered DATA were sampled, LAN played 3,127/4,000 with 1,245 late at a 2 ms target. A clean stream settles at the 2 ms LAN floor and the 10 ms Wi-Fi floor, also with XOR4. Without XOR, one-period reordering of every fourth DATA raises the LAN target to 4.5 ms; one isolated reorder and any number of duplicates leave it at 2 ms, and it returns to 2 ms after reordering stops. The P1 and P2 counts above did not change.

### Deterministic test vectors

- Order 1, 3, 4 gives ack 4, mask 0x5; after 2 is recovered, 0x7. An old ACK must not free a new slot.
- Hex payloads `01 02`, `03`, `04 05`, `06` give XOR length 0 and parity bytes `00 07`. Remove each in turn, then two at once; only a single loss may be recovered.
- Simulate duplication, reversed order, lost ACKs, a difference of 64, the session limit, a 121 ms spike and a 20 ms deadline. Check that there are no double sends, unbounded waits or slot overwrites. Run the v1 tests unchanged.

### Verification, 15 December 2026

`make test` builds the probe and runs the v1 framing and v2 transport tests. All three nodes used the same sources, verified with `cksum`. On the Mac, Clang Static Analyzer, AddressSanitizer and UndefinedBehaviorSanitizer also pass.

| Node | Compiler | v1 framing | v2 transport |
|---|---|---|---|
| Mac mini M6 arm64 | Apple Clang 21.0.0 | Pass | Pass |
| Raspberry Pi 4 aarch64 | GCC 12.2.0 | Pass | Pass |
| M720q FreeBSD 15.1-RELEASE-p1 amd64 | FreeBSD Clang 19.1.7 | Pass | Pass |

Unit tests cover groups K = 2-8, every lost packet position, parity before and after DATA, double loss, corrupt packet validation, duplicate SACK, RTO, the session limit, full slots and reuse. A simulated 121.212 ms spike raises the Wi-Fi target to 130 ms under a 150 ms budget; a 20 ms audio budget keeps it capped at 20 ms. Lowering is tested at 1 ms per 128 stable samples.

| UDP from Mac | Probe v1 | v1 RTT mean / max / jitter (ms) | v2 SACK + retry | v2 XOR4 |
|---|---:|---:|---:|---:|
| FreeBSD | 20/20 | 6.916 / 33.396 / 7.461 | 4/4 | 4/4 |
| Pi | 20/20 | 5.495 / 18.379 / 3.463 | 4/4 | 4/4 |

The v2 UDP test used a temporary program, with the Mac sending to a receiver on each peer. The sender created four one-byte DATA and deliberately skipped number 2. Without XOR, SACK 0x5 triggered a resend of 2; with XOR4, parity recovered 2 without a retry. Both receivers output 1-4 without gaps, and all DATA was acknowledged. This checks interoperability on two short paths; sustained measurements with the permanent CLI are in [Measurement results (December 2026)](#measurement-results-december-2026). The temporary program has been removed; the deterministic tests remain in `make test`.
