# Walkthrough

For engineers who read, change or review etherforge. The README says what the project does; [semfs/DESIGN.md](../semfs/DESIGN.md) specifies formats and protocols. This document gives a reading order, follows one write through the system, and lists the rules a change must keep.

Every function named here exists; `grep -n 'name(' semfs/*.c` finds it.

## Contents

- [1. Map](#1-map)
- [2. Build, test, and a first lab](#2-build-test-and-a-first-lab)
- [3. Reading order](#3-reading-order)
- [4. One write, end to end](#4-one-write-end-to-end)
- [5. Replication, step by step](#5-replication-step-by-step)
- [6. Invariants and the tests that hold them](#6-invariants-and-the-tests-that-hold-them)
- [7. More labs](#7-more-labs)
- [8. Where to make a change](#8-where-to-make-a-change)

## 1. Map

```
wal.c        the log on disk
index.c      what the log says: paths, versions, sessions, merge, GC
p9.c, nfs.c  protocols, turned into index calls
sync.c       records to and from the peers, over TCP (auth.c: keys and frames)
semfsd.c     the daemon: options, clients, one poll loop (priv.c: giving up root)
semfs_fuse.c a FUSE mount, a client of the daemon through p9_client.c
```

Style everywhere: C11 with a C99 fallback, POSIX only, no heap on hot paths (all state in fixed arrays sized by macros in the headers), single-threaded, every function returns `bool` or an enum, and bad input is rejected before anything is changed.

## 2. Build, test, and a first lab

```sh
make test                      # builds and runs everything
make test WERROR=-Werror       # what the verification runs use
make -C semfs stress           # 2000 random N-node merge runs (~2 min)
```

First lab: three sync nodes on one machine, no FUSE or 9P client needed. Node C only knows B, yet receives what A wrote.

```sh
make -C semfs semfsd bench_mount
mkdir ~/ef-lab && cp semfs/semfsd semfs/bench_mount ~/ef-lab && cd ~/ef-lab
(umask 077 && head -c 32 /dev/urandom > sync.key)
./semfsd --wal a.wal --socket a.sock --sync-port 31001 --sync-session 101 \
  --sync-key sync.key --sync-peer 127.0.0.1:31002 --sync-peer-session 102 & A=$!
./semfsd --wal b.wal --socket b.sock --sync-port 31002 --sync-session 102 \
  --sync-key sync.key --sync-peer 127.0.0.1:31001 --sync-peer-session 101 \
  --sync-peer 127.0.0.1:31003 --sync-peer-session 103 & B=$!
./semfsd --wal c.wal --socket c.sock --sync-port 31003 --sync-session 103 \
  --sync-key sync.key --sync-peer 127.0.0.1:31002 --sync-peer-session 102 & C=$!
sleep 3; ./bench_mount --p9 a.sock   # creates and deletes files on A
sleep 1; kill $A $B $C; wait
for n in a b c; do ./semfsd --wal $n.wal --members; done   # the same writers and cut on all three
cd && rm -r ~/ef-lab
```

## 3. Reading order

Read bottom up. Each step depends only on earlier ones.

| Step | File | Start with | What to take away |
|---|---|---|---|
| 1 | `semfs/wal.h` | the header comment and `enum` | Record layout: v1 header 28 bytes, v2 48 bytes (origin, oseq, lamport), big-endian, CRC-32 (IEEE polynomial, slicing-by-8) over everything except the CRC field |
| 2 | `semfs/wal.c` | `head_parse`, `scan_fd`, `sf_wal_open`, `sf_wal_append_stamped` | One parser for append, scan and read. What counts as a torn tail (repairable) and what counts as corruption (refuse to open) |
| 3 | `semfs/index.h` | `SfIndex` | Every arena and its limit. The version vector (`origins`, `vv`, `retired`) lives here |
| 4 | `semfs/index.c` | `sf_index_apply`, `sf_index_can_apply`, `append_apply`, `sf_index_commit` | Replay and live writes run the same `sf_index_apply`. Preflight, then append, then apply |
| 5 | `semfs/index.c` | `sf_index_commit_remote`, `stamp_newer`, `droppable`, `log_horizon` | Merge of peer records: dots, last-writer-wins, tombstone GC |
| 6 | `semfs/p9.c` | `sf_p9_handle`, then `handle_walk`, `handle_write` | 9P messages turned into index calls |
| 7 | `semfs/auth.c` | `sf_auth_init`, `sf_auth_seal`, `sf_auth_open` | Keys per connection, encrypt-then-MAC, the frame counter as nonce |
| 8 | `semfs/sync.c` | the header comment of `sync.h`, then `sf_sync_service` | Handshake, version vectors, what is sent and what is passed over |
| 9 | `semfs/semfsd.c` | `main`, `daemon_init`, `run_daemon` | How everything is wired into one `poll` loop |

The tests show each API in use: `test_wal.c`, `test_index.c`, `test_sync.c` (`make_node`), `test_converge.c` (random runs against an oracle).

## 4. One write, end to end

A 9P client writes `hello` to `/notes/a`.

1. `run_daemon` polls the listen sockets, the sync connections and up to `SF_DAEMON_CLIENTS` client sockets. `accept_clients` gives the connection a fixed slot with its own buffers and `SfP9Session`.
2. `client_read` collects bytes until a whole frame is in (the 4-byte size comes first). `client_process_frame` passes it to `sf_p9_handle`, which dispatches to `handle_write`.
3. `handle_write` calls `sf_index_write` with `pwrite` semantics (overwrite at the offset, zero-fill holes). It builds the new value and calls `sf_index_commit` with key `p/notes/a`.
4. `sf_index_commit`:
   - refuses if this node is frozen (a fresh node that has not caught up), retired, or the record cannot fit (`sf_index_can_apply`, plus a free origin slot);
   - stamps the record with this node's origin, the next oseq and `lamport + 1`;
   - `append_apply`: `sf_wal_append_stamped` writes the record with one `writev`, then `sf_index_apply` applies it. If apply fails after the append, the record is truncated, so the WAL never holds what replay would reject;
   - `sf_wal_sync`: `fsync`, or `F_FULLFSYNC` on macOS (`sf_wal_durable`).
5. `client_write` sends the reply. Only now does the client see success, and the data is on disk.

The index after step 4: a slot in `slots[]`, key bytes in `keys[]`, value bytes in `values[]`, found again by an FNV-1a open-addressing hash with at most half the buckets used.

## 5. Replication, step by step

Every node dials each peer (a *link*) and sends its log on that connection; the peer does the same the other way. `sf_sync_service` runs once per pass of the daemon loop and never blocks.

Connecting: the dialer sends a hello with its session id, WAL format and a nonce. The listener answers with its own nonce and, sealed, its version vector: for each origin, the number of the last write it holds. The dialer proves its key with one sealed frame.

Sending:

1. The link's position is moved to the first record the peer may lack: the end of the log when the peer's vector covers ours, a remembered position when it covers that, otherwise the start.
2. `make_durable`, when the next record is not on disk yet: nothing leaves the node before it is, so a crash cannot take back a stamp a peer has seen.
3. Records come from `sf_wal_read` in log order. Those whose dot the peer's vector covers are passed over; the others are packed into a frame and sealed by `sf_auth_seal`.
4. When there is something new to say, or 5 seconds have passed, a heartbeat follows: position, whether this is the whole log, and one `(origin, writes, lamport)` snapshot per known node, used for GC.

Receiving:

1. `sf_auth_open` checks the tag in constant time, then decrypts. A frame that does not verify closes the connection.
2. Each record is parsed and given to `sf_index_commit_remote`, which:
   - skips a dot it already has (`vv[origin] >= oseq`), refuses a gap, refuses its own origin coming back;
   - applies the record, or logs it as a NOOP when it loses to a newer one, so the version vector stays gap-free;
   - appends it to the local WAL with the original stamp, so it is forwarded to the other links (this is how C gets A's writes through B).
3. A heartbeat is answered with the current version vector.

A broken connection needs no repair: the next one starts from the vector the peer reports then.

Garbage collection: a deleted key leaves a tombstone. `update_horizon` computes H, the oldest Lamport value every node is known to have passed, from the gossiped snapshots. Tombstones older than H can be dropped. The H in use is first logged as a `HORIZON` record, so replay drops exactly the same tombstones. A dead node holds H back until an operator runs `semfsd --retire` (section "Retire" in [semfs/DESIGN.md](../semfs/DESIGN.md)).

## 6. Invariants and the tests that hold them

| Invariant | Why | Test |
|---|---|---|
| The WAL never holds a record that replay rejects | Otherwise the node cannot restart | `test_gc.c` (full origin table), `test_index.c` (capacity preflight) |
| Only a torn tail is ever cut; damage followed by data refuses to open | Never silently drop acknowledged writes | `test_wal.c` |
| Nothing is sent before it is fsynced | A peer must never see a stamp the sender could lose | `make_durable` in `sync.c`, `test_durable.c`, `test_daemon.c` restarts |
| Each origin's records arrive gap-free, applied once | Version vectors stay meaningful | `test_sync.c`, `test_converge.c` |
| All nodes end with the same content | Last-writer-wins on `(lamport, origin)` is a total order | `test_converge.c` (oracle), `make stress` |
| A tombstone is dropped only below a horizon all nodes passed | A late older write must not resurrect a key | `test_gc.c`, `test_converge.c` |
| No two connections share a key/nonce; replays are rejected | ChaCha20 keystream reuse leaks plaintext | `test_auth.c`, `test_sync.c` |
| Bytes from a peer or a 9P client never cause out-of-bounds access or undefined behaviour | Every network input is untrusted, including from a peer that holds the key | `test_fuzz.c` under ASan/UBSan |
| Replay of the same WAL gives the same index | The index is only a cache of the WAL | every test that reopens a WAL |

## 7. More labs

- Sanitizers: `make clean && make test CC="cc -fsanitize=address,undefined -fno-sanitize-recover=all -g"`.
- Old compilers: `make test STD=-std=c99`; on glibc older than 2.17 add `LDLIBS=-lrt`.
- Partition and heal: in the lab above, stop B, write a file on A and another on C, then start B again. Both files reach every node.
- Break the network: `sh semfs/soak.sh 60` runs three nodes behind proxies that cut, damage and hang their streams while nodes are killed, then compares every file.
- Look at a WAL: records are plain bytes. `xxd a.wal | head` shows the `SFW1` magic and the header fields described in [semfs/DESIGN.md](../semfs/DESIGN.md).
- Bigger index: `make -C semfs bench`, then `semfs/bench 60000 256`; a third argument caps the index memory in bytes.

## 8. Where to make a change

| To change | Touch | Also update |
|---|---|---|
| WAL record format or a new op | `wal.h`, `wal.c` (`head_parse`), `index.c` (`sf_index_apply`) | `test_wal.c`, format table in `semfs/DESIGN.md`. Old WALs must still open |
| Merge or conflict rules | `index.c` (`sf_index_commit_remote`, `stamp_newer`) | `test_sync.c`, `test_converge.c`, run `make stress` |
| GC | `index.c` (`droppable`, `log_horizon`), `sync.c` (`update_horizon`) | `test_gc.c` |
| A 9P message | `p9.c` | `test_p9.c` |
| Sync protocol | `sync.c` | `test_sync.c`, `test_daemon.c`, `semfs/DESIGN.md`; change the version in the hello |
| Crypto | `auth.c` | `test_auth.c` vectors. Get a second review |
| Daemon options | `semfsd.c` (`parse_options`) | README option table, `semfsd.8` |
| Capacity limits | macros at the top of `index.h`, `wal.h`, `semfsd.c` | README "Capacity" |

Before sending a patch, follow [CONTRIBUTING.md](../CONTRIBUTING.md).
