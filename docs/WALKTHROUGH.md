# Walkthrough

English | [Bahasa Indonesia](WALKTHROUGH.id.md)

A guided tour for engineers who want to read, change, or review etherforge. The README says what the project does and the module docs specify formats and protocols. This document gives the order to read the code in, follows one write through the whole system, and lists the rules a change must keep.

Plan on reading about 6,000 lines of C. Every function named here exists; `grep -n 'name(' */*.c` finds it.

## Contents

- [1. Map](#1-map)
- [2. Build, test, and a first lab](#2-build-test-and-a-first-lab)
- [3. Reading order](#3-reading-order)
- [4. One write, end to end](#4-one-write-end-to-end)
- [5. Replication, step by step](#5-replication-step-by-step)
- [6. wirebus internals](#6-wirebus-internals)
- [7. chrono and fmdsp](#7-chrono-and-fmdsp)
- [8. Invariants and the tests that hold them](#8-invariants-and-the-tests-that-hold-them)
- [9. More labs](#9-more-labs)
- [10. Where to make a change](#10-where-to-make-a-change)

## 1. Map

```
fmdsp    standalone: fixed-point FM synth, no dependency
wirebus  UDP transport: framing, jitter buffer, SACK, deadline retry, XOR FEC
semfs    WAL + index + 9P + N-node sync (uses wirebus)
chrono   process tracer that can log a run into a semfs WAL (uses semfs)
```

Style, everywhere: C11 with a C99 fallback, POSIX only, no heap on hot paths (all state in fixed arrays sized by macros in the headers), single-threaded, every function returns `bool` or an enum, and bad input is rejected before anything is changed.

## 2. Build, test, and a first lab

```sh
make test                      # every module, stops at the first failure
make test WERROR=-Werror       # what the verification runs use
make -C semfs stress           # 2000 random N-node merge runs (~2 min)
```

First lab: three sync nodes on one machine, no FUSE or 9P client needed. Node C only knows B, yet receives what A wrote.

```sh
make -C semfs semfsd && make -C chrono chrono
mkdir -p /tmp/ef-lab && cp semfs/semfsd chrono/chrono /tmp/ef-lab && cd /tmp/ef-lab
(umask 077 && head -c 32 /dev/urandom > sync.key)
./chrono run --wal a.wal -- uname -a          # one record in A's WAL
./semfsd --wal a.wal --socket a.sock --sync-port 31001 --sync-session 101 \
  --sync-key sync.key --sync-peer 127.0.0.1:31002 --sync-peer-session 102 & A=$!
./semfsd --wal b.wal --socket b.sock --sync-port 31002 --sync-session 102 \
  --sync-key sync.key --sync-peer 127.0.0.1:31001 --sync-peer-session 101 \
  --sync-peer 127.0.0.1:31003 --sync-peer-session 103 & B=$!
./semfsd --wal c.wal --socket c.sock --sync-port 31003 --sync-session 103 \
  --sync-key sync.key --sync-peer 127.0.0.1:31002 --sync-peer-session 102 & C=$!
sleep 2; kill $A $B $C; wait
for n in a b c; do ./semfsd --wal $n.wal --members; done   # same origin, writes 1, on all three
cd / && rm -rf /tmp/ef-lab
```

## 3. Reading order

Read bottom up. Each step only depends on the ones before it.

| Step | File | Start with | What to take away |
|---|---|---|---|
| 1 | `semfs/wal.h` | the header comment and `enum` | Record layout: v1 header 28 bytes, v2 48 bytes (origin, oseq, lamport), big-endian, CRC-32 (IEEE polynomial, slicing-by-8) over everything except the CRC field |
| 2 | `semfs/wal.c` | `head_parse`, `scan_fd`, `sf_wal_open`, `sf_wal_append_stamped` | One parser for append, scan and read. What counts as a torn tail (repairable) and what counts as corruption (refuse to open) |
| 3 | `semfs/index.h` | `SfIndex` | Every arena and its limit. The version vector (`origins`, `vv`, `retired`) lives here |
| 4 | `semfs/index.c` | `sf_index_apply`, `sf_index_can_apply`, `append_apply`, `sf_index_commit` | Replay and live writes run the same `sf_index_apply`. Preflight, then append, then apply |
| 5 | `semfs/index.c` | `sf_index_commit_remote`, `stamp_newer`, `droppable`, `log_horizon` | Merge of peer records: dots, last-writer-wins, tombstone GC |
| 6 | `semfs/p9.c` | `sf_p9_handle`, then `handle_walk`, `handle_write` | 9P messages turned into index calls |
| 7 | `semfs/sync.c` | `sf_sync_pack_fragment`, `sf_sync_rx_apply` | WAL records cut into 20-byte-header fragments and put back together |
| 8 | `semfs/auth.c` | `sf_auth_init`, `sf_auth_seal`, `sf_auth_open` | Per-link keys, encrypt-then-MAC, replay window |
| 9 | `wirebus/transport.h`, `transport.c` | `wb_send`, `wb_receive`, `wb_play` | Real-time delivery with a deadline |
| 10 | `semfs/semfsd.c` | `main`, `run_daemon`, `sync_service`, `tx_step`, `sync_rx_play` | How everything is wired into one `poll` loop |

The tests are the best examples of each API: `test_wal.c`, `test_index.c`, `test_sync.c` (`make_node`, `offer`), `test_converge.c` (random runs against an oracle).

## 4. One write, end to end

A 9P client writes `hello` to `/notes/a`.

1. `run_daemon` polls the listen socket, the UDP socket and up to `SF_DAEMON_CLIENTS` client sockets. `accept_clients` gives the connection a fixed slot with its own buffers and `SfP9Session`.
2. `client_read` collects bytes until a whole frame is in (the 4-byte size comes first). `client_process_frame` passes it to `sf_p9_handle`, which dispatches to `handle_write`.
3. `handle_write` calls `sf_index_write` with `pwrite` semantics (overwrite at the offset, zero-fill holes). It builds the new value and calls `sf_index_commit` with key `p/notes/a`.
4. `sf_index_commit`:
   - refuses if this node is frozen (a fresh node that has not caught up), retired, or the record cannot fit (`sf_index_can_apply`, plus a free origin slot);
   - stamps the record with this node's origin, the next oseq and `lamport + 1`;
   - `append_apply`: `sf_wal_append_stamped` writes the record with one `writev`, then `sf_index_apply` applies it. If apply ever failed after the append, the record is truncated away again, so the WAL never holds what replay would reject;
   - `sf_wal_sync`: `fsync`, or `F_FULLFSYNC` on macOS (`sf_wal_durable`).
5. The reply goes back through `client_write`. Only now does the client see success, and the data is on disk.

The index after step 4: a slot in `slots[]`, key bytes in `keys[]`, value bytes in `values[]`, found again by an FNV-1a open-addressing hash with at most half the buckets used.

## 5. Replication, step by step

Every node runs the same loop for each peer (a *link*).

**Sending** (`tx_step`, every 2.5 ms):

1. `make_durable`, when the next record is not on disk yet: nothing leaves the node before it is, so a crash cannot take back a stamp a peer has seen.
2. `sf_wal_read` gets the next record for this link (`link->next_seq`), and `sf_sync_pack_fragment` cuts it into fragments of at most 1000 record bytes plus a 20-byte header, one fragment per tick. With nothing to send, the payload is a heartbeat (`encode_heartbeat`: WAL tip plus one `(origin, n, lamport)` snapshot per known origin, used for GC).
3. `link_send` → `wb_send` adds the `wirebus` header and, every K packets, an XOR parity packet. If the 32-bit sequence ran out, a fresh stream is started.
4. `send_udp` → `sf_auth_seal`: ChaCha20 with nonce `epoch || counter`, then HMAC-SHA256, keys derived per (sender, receiver).

**Receiving** (`handle_udp`, then `sync_service` → `sync_rx_play`):

1. `sf_auth_open` checks the tag in constant time, rejects old epochs and replayed counters, decrypts.
2. `wb_receive` puts the packet in the jitter buffer (or rebuilds a lost one from parity); `wb_sack` answers with a selective ACK; the sender's `wb_retry` resends what is missing if it can still arrive before its playout deadline.
3. `wb_play` releases packets in order at their scheduled time, or reports a gap.
4. `sf_sync_rx_apply` reassembles fragments; `apply_record` parses the record and calls `sf_index_commit_remote`, which:
   - skips a dot it already has (`vv[origin] >= oseq`), refuses a gap, refuses its own origin coming back;
   - applies the record if `(lamport, origin)` is newer than the key's current stamp, otherwise logs it as a NOOP so the version vector stays gap-free;
   - appends it to the local WAL with the original stamp, so it is forwarded to the other links (this is how C gets A's writes through B).
5. On a gap, a playout hole, or a heartbeat showing records not merged yet, `request_resend` asks the peer to restart that link at `agreed + 1`.

**Catch-up** (`bulk_connect`, `bulk_send`, `bulk_receive`). When a link is more than 1000 records behind and the nodes share a key, the sender opens a TCP connection to the same port number. The receiver answers the hello with `agreed + 1`, the sender streams sealed payloads from there, and each one goes through the same `merge_payload` as a `wirebus` payload. When the stream ends or fails, `bulk_close` calls `request_resend` and `wirebus` takes over. A good exercise: run `test_catch_up` in `test_daemon.c` and read the two timings it prints.

**Garbage collection.** A deleted key leaves a tombstone. `update_horizon` computes H, the oldest Lamport value every node is known to have passed, from the gossiped snapshots. Tombstones older than H can be dropped. The H in use is logged as a `HORIZON` record first, so a replay drops exactly the same tombstones. A dead node holds H back until an operator runs `semfsd --retire` (section "Retire" in [semfs/DESIGN.md](../semfs/DESIGN.md)).

## 6. wirebus internals

`wirebus` moves a stream of fixed-interval packets (one every T = 2.5 ms here) and plays them out after a small, adaptive delay. It does not guarantee delivery: a packet that cannot arrive before its deadline is reported as a gap. semfs adds its own resend on top.

- `wb_send`: header (version, type, session, seq), optional XOR parity over a group of K packets, entry in the pending ring for retries.
- `wb_receive` → `data_in` / `parity_in`: window checks, duplicate detection, XOR recovery with rollback when the result is not valid.
- `adapt`, `adjust_target`: jitter buffer depth from measured arrival jitter, between per-profile limits.
- `wb_sack` / `wb_ack`: 64-bit selective ACK mask, RTT samples, p95.
- `wb_retry` with `playout_limit` and `eligible`: resend only if `age + RTT95 + 1 ms` still fits before the receiver plays that slot.
- `expired`: one second without a valid packet closes the receive stream; the owner (semfsd) opens a new one.

`probe.c` is a measuring tool on top of the same API; `mesh.sh` runs it across three machines.

## 7. chrono and fmdsp

**chrono** (`chrono_main.c`): `fork` + `execvp`, ignore `SIGINT`/`SIGQUIT` while waiting (like `time(1)`), record START, EXIT and RESOURCE (`getrusage`) events in a fixed ring (`chrono.c`). With `--wal`, `chrono_wal_write` stores the whole run as one record `p/chrono/<start_seconds>-<pid>` through `sf_index_commit`, so a run is never half-stored.

**fmdsp** (`fmdsp.c`): six operators in three modulator to carrier pairs, phase accumulators in 32-bit integers, a 65-entry quarter-wave sine table with integer interpolation, linear attack/release envelope. No floating point, so the output is bit-identical everywhere (`test_fmdsp.c` checks golden checksums). `FmdspLive` hands parameters to the audio thread through relaxed atomic loads and stores.

## 8. Invariants and the tests that hold them

| Invariant | Why | Test |
|---|---|---|
| The WAL never holds a record that replay rejects | Otherwise the node cannot restart | `test_gc.c` (full origin table), `test_index.c` (capacity preflight) |
| Only a torn tail is ever cut; damage followed by data refuses to open | Never silently drop acknowledged writes | `test_wal.c` |
| Nothing is sent before it is fsynced | A peer must never see a stamp the sender could lose | `make_durable` in `semfsd.c`, `test_daemon.c` restarts |
| Each origin's records arrive gap-free, applied once | Version vectors stay meaningful | `test_sync.c`, `test_converge.c` |
| All nodes end with the same content | Last-writer-wins on `(lamport, origin)` is a total order | `test_converge.c` (oracle), `make stress` |
| A tombstone is dropped only below a horizon all nodes passed | A late older write must not resurrect a key | `test_gc.c`, `test_converge.c` |
| No two links share a key/nonce; replays are rejected | ChaCha20 keystream reuse leaks plaintext | `test_auth.c` |
| Bytes from a peer or a 9P client never cause out-of-bounds access or undefined behaviour | Every network input is untrusted, including from a peer that holds the key | `test_fuzz.c` under ASan/UBSan |
| Replay of the same WAL gives the same index | The index is only a cache of the WAL | every test that reopens a WAL |

## 9. More labs

- **Sanitizers:** `make clean && make test CC="cc -fsanitize=address,undefined -fno-sanitize-recover=all -g"`.
- **Old compilers:** `make test STD=-std=c99`; on glibc older than 2.17 add `LDLIBS=-lrt`.
- **Partition and heal:** in the lab above, start A and C alone (each with its own record from `chrono run`), stop them, then start all three. `--members` on every node lists both origins.
- **Pause a node:** `kill -STOP` one daemon for two seconds, then `kill -CONT`. The receive stream closes, reopens, and a resend catches up (`test_daemon.c` does this).
- **Look at a WAL:** records are plain bytes. `xxd a.wal | head` shows the `SFW1` magic and the header fields described in [semfs/DESIGN.md](../semfs/DESIGN.md).
- **Bigger index:** `make -C semfs bench CPPFLAGS="-DSF_INDEX_MAX_ENTRIES=65536 -DSF_INDEX_VALUE_BYTES=67108864"`, then `./bench 60000 256`.

## 10. Where to make a change

| To change | Touch | Also update |
|---|---|---|
| WAL record format or a new op | `wal.h`, `wal.c` (`head_parse`), `index.c` (`sf_index_apply`) | `test_wal.c`, format table in `semfs/DESIGN.md`. Old WALs must still open |
| Merge or conflict rules | `index.c` (`sf_index_commit_remote`, `stamp_newer`) | `test_sync.c`, `test_converge.c`, run `make stress` |
| GC | `index.c` (`droppable`, `log_horizon`), `semfsd.c` (`update_horizon`) | `test_gc.c` |
| A 9P message | `p9.c` | `test_p9.c` |
| Sync wire format (fragment, resend, heartbeat) | `sync.c`, `semfsd.c` | `test_sync.c`, `test_daemon.c` |
| Crypto | `auth.c` | `test_auth.c` vectors. Get a second review |
| Daemon options | `semfsd.c` (`parse_options`) | README option table |
| Transport behavior | `wirebus/transport.c` | `test_transport.c`, re-run `probe` on a real network |
| Capacity limits | macros at the top of `index.h`, `wal.h`, `semfsd.c` | README "Capacity" |

Before sending a patch, follow [CONTRIBUTING.md](../CONTRIBUTING.md).
