# semfs: offline-first cross-OS semantic and graph filesystem

English | [Bahasa Indonesia](DESIGN.id.md)

## Goal

`semfs` provides a single cross-OS virtual workspace (`~/brain`) for files, metadata, and graph relations. Data stays readable and writable while a remote node or the Wi-Fi network is down. Inter-node sync uses `wirebus` v2 as a transport pipe, not as the store of truth.

## Limits and guardrails

- The storage and index core is written in C11 with no external dependencies and no heap allocation on the packet/replay path.
- The mount layer is separate from the storage core.
- Nothing here installs packages or changes system or firewall configuration.
- `wirebus` v2 (P1/P2) is frozen; P3 FEC interleaving stays an optional backlog item.
- `wirebus` itself provides no authentication or encryption. `semfsd --sync-key` seals every datagram on top of it (see [Sync security](#sync-security)); without a key, use it only on a LAN or a trusted overlay.
- The wire representation uses explicit widths and big-endian; no pointers or ABI padding.

## Layer architecture

| Layer | Responsibility | Status |
|---|---|---|
| Local WAL | Append-only operation log, CRC, monotonic order, replay and tail repair | Done: `wal.c` |
| Graph/index | Mapping of nodes, virtual paths, edges, and versions from WAL replay | Done: `index.c` |
| Sync engine | WAL records to N peers over `wirebus`, version vectors, offline resume | Done: `sync.c`, `semfsd.c` |
| Mount/local API | 9P, FUSE, NFS loopback | 9P over `AF_UNIX` (`semfsd`) and FUSE3 (`semfs_fuse`) done; NFS not implemented |
| Blob store | Large file contents outside the WAL, referenced by nodes | Not implemented: values live in the WAL, up to `SF_WAL_VALUE_MAX` |

## Prototype WAL format

A WAL record is a big-endian header (28 bytes for v1, 48 bytes for v2) followed by key and value:

| Offset | Size | Field | Rule |
|---:|---:|---|---|
| 0 | 4 | magic | ASCII `SFW1` |
| 4 | 1 | version | `1` (old) or `2` |
| 5 | 1 | op | `1` PUT, `2` DELETE; v2 also `3` NOOP, `4` IDENT, `5` HORIZON, `6` RETIRE |
| 6 | 2 | flags | must be `0` |
| 8 | 8 | seq | starts at 1, always strictly increasing |
| 16 | 4 | key_len | PUT/DELETE 1..1024; NOOP/IDENT/HORIZON/RETIRE 0 |
| 20 | 4 | value_len | PUT 0..`SF_WAL_VALUE_MAX` (default 65536); RETIRE exactly 12 (`origin` u32 + `oseq` u64); others 0 |
| 24 | 4 | crc32 | CRC-32 IEEE over the whole header except this field, the key, and the value |
| 28 | 4 | origin | v2: id of the writing node (dot part 1) |
| 32 | 8 | oseq | v2: per-origin write number, contiguous from 1 (dot part 2) |
| 40 | 8 | lamport | v2: Lamport timestamp |
| 28/48 | key_len | key | key bytes |
| … | value_len | value | value bytes |

v1 records are read as origin `0`, `oseq = lamport = seq`, so old WALs still open without migration. The CRC uses slicing-by-8 (Kounavis & Berry 2005) and assembles bytes explicitly, so the result is the same on every endianness without unaligned loads.

Semantics:

- The writer only appends records at the end of the file; `next_seq = last_seq + 1`.
- `seq` is the local log number, not the `wirebus` packet number.
- `sf_wal_open` holds a POSIX write lock (`fcntl F_SETLK`) over the whole file, so a second process (e.g. `chrono --wal` while `semfsd` is running) fails closed. Within one process, a dev/inode registry rejects a second `SfWal` before `open()`, because a POSIX lock is released when *any* fd to that file is closed.
- `sf_wal_read` keeps up to `SF_WAL_CURSORS` (16) (seq, offset) cursors and resumes from the nearest one at or before the requested seq, so each sync link and resend reads sequentially in O(1) amortized even when links sit at different positions. Append writes header+key+value with a single `writev` at the file offset, which open, truncate and a failed append leave at `valid_end` (no `lseek` per record); replay reads the log through a 320 KiB window, and `sf_wal_read` through its own 128 KiB window, one `pread` per window. Bytes below `valid_end` never change, and open, truncate and close drop the window.
- `fsync`: user writes (`sf_index_write`, used by 9P/FUSE) are flushed before success is returned, via `sf_wal_durable`: `F_FULLFSYNC` on Darwin (`fsync` there does not empty the disk cache; Apple's man fsync(2)), `fsync` on other systems. Records from peers are not fsynced per record, but `semfsd` fsyncs the WAL before any packet (record or heartbeat) is sent, so a crash never takes back a dot or Lamport value a peer has already seen.
- `DELETE` is written as a tombstone with an empty value.
- Replay validates magic, version, lengths, seq order, and CRC before calling the callback.
- Only a torn tail is truncated, and only when opening with `repair_tail=true`: an incomplete header, a record running past EOF, a record with a bad CRC followed only by zeros up to EOF (the last record, or an extent not yet flushed when power failed between appends without `fsync`), or a remainder of the file that is all zeros. A damaged record still followed by non-zero data, and a record with a correct CRC but a decreasing `seq`, count as corruption: the open fails and nothing is truncated. Without `repair_tail`, a torn tail also makes the open fail.
- This prototype does not yet snapshot or compact the WAL file (tombstones in the *index* are GCed, see below).

## Virtual directory and graph index

The index (`SfIndex`) is built from WAL replay by `sf_index_load`. All index memory lives in a fixed arena inside `SfIndex` (no heap); pointers returned by lookup/listing/tag/edge are borrowed from the arena until the next mutation.

WAL key namespace:

| Key | Meaning | Value |
|---|---|---|
| `p` + `/path` | Virtual node/path | content/metadata bytes |
| `t` + `/path` + NUL + `tag` | Node tag | optional, empty in the prototype |
| `e` + `/from` + NUL + `/to` | Directed graph edge | optional, empty in the prototype |
| `d` + `/path` | Explicit directory (`mkdir`), so empty directories persist | empty |

Rules:

- Paths must be absolute, with no NUL, no `//`, no `.`/`..` segments, and no trailing slash except `/`.
- `PUT` creates or updates an entry; `DELETE` kills the slot. Dead slots (and their key bytes) are compacted when the slot table or key arena is full, so create/remove churn does not exhaust capacity.
- `seq` must be greater than `index.last_seq`; duplicates/out-of-order records are rejected without changing state.
- Keys with an invalid namespace/format are rejected.
- Virtual directories are derived from the path prefixes of live nodes and from `d` keys; listing returns direct children, merges duplicate names into a directory when needed, and is sorted lexicographically.
- Query API: `sf_index_lookup`, `sf_index_list`, `sf_index_tags`, `sf_index_edges`, `sf_index_backlinks`.
- When the WAL is opened with `repair_tail=true`, the damaged tail is truncated before replay; the index must be rebuilt from the repaired WAL.
- The value arena is compacted in place when full, so repeated updates reuse space. `sf_index_commit` checks capacity/validity (`sf_index_can_apply`) before the WAL append, so every logged record can always be replayed. There is no snapshot or recursive subtree delete yet. Capacities are fixed at compile time (`SF_INDEX_MAX_ENTRIES` default 4096, `SF_INDEX_KEY_BYTES` 256 KiB, `SF_INDEX_VALUE_BYTES` 4 MiB) and can be overridden through `CPPFLAGS`.
- Namespace operations: `sf_index_create` (file or directory; fails if the path already exists), `sf_index_remove` (directory must be empty; deletes the `p` and/or `d` key), `sf_index_rename` (file or empty directory; the target may be replaced if it is the same kind and a target directory is empty). Rename writes a PUT of the new name, then a DELETE of the old name: a crash in between leaves two names, never zero. Non-empty directories are not renamed (`busy_dir`); the FUSE adapter answers `EXDEV` so `mv` copies and then deletes.

## Mapping to `wirebus` v2

- One `wirebus` stream per peer and direction, identified by the sending node's session id.
- A WAL record is the replication unit. Each link replays the sender's WAL in order; the receiver merges by dot `(origin, oseq)`, so duplicates are free, and asks for a resend from `agreed + 1` when it sees a gap (see N-node replication).
- The `wirebus` payload is 1184 bytes (1182 with XOR); records are split into fragments with a 20-byte header (see WAL sync).
- `wirebus` handles the jitter buffer, SACK, retry deadline, and XOR FEC. `semfs` handles ordering, dedup and resend.
- The WAL is never compacted: records stay forever, which is what lets a node that was offline catch up from any point.
- Each node holds the whole WAL and the replayed index; reads stay local while peers are unreachable.
- Conflicts: last-writer-wins per key on `(lamport, origin)`.

## 9P core protocol

`p9.h`/`p9.c` provide a deterministic 9P2000 message handler on top of `SfWal` + `SfIndex`; the socket around it belongs to `semfsd`. All messages use little-endian as 9P requires, output buffers belong to the caller, and the fid table is fixed (`SF_P9_MAX_FIDS`).

Supported messages: `Tversion`/`Rversion` (`9P2000`), `Tattach`/`Rattach` (root `/`, no auth), `Twalk`/`Rwalk`, `Topen`/`Ropen`, `Tread`/`Rread`, `Twrite`/`Rwrite`, `Tstat`/`Rstat`, `Tclunk`/`Rclunk`, `Tflush`/`Rflush`, `Tcreate`/`Rcreate` (file, or directory when `perm` contains `DMDIR`; the fid becomes the new open file), `Tremove`/`Rremove` (the fid is always clunked, directories must be empty), `Twstat`/`Rwstat` (rename within the same directory through the `name` field, resize through `length`; mode/time/uid are accepted without being stored, changing the `DMDIR` bit is rejected). `Tauth` and other types are returned as `Rerror`; there is no silent fallback.

Mapping to the index:

- A fid stores an absolute path and open mode; walk builds the path from components and verifies that the virtual node/directory exists through `sf_index_exists`. Following walk(5): at most 16 names, `newfid == fid` moves that fid itself, a failure on the first name yields `Rerror`, a failure on a later name yields a short `Rwalk`.
- `Tversion` starts a new session: all fids are closed and msize is renegotiated. `Twstat` is all-or-nothing: the rename is checked before the truncate.
- `p` nodes map to files whose content is the value; virtual directories from path prefixes are listed through `sf_index_list` and sorted lexicographically.
- `Tread` on a file reads a slice of the value at the offset; `Tread` on a directory returns a sequence of 9P stat entries.
- `Twrite` follows `pwrite` semantics: overwrite at the offset, extend past the end, fill holes with zeros; maximum final size `SF_WAL_VALUE_MAX` (default 64 KiB). `Topen` with `OTRUNC` empties the file through `sf_index_truncate`. Everything goes through `sf_index_commit` (preflight → WAL → index) and then `fsync`.
- Replies are limited by the negotiated `msize`. Directory `Tread` returns only whole stat entries; the offset must be on an entry boundary.
- `Tstat` fills in qid, mode (`DMDIR|0755` or `0644`), file length, basename, and uid/gid `semfs`. The qid path is the 64-bit FNV-1a hash of the path.
- `t` tags and `e` edges are not yet projected as virtual files in 9P; graph access stays through the index API. A read-only projection (for example a `.graph/` directory) is deferred.

Prototype limits: one session per `SfP9Session`, no xattr/lock/symlink yet.

### Local socket listener

`p9_server.h`/`p9_server.c` provide `sf_p9_listen`: a listening `AF_UNIX`/`SOCK_STREAM` socket that is owner-only (`0600`) from the first instant (created under `umask 077`, no window before a `chmod`). A stale socket at the path is replaced; any other file is left alone and the call fails. `semfsd` does the framing: fixed `SF_P9_MAX_MSG` buffers per client slot, nonblocking partial reads and writes, `EINTR`, frames `< 7` bytes or larger than `SF_P9_MAX_MSG`/`msize` close the connection, and EOF on a frame boundary closes it cleanly. Each connection gets a new 9P session; a failed client never stops the others.

## NFS / FUSE fallback

`fallback.h`/`fallback.c` are a neutral adapter holding `SfMount` with `lookup`, `info`, `read`, `list`, and `write` operations on `SfIndex`/`SfWal`. NFS/FUSE adapters call this interface instead of writing the WAL format directly. `test_mount.c` tests info/read/list/write and WAL persistence after reopen and needs no FUSE headers, so it runs on every platform.

`semfs_fuse.c` is a real high-level FUSE3 adapter for the `semfs` virtual directory:

- `getattr`, `readdir`, `open`, `read`, `write`, `truncate`, `utimens` (no-op) use `SfMount`; `readdir` sends the whole listing with offset 0. The FUSE loop is forced single-threaded (`-s`) because the WAL/index are not thread-safe.
- `write` follows the same `pwrite` semantics; `truncate` uses `sf_index_truncate` (prefix/zero-fill). `create`, `mkdir`, `unlink`, `rmdir`, `rename` (flags `RENAME_NOREPLACE`/`RENAME_EXCL` supported, other flags `EINVAL`) use the index namespace operations; `chmod`/`chown`/`utimens` are accepted without being stored so that `cp -p` and the copy fallback of `mv` succeed. `xattr` and symlinks are not implemented yet and fail closed through FUSE's default errors.
- File/directory modes: files `0644`, directories `0755`; uid/gid of the calling process; no heap in hot-path callbacks.
- Build: `make semfs_fuse` uses `pkg-config fuse3` (macOS: macFUSE; FreeBSD: `pkg install fusefs-libs3`; Debian/Ubuntu: `apt install libfuse3-dev`). Without it the target prints a skip message; `make test` does not need it.
- Usage: `./semfs_fuse --wal PATH MOUNTPOINT [FUSE options]`. `sh test_fuse_mount.sh` is a manual kernel mount test (not in `make test`): read, `>`, `>>`, truncate; passes on macOS (macFUSE), FreeBSD 15.1 (fusefs) and Linux (fuse3, Raspberry Pi OS). On Linux, libfuse3 passes `O_TRUNC` to `open` instead of sending a separate truncate, so `semfs_fuse` truncates there.

- **9P:** `semfsd` serves `sf_p9_handle` on a local `AF_UNIX` socket. Linux v9fs mounts it (`trans=unix`); `sh test_9p_mount.sh` is the manual mount test and passes on Raspberry Pi OS (kernel 6.12). plan9port `9p` should work but is not tested. Kernel clients that need TCP (for example macOS `mount_9p`) are not supported.
- **FUSE:** `semfs_fuse` on macOS (macFUSE), FreeBSD (`fusefs.ko`) and Linux (`libfuse3`).
- **NFS:** not implemented. A read-only loopback server on top of `SfMount` would be the natural next step for clients with neither 9P nor FUSE.
- **Windows/mobile:** no native client. On Windows, `semfsd` and a userspace 9P client can run under WSL2 or Cygwin; mobile is not supported.

## WAL sync over `wirebus`

`sync.h`/`sync.c` send raw WAL records (`SFW1`, including key/value/CRC) as fragments on top of the `wirebus` v2 DATA payload.

20-byte big-endian fragment header:

| Offset | Size | Field | Rule |
|---:|---:|---|---|
| 0 | 2 | magic | ASCII `SS` |
| 2 | 1 | version | `1` |
| 3 | 1 | flags | must be `0` |
| 4 | 8 | wal_seq | record seq in the sender's local WAL |
| 12 | 4 | total_len | full WAL record length (28..`SF_WAL_RECORD_MAX`) |
| 16 | 2 | frag_index | 0..frag_count-1 |
| 18 | 2 | frag_count | number of fragments |
| 20 | <=1000 | chunk | slice of the WAL record |

The maximum fragment payload is 1020 bytes, which fits in the `wirebus` payload (`WB_BODY` 1184, or 1182 with XOR). A large record is split in order; the receiver reassembles it in the fixed `SfSyncRx` buffer, then validates the WAL header/CRC/seq.

**Packing.** `semfsd` sends one payload per 2.5 ms slot, so one record per payload capped sync at 400 records/s. A payload therefore carries either one fragment of a split record, or several whole records back to back, each as a one-fragment frame (`frag_count` 1, header + `total_len` bytes), up to 1020 bytes. The receiver applies the frames in order and stops at the first one that is neither merged nor a duplicate (a gap or an invalid frame); records before it stay merged. A frame with `frag_count` > 1 is only valid alone. Measured on localhost with 316-byte records: 122 KB/s before, 363 KB/s after.

**Catch-up over TCP.** The 2.5 ms slot keeps live latency low but caps a link near 400 KB/s, so a long backlog (a new node, a node back after a week offline) took minutes. Guidance for bulk data over UDP is congestion control (RFC 8085 §3.1), and replicated systems split the two jobs: Raft has AppendEntries and InstallSnapshot, PostgreSQL streams WAL over TCP. So with `--sync-key`, a sender more than 1000 records (`BULK_MIN`) ahead on a link opens one TCP connection to the peer's sync address (same port number as UDP) and sends the backlog there; the kernel's congestion control paces it.

Each TCP frame is `len[2]` (big-endian) + one sealed message as on UDP (`epoch[4] counter[8] ciphertext tag[16]`). Its keys come from the same derivation with channel byte `b` in place of `0` (see Sync security), so the TCP counter, which also starts at 0, never shares a (key, nonce) pair with UDP.

1. Sender → receiver: hello, plaintext `'S' 'B' 1 seq[8]` with seq 0.
2. Receiver → sender: hello with seq = `agreed + 1` for that link. The stream starts exactly there: no gap, nothing sent twice.
3. Sender → receiver: payloads of up to 16 KiB laid out as in Packing (one fragment, or whole one-fragment records), durable records only.
4. The sender closes once its whole log is sent. The receiver then asks for `agreed + 1` once on `wirebus`, and live records continue there.

While a stream runs, the receiver ignores record payloads from that peer on `wirebus` (heartbeats and gossip still count), and the sender sends only heartbeats there and ignores resend requests. A daemon runs one stream in each direction; another sender is refused and retries after 2 s. Timeouts: 2 s for the hello, 5 s without progress. Any failure (refused, timeout, a frame that fails verification, a gap) closes the stream, and `wirebus` carries on from `agreed + 1`: TCP makes catch-up faster but never decides what is merged. A node does not stream back to a peer that is streaming to it, since that would be the peer's own records; it follows afterward. Each side handles about 256 KiB per loop pass, so the 2.5 ms slots of other links stay on time.

`make_durable` runs only when a record that is not on disk yet is about to leave. Before, it ran every slot, so a node merging a stream called `F_FULLFSYNC` 400 times a second.

Measured on localhost (macOS arm64): 100,000 records of 316 B, 0.363 MB/s on `wirebus` alone, 86 MB/s over TCP; 30,000 records of 2 KB, 99 MB/s; in a chain A-B-C, C has all 100,000 records 0.71 s after A starts. Profile of the receiver at that rate: HMAC-SHA256 and one `writev` per merged record. `test_daemon.c` runs 3000 records over TCP and again with a listener that never answers (wirebus only), and checks the same final state both times.

### N-node replication (version vector + LWW)

Free topology: every daemon has 1..`SF_SYNC_PEERS_MAX` (default 8) peers, and records are forwarded, so any connected graph (mesh, chain, star) converges. The design follows established literature:

| Mechanism | Basis |
|---|---|
| Lamport timestamp per write, total order `(lamport, origin)` | Lamport, *Time, Clocks, and the Ordering of Events*, CACM 1978 |
| Dot `(origin, oseq)` + version vector (highest contiguous oseq per origin) for dedup | Parker et al., *Detection of Mutual Inconsistency*, IEEE TSE 1983; Almeida et al., *dotted version vectors*, DAIS 2014 |
| Per-link anti-entropy: the sender's log is replayed in order, the receiver dedups per dot and forwards | Demers et al., *Epidemic Algorithms*, PODC 1987; Petersen et al., *Bayou anti-entropy*, SOSP 1997 |
| Last-writer-wins register per key (commutative, idempotent) | Shapiro et al., *CRDTs*, SSS 2011 |
| Tombstone GC once causally stable (matrix clock) | Wuu & Bernstein, *Replicated Log and Dictionary*, PODC 1984 |

Rules:

- **Per-link acceptance (`SfSyncRx.agreed`):** only the peer's local record `agreed + 1` is processed; `seq <= agreed` is a duplicate, `seq > agreed + 1` is a GAP (request a resend from `agreed + 1`). Each link replays the peer's log in order.
- **Merge (`sf_index_commit_remote`):** dot `oseq <= vv[origin]` → duplicate. `oseq == vv+1` → compare `(lamport, origin)` with the key slot's timestamp (including tombstones). Wins: the record is written as-is (original timestamp) to the local WAL. Loses: it is written as a **NOOP** (dot only, no key/value) so the version vector stays contiguous and the record can be forwarded.
- **Replay without comparing timestamps:** a record only enters the WAL as PUT/DELETE if it won at append time, so the local WAL order is already the winner order. Replay is deterministic and equal to the live state (tested with random restarts in `test_converge.c`).
- **Fail-closed:** rejected if there is a gap in one origin's stream, if the origin equals self (the dot came back, for example after restoring a backup), or if an unknown origin carries a timestamp `<= gc_watermark` (it could revive a key whose tombstone has already been GCed, the "death certificate" problem of Demers 1987 / Cassandra *zombies*).
- **Node identity:** an `IDENT` record with a random 32-bit origin (`/dev/urandom`, fallback clock+pid) is written before the first local write; so `semfsd`, `semfs_fuse`, and `chrono` never share dots. The sync daemon writes it at start so it can be announced from the first heartbeat.
- **New node:** a sync daemon with an empty WAL rejects local writes (`frozen`) until every peer's log has been caught up once. Its timestamps then sit above the GC horizon its peers use.
- **Result:** no rebase and no "momentary rollback". Clients only see an old value replaced by the winning value.

### Tombstone GC

Tombstones (dead slots that keep their timestamp) are needed so that late-arriving old writes still lose. A tombstone with timestamp `T` may be discarded when `T <= H`, where:

```
H = min( own lamport,
         for every known node o: L_o if vv[o] >= n_o, otherwise 0 )
```

`(n_o, L_o)` is node o's snapshot (its oseq and its Lamport clock at the same moment), spread by gossip in heartbeats and forwarded between nodes; snapshots only grow. H is 0 while any direct peer has not been heard from yet, or any origin in the version vector has never sent a snapshot. Correctness: every write of o after the snapshot has a timestamp `> L_o >= T`, and we already hold every write of o before the snapshot (`vv[o] >= n_o`).

- Without peers (FUSE, `semfsd` without sync), the recorded horizon is capped at the highest existing Lamport, not "infinity"; the same WAL can later be used with sync without discarding tombstones that are still needed.
- The horizon about to be used is recorded as a `HORIZON` record right before the compaction that uses it, so replay discards the same tombstones at the same point.
- Standalone, `gc_candidate` is `UINT64_MAX` in memory, so every tombstone can be collected at once; only the value written to the `HORIZON` record is capped, as above. Tombstones from v1 records (origin 0) are always collectable.
- Membership is open: a node never heard from before that writes with a low timestamp is rejected (instead of causing divergence).

### Retire: removing a lost writer

A node that is dead for good never sends a new snapshot, so H stops rising (the classic GC problem with dynamic membership; Bauwens & Gonzalez Boix, VMIL 2019). The operator removes it with `semfsd --wal W --retire ORIGIN` (offline, since the daemon locks the WAL). That command writes a `RETIRE` record (target origin + `vv[target]` on that node) with the issuing node's dot, so it is replicated, deduped, and replayed like any other record (Bayou also models retirement as a *write*, Petersen et al. 1997).

- **Cut:** several RETIREs for the same target are combined by **maximum** (commutative). Every target record up to the cut exists on its issuing node, so it is guaranteed to spread; a minimum cut could instead make a node that already holds records above it diverge from other nodes, and its link stalls (found by `test_retire` in `test_sync.c`).
- **Horizon:** the target is skipped once `vv[target] >= cut` on this node.
- **Target records after the cut:** rejected only if their timestamp is `<= gc_watermark` (they could revive a key whose tombstone has been discarded). A higher timestamp wins against any discarded tombstone, so it is safe to apply on every node.
- **A retired node** rejects local writes (and prints a warning when it learns of it), because its writes no longer hold back GC. It rejoins with a new WAL (new origin).
- **Operator precondition:** the target is really dead and all its writes have spread (`--members` shows the same write count on every node). The same precondition applies to `nodetool removenode` in Cassandra.

### Fragments and control

- Out-of-order fragments or a bad magic/version/length/CRC are rejected with `SF_SYNC_INVALID` without mutation. A peer record rejected by merge is logged to stderr and the link stops there (fail-closed).
- `sf_sync_send_wal` reads local records in order through `sf_wal_read` and splits them into the emit callback.
- **Catch-up hello (`SB`):** 11-byte payload `SB` + version 1 + `seq` u64, only on the TCP catch-up stream (see Catch-up over TCP).
- **Resend (`SR`):** 11-byte payload `SR` + version 1 + `seq` u64. On a GAP, a `wirebus` playout gap, or a heartbeat showing the peer has records not yet merged (`tip > agreed + 1`), the receiver requests `agreed + 1` (at most once per 20 ms per link); the sender resets that link's cursor.
- **Heartbeat (`SH`):** `SH` + `tip` u64 + `count` u8 + `count` × (`origin` u32, `n` u64, `lamport` u64), at most `SF_INDEX_ORIGINS_MAX + 1` entries (static assert: fits in one payload). The old 2- and 10-byte formats are still accepted.

## Sync security

`--sync-key FILE` (≥ 32 bytes, regular file with mode `0600`) enables `auth.c` around every `wirebus` datagram (data, parity, SACK):

```
epoch[4] counter[8] ciphertext[n] tag[16]      (28-byte overhead, MTU 1200 → 1228)
```

- Keys per (sender, receiver) pair: `enc = HMAC(psk, "sfe\0" || sender_be32 || receiver_be32)`, `mac = HMAC(psk, "sfm\0" || sender_be32 || receiver_be32)`. The TCP catch-up stream uses `"sfeb"` and `"sfmb"` in place of `"sfe\0"` and `"sfm\0"`. A node with several peers uses the same epoch and a counter starting at 0 on each link; because keys differ per link, the keystream never repeats, and a packet sealed for one peer fails verification at another peer. Every node holding the PSK is trusted: forwarded records are not authenticated per origin.
- ChaCha20 encryption (RFC 8439) with nonce `epoch || counter`, then HMAC-SHA256 over header + ciphertext, truncated to 16 bytes (*encrypt-then-MAC*). Tag verification uses a constant-time comparison before decryption.
- `epoch` is read from `WAL.epoch`, incremented, written in place (fixed-width 22-byte lines: line 0 is the own epoch, then one `session epoch` line per peer; old single-peer files are still readable) and fsynced (plus a directory `fsync` when the file is newly created) before the first packet is sent. The highest authentic peer epoch is stored too, so packets from an old epoch (recordings of a previous session) are rejected, also after a restart. The file is rewritten whole and `ftruncate`d, so old peer lines are not read back; if a session appears twice, the highest epoch is used. Within one epoch, a 64-packet sliding window over `counter` (RFC 4303 §3.4.3) rejects replayed packets, including after the `wirebus` stream is reopened.
- Packets that fail verification are dropped silently, the same as lost packets; recovery still goes through SACK/resend.
- Tested with SHA-256 vectors, HMAC RFC 4231 (cases 2 and 6), ChaCha20 RFC 8439 §2.4.2, plus tamper, wrong key, reflection, epoch replay, in-epoch replay (sliding window), inter-link key isolation and TCP/UDP channel key isolation (`test_auth.c`), and end to end in `test_daemon.c`.

## `semfsd` daemon/CLI

`semfsd.c` combines WAL + index + `AF_UNIX` 9P listener + `wirebus` sync in one process with no heap on the message path.

Example arguments:

```sh
./semfsd --wal /path/semfs.wal --socket /tmp/semfs.sock
./semfsd --wal /path/semfs.wal --socket /tmp/semfs.sock \
  --sync-port 31001 --sync-session 101 \
  --sync-peer 10.0.0.2:31002 --sync-peer-session 102 \
  --sync-peer 10.0.0.3:31003 --sync-peer-session 103 --wifi
```

- `--wal` opens/creates the WAL with `repair_tail=true`, then the index is rebuilt through replay.
- `--socket` opens the local 9P listener; connections are served nonblocking alongside the sync loop in `SF_DAEMON_CLIENTS` fixed slots (default 4, changeable through `CPPFLAGS`) (each with its own request/response buffers and `SfP9Session`, no heap). When the slots are full, new connections wait in the listener backlog until a slot frees up.
- Sync flags are optional; when used, `--sync-port`, `--sync-session`, and at least one `--sync-peer` + `--sync-peer-session` pair are required (paired in order, max `SF_SYNC_PEERS_MAX`; all ids distinct; one address family). `--sync-peer` accepts `IPv4:PORT`, `[IPv6]:PORT`, or `hostname:PORT` (resolved once at start through `getaddrinfo`). `--wifi` enables the `wirebus` Wi-Fi profile. With `--sync-key`, `semfsd` also listens on TCP at the `--sync-port` number for catch-up; if that fails it warns and syncs over UDP only.
- When idle, the sync sender sends an `SH` heartbeat payload every 2.5 ms so the `wirebus` DATA sequence stays contiguous and is not treated as a gap by the receiver; WAL fragments are only sent on the same tick and are not interleaved with heartbeats. The heartbeat carries the sender's WAL tip and origin snapshots (format under Fragments and control). A receiver that has not merged up to that tip (`tip > agreed + 1`) requests a resend from `agreed + 1` (at most once per 20 ms). This closes the stall case where the **last** record or the resend request itself is lost: previously no following record triggered gap detection. If a peer is silent for more than 1 second (process paused, network down, host overloaded), `wirebus` closes the receive stream permanently; `semfsd` reopens it and requests a resend from `agreed + 1`. Without this, sync stopped forever after a short pause (found on the Pi; tested with a 1.5-second SIGSTOP in `test_daemon.c`). The same path recovers when the sender's non-wrapping `wirebus` seq runs out (after about 124 days at 400 packets/s): the sender starts a fresh stream, the receiver closes the old one after 1 s and reopens.
- The per-link sync cursor starts from WAL seq 1 on every start; duplicates at the peer are ignored per dot. Concurrent writers on any node are safe (see N-node replication).
- Offline admin (without `--socket`): `--members` prints every origin, its write count (`vv`), and its status (`self`/`active`/`retired`); `--retire ORIGIN` writes a RETIRE record and exits (fails for an unknown origin, self, or when this node has already been retired).
- `SIGINT`/`SIGTERM` stop the loop, close connections, `fsync` the WAL, close/unlink the socket, then exit. A restart recovers state from the WAL.

## Cross-OS mount plan

Suggested implementation order:

1. **Local API** (`index.h`, `fallback.h`): done.
2. **9P2000 server** (`p9.c` + `semfsd`): done, tested end to end by `test_daemon.c` and `test_p9_server.c` with their own clients. Linux v9fs (`trans=unix`) passes `test_9p_mount.sh`; plan9port is not tested; TCP is not implemented.
3. **FUSE adapter** (`semfs_fuse`): done; kernel mount test passes on macOS (macFUSE) and FreeBSD 15.1 (fusefs), not yet run on Linux.
4. **NFS loopback**: not implemented.
5. **Windows/mobile**: no native client.

The mount layer only translates filesystem operations into the core API; a mount does not write the WAL format directly. Writes from a mount go to the WAL first, then the index is updated, then the sync engine sends the delta.

## Prototype file layout

- `DESIGN.md`: this document.
- `wal.h`, `wal.c`: append-only WAL API and implementation.
- `index.h`, `index.c`: WAL replay into a fixed-arena path/tag/edge index.
- `p9.h`, `p9.c`: 9P2000 message handler on top of WAL + index.
- `p9_server.h`, `p9_server.c`: `sf_p9_listen`, the owner-only `AF_UNIX` listening socket.
- `fallback.h`, `fallback.c`: neutral `SfMount` adapter (`lookup`, `info`, `read`, `list`, `write`) for NFS/FUSE.
- `semfs_fuse.c`: high-level FUSE3 adapter on top of `SfMount` (build uses `pkg-config fuse3`).
- `sync.h`, `sync.c`: WAL record fragmentation/reassembly on top of the `wirebus` v2 payload + duplicate/gap guard.
- `semfsd.c`: unified daemon/CLI for WAL + index + AF_UNIX 9P + wirebus sync.
- `auth.c` / `auth.h`: SHA-256, HMAC-SHA256, ChaCha20, and sync packet seal/open.
- `test_auth.c`: official crypto vectors, tamper, wrong key, reflection, epoch replay, in-epoch replay window, per-link and per-channel key isolation, in-place open.
- `test_wal.c`: tests replay, re-append, torn tail (also a torn record followed by zeros), damaged CRC, locks, v1/v2 records, the read window after truncate and reopen, and a failed append (file size limit) that leaves no bytes behind.
- `test_index.c`: tests index reconstruction, tombstones, directory listing, tags, edges/backlinks, duplicate seq, create/remove/rename, and churn past the slot limit.
- `test_p9.c`: tests the 9P protocol (version, attach, walk, open, create, read, write, stat, wstat, remove, clunk, error) and the fallback adapter.
- `test_p9_server.c`: runs the real `semfsd` and tests its socket: `0600` mode, refusal to replace a non-socket, split frames, disconnect, short/oversized frames, create/remove, and WAL persistence after shutdown.
- `test_mount.c`: tests `SfMount` info/read/list/write and WAL persistence after reopen.
- `test_sync.c`: tests large-record fragmentation, idempotent replay, gap/resend, out-of-order fragments, invalid magic, and cross-node transfer over the `wirebus` transport.
- `test_daemon.c`: end-to-end test of two `semfsd` instances: several concurrent 9P sessions on node A, 9P write on node A → `wirebus` sync → 9P read on node B, write back on node B → sync back → 9P read on node A, graceful shutdown, and verification of WAL persistence after restart. It also runs `chrono run --wal` on node A, syncs the `p/chrono/<start_seconds>-<pid>` record to node B, reads the event over 9P on node B, then verifies the WAL/index after stop. This pair uses `--sync-key` (encrypted) and checks the contents of `WAL.epoch`; a key with mode `0644` is rejected.
- `test_fuzz.c`: fuzzes every parser that takes bytes from a peer or a 9P client (`wirebus` frames, SACK, parity, sealed packets, WAL records and files, sync fragments, 9P requests) with mutated valid input and well-formed input with hostile fields; checks output bounds, forgery and replay, no trailing bytes in a record, and that the merged WAL replays the same. Deterministic per seed (`./test_fuzz ITERATIONS SEED`).
- `Makefile`: `make test` with no external dependencies; `WB_DIR` points to the `wirebus` sources (default `../wirebus`), `CHRONO_DIR` points to the `chrono` module for the trace integration test (default `../chrono`).

## Criteria for moving to the next stage

- All WAL, index, 9P, socket listener, `wirebus` sync, end-to-end daemon, and `SfMount`/mount view tests pass on Mac, Pi, and FreeBSD with sanitizers.
- `semfs_fuse` passes the manual kernel mount test on macOS, FreeBSD and Linux; `semfsd` passes the Linux v9fs mount test.
- Next stage: optional `.graph/` projection, mount tests in CI, a TCP transport for other 9P clients, a userspace NFS adapter.
