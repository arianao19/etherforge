# semfs: replicated file store

## Goal

`semfs` stores files, tags, and links between paths in a write-ahead log and serves them over 9P or FUSE. A node keeps working while the network or another node is down; its changes reach the others later. Sync uses `wirebus` v2 only to move records. The log is the only source of truth.

## Limits and guardrails

- The storage and index core is C11 with no external dependencies. Heap is allocated only when the index grows, by doubling, bounded by `--index-mem` (default 25% of physical RAM, at least 64 MiB, at most 1 GiB on 32-bit); an allocation failure is handled as index full. Packet and replay buffers stay fixed.
- The mount layer is separate from the storage core.
- `wirebus` v2 (P1/P2) is frozen; P3 FEC interleaving stays an optional backlog item.
- `wirebus` has no authentication or encryption. `semfsd --sync-key` seals every datagram on top of it (see [Sync security](#sync-security)); without a key, use it only on a LAN or a trusted overlay.
- On the wire, fields have explicit widths and are big-endian; no pointers or ABI padding.

## Layer architecture

| Layer | Responsibility | Status |
|---|---|---|
| Local WAL | Append-only operation log, CRC, monotonic order, replay and tail repair | Done: `wal.c` |
| Graph/index | Mapping of nodes, virtual paths, edges, and versions from WAL replay; slots hold WAL record offsets, not value bytes | Done: `index.c` |
| Sync engine | WAL records to N peers over `wirebus`, version vectors, offline resume | Done: `sync.c`, `semfsd.c` |
| Mount/local API | 9P, FUSE, NFS loopback | 9P over `AF_UNIX` (`semfsd`), FUSE3 (`semfs_fuse`, a 9P client of it) and NFSv3 over loopback TCP (`semfsd --nfs-port`) done |
| Blob store | File contents in the WAL as immutable chunks and trees | Done: depth 0 inline up to `SF_INLINE_MAX` (63,365 B), depth 1-3 chunks/pages up to `SF_FILE_MAX` (64 TiB) |

## Prototype WAL format

A WAL record is a big-endian header (28 bytes for v1, 48 bytes for v2) followed by key and value:

| Offset | Size | Field | Rule |
|---:|---:|---|---|
| 0 | 4 | magic | ASCII `SFW1` |
| 4 | 1 | version | `1` (old), `2`, or `3` (versions and chunks) |
| 5 | 1 | op | `1` PUT, `2` DELETE; v2 also `3` NOOP, `4` IDENT, `5` HORIZON, `6` RETIRE; v3 also `3` NOOP |
| 6 | 2 | flags | must be `0` |
| 8 | 8 | seq | starts at 1, always strictly increasing |
| 16 | 4 | key_len | PUT/DELETE 1..1024; NOOP/IDENT/HORIZON/RETIRE 0 |
| 20 | 4 | value_len | PUT 0..`SF_WAL_VALUE_MAX` (default 65536); v3 DELETE 0, 20 (base stamp) or 40 (base then legacy kill stamp); RETIRE exactly 12 (`origin` u32 + `oseq` u64); others 0 |
| 24 | 4 | crc32 | CRC-32 IEEE over the whole header except this field, the key, and the value |
| 28 | 4 | origin | v2: id of the writing node (dot part 1) |
| 32 | 8 | oseq | v2: per-origin write number, contiguous from 1 (dot part 2) |
| 40 | 8 | lamport | v2: Lamport timestamp |
| 28/48 | key_len | key | key bytes |
| … | value_len | value | value bytes |

v1 records read as origin `0`, `oseq = lamport = seq`, so old WALs open without migration. v3 keeps the same 48-byte stamped header with version byte `3`: PUT is a path commit (`p` + path, or `d` + path for an explicit directory) with a version header, or a chunk (`c`); DELETE is a path tombstone with no value, a 20-byte base stamp or the base stamp followed by an effective legacy kill stamp (40 bytes); NOOP is an empty key/value record keeping the v3 version bit so a later base stamp still resolves as v3. An old v2-only parser refuses the version byte as corruption and never truncates the log. The CRC uses slicing-by-8 (Kounavis & Berry 2005) and assembles bytes explicitly, so it gives the same result on every endianness without unaligned loads.

Semantics:

- The writer only appends at the end of the file; `next_seq = last_seq + 1`.
- `seq` is the local log number, not the `wirebus` packet number.
- `sf_wal_open` takes a POSIX write lock (`fcntl F_SETLK`) on the whole file, so a second process (e.g. `chrono --wal` while `semfsd` runs) fails closed. Within one process, a dev/inode registry rejects a second `SfWal` before `open()`, because a POSIX lock is released when *any* fd to the file is closed.
- `sf_wal_read` keeps up to `SF_WAL_CURSORS` (16) (seq, offset) cursors and resumes from the nearest one at or before the requested seq. Each sync link and resend therefore reads sequentially in O(1) amortized, even with links at different positions. Append writes header+key+value with one `writev` at the file offset, which open, truncate and a failed append leave at `valid_end` (no `lseek` per record). Replay reads through a 320 KiB window and `sf_wal_read` through its own 128 KiB window, one `pread` per window. Bytes below `valid_end` never change; open, truncate and close drop the window. The cursors and windows assume no other process changes the file; the single-writer lock keeps other semfs processes out, not other programs.
- `fsync`: user writes (`sf_index_write`, used by 9P/FUSE) are flushed before success is returned, via `sf_wal_durable`: `F_FULLFSYNC` on Darwin (where `fsync` does not empty the disk cache; Apple's man fsync(2)), `fsync` elsewhere. Records from peers are not fsynced one by one, but `semfsd` fsyncs the WAL before sending any packet (record or heartbeat), so a crash never takes back a dot or Lamport value a peer has already seen. At start it also fsyncs what an earlier, killed run left in the log. A failed flush is final: the kernel may drop the pages it could not write and report the next `fsync` as good (Rebello et al., *Can Applications Recover from fsync Failures?*, USENIX ATC 2020), so the WAL then refuses appends and flushes until it is reopened. The daemon keeps serving reads, sends nothing to peers, and logs this once.
- `DELETE` is a tombstone with an empty value.
- Replay validates magic, version, lengths, seq order, and CRC before calling the callback.
- Only a torn tail is truncated, and only when opening with `repair_tail=true`. A torn tail starts with the record magic, or as much of it as was written before EOF or zeros; a short file that is not a WAL is refused unchanged. A torn tail is: an incomplete header, a header that fails to parse with only zeros after it (torn at a sector edge), a record running past EOF, a record with a bad CRC followed only by zeros up to EOF (the last record, or an extent not yet flushed when power failed between appends without `fsync`), or an all-zero remainder of the file. A damaged record followed by non-zero data, a record with a correct CRC but a decreasing `seq`, or a record that passes its CRC once one length field is changed so it ends at EOF or where a later whole record (of any seq) starts, is corruption: the open fails and nothing is truncated. Without `repair_tail`, a torn tail also fails the open.
- Compaction (`semfsd --wal W --compact`, daemon stopped) rewrites each overwritten v2 `PUT` or `DELETE` as a 48-byte `NOOP` header with the same seq and stamp. A v3 commit or delete that is no longer a head becomes a v3 `NOOP` only once its stamp is at or below the GC horizon (`≤ H`); above the horizon it stays as it is, because a delayed node that has not applied it can still receive a later commit whose base names it. An atomic rename record stays while its new name is still a head, or above the horizon; its old-name tombstones alone do not keep it. Chunk records (`c`) and deletes stamped at the GC watermark are kept online, as are `IDENT`, `HORIZON`, `RETIRE` and v1 records. Seqs and dots stay gap-free, so peers and their resend cursors are unaffected. The copy goes to `W.compact`, is fsynced, and is replayed into a second index that must match the live one: same keys, stamps, lengths, record CRCs, version vector, horizon and watermark. Dead heads, legacy kills and generations at or below the horizon may differ. If the copy does not load under the memory cap, the compaction is refused and the log stays as it was. Record offsets move with the copy, so the live index adopts the replayed copy's offsets; if the rename over `W` succeeded but the directory sync failed, the rebuilt index is still installed and `wal` refuses further appends. Tombstones GC may already drop are not compared, because when they go depends on when the slot table filled, which the copy does not repeat. Only then is it renamed over `W` and the directory fsynced. A kill at any point leaves the old or the new log; a leftover `W.compact` is removed by the next run. Each overwritten write still costs 48 bytes: bounding the log fully needs a snapshot transfer, which does not exist yet.

## Virtual directory and graph index

`sf_index_load` builds the index (`SfIndex`) from WAL replay. Slots keep a list of version heads: each head has a dot stamp, the WAL record offset and length, the record value length, cached file size, mtime, record version (2 legacy or 3) and live/tombstone flag. Slots store the WAL record offset and length plus the cached value length (file size); values stay in the WAL and are read with `pread` after checking the record CRC, key and stamp. Heap arrays (slot table, hash, key arena, per-slot head lists and per-origin dot-offset arrays) grow by doubling, all-or-nothing, up to a memory cap: `--index-mem BYTES`, default 25% of physical RAM, at least 64 MiB, at most 1 GiB on 32-bit. Dirty session pages, the page index, rollback id lists, directory list/conflict scratch and the temporary conflict collision cache are charged against the same cap; each session's 64 KiB chunk buffer and 1024-id top array are outside it. Past the cap the index is full (writes are refused before the WAL append; a remote record is refused and its link waits); a log needing more than the cap fails the open. `sf_index_lookup` returns a value up to 64 KiB through a per-index record buffer valid until the next index call; `sf_index_read` reads a slice of a larger value straight from the WAL. `sf_index_list_scratch` lists into an index-owned buffer valid until its next call. Pointers returned by lookup/listing/tag/edge stay valid until the next change.

### Versions, heads and conflicts (v3)

A v3 commit value is a big-endian version header: size u64, mtime u64 (writer's clock, Unix seconds), flags u8, depth u8, then optional 20-byte stamps for base, effective legacy v2 kill and namespace generation, an optional rename kill list (one or two keys with their killed head stamps), then inline bytes (depth 0, at most `SF_INLINE_MAX` = 63,365 B) or chunk ids (depth 1-3, 64 KiB chunks and 1024 ids per page). Flags carry base, legacy kill, generation, rename and new-object bits; a rename record carries the destination version and the old-name tombstone in one record. Effective legacy kill and generation stamps are carried on later commits so they survive compaction without a replacement chain. Depth is the smallest that fits the size (1 up to 64 MiB, 2 up to 64 GiB, 3 up to `SF_FILE_MAX` = 2^46); an id is the chunk record's dot (origin u32, oseq u64), `(0,0)` is a hole read as zeros, and bytes past a short chunk's length read as zeros. A chunk record is a v3 PUT on key `c` with 0..65,536 bytes of file data or 12,288 bytes of ids (a page). The tree is validated when a commit is applied and when a remote commit is accepted: every id must resolve to a chunk record of the right length, the last chunk is at most its remaining length, and ids past the tree's needed count must be holes. Truncates rewrite the boundary chunk short so discarded bytes cannot reappear; a rename copies only the version header and tree ids, never chunk data. Online every chunk record stays in the log; only the offline reclaim at a cut drops unreachable chunks. A commit names the one version it replaces in `base`; a delete has no value (no base), a 20-byte base stamp, or the base stamp followed by an effective legacy kill stamp. The index derives the heads of a path from the records it holds: every commit and tombstone that no held record names as its base. Live heads are ordered by `(lamport, origin)`, highest first; the highest shows under the path and the others under derived names `stem.sync-conflict-YYYYMMDD-HHMMSS-origin.ext` (UTC from the version mtime, clamped to 9999-12-31 23:59:59). The stem and extension are cut to fit both 255 bytes and the remaining path limit; `-oseq` from the head dot is appended when two extra heads of a path share the same formatted mtime (after clamping) and origin, or when truncated derived names from different slots collide in one directory, so replicas agree on distinct names. If a deep parent leaves no room for the suffix, `semfsd --conflicts` reports the original path with a trailing `.`; that head has no usable derived path. A legacy v2 file above the inline limit is renamed as one chunk record plus a depth-1 commit. Tombstones stay as hidden heads. A real path with the same name hides a derived one; `semfsd --wal W --conflicts` lists every derived head and marks the hidden ones. Reads, stats, unlink, rename and writes on a derived name resolve it to that head: unlink deletes that head, rename commits it at the target then deletes it, and a write first renames it to a real file of that name and then writes. A v3 base naming a v2 stamp kills every v2 record of that key with stamp <= base; among themselves v2 records keep last-writer-wins and a newer v2 record stays a head as a conflict. mtime is used for NFS and 9P file times; legacy v2 values fall back to the change stamp.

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
- Directories, tags and edges keep one last-writer-wins head: the highest `(lamport, origin)` stamp among their v2 and v3 records, live or tombstone. A v3 directory rename's old-name tombstone competes by the same stamp order, and replay recreates a slot dropped by compaction before applying it.
- `seq` must be greater than `index.last_seq`; duplicate or out-of-order records are rejected without changing state.
- Keys with an invalid namespace or format are rejected.
- Virtual directories come from the path prefixes of live nodes and from `d` keys. Listing returns direct children, merges duplicate names into a directory when needed, and sorts lexicographically.
- Query API: `sf_index_lookup`, `sf_index_list`, `sf_index_tags`, `sf_index_edges`, `sf_index_backlinks`.
- With `repair_tail=true`, the damaged tail is truncated before replay; the index must be rebuilt from the repaired WAL.
- `sf_index_commit` validates the record and reserves every allocation apply will need (origin dots, slots, head lists) before the WAL append, so an accepted record applies without fallible allocation. When the reservation fails, tombstones GC may drop are collected (a `HORIZON` record) and it is tried once more. A forced apply refusal truncates the record and reloads the index while detached staged sessions stay intact. A smaller cap refuses the whole log. A rename checks room for every key it will write (new name, moved tags and edges) before the first record. Slot and key compaction drops tombstones GC may collect so churn reuses entries, but the heap arrays do not shrink. No snapshot or recursive subtree delete yet.
- Namespace operations: `sf_index_create` (file or directory; fails if the path exists), `sf_index_remove` (directory must be empty; deletes the `p` and/or `d` key), `sf_index_rename` (file or empty directory; the target may be replaced if it is the same kind and, for a directory, empty). Rename is one v3 record that carries the new name and the old-name tombstone (and any replaced conflict head), so a crash leaves either the old names or the new one. Tags and edges move in records after it; a crash between leaves them naming the old path. Non-empty directories are not renamed (`busy_dir`); the FUSE adapter returns `EXDEV` so `mv` copies and then deletes.

## Sessions and commits

A session is the uncommitted state of one path on one node: the base stamp it
pinned when it opened, the staged size, its base tree ids and dirty pages, and
one 64 KiB chunk buffer. Files go up to `SF_FILE_MAX`; small files use the
buffer inline, large files append each chunk as a record when its buffer fills,
is evicted or commits; same-chunk writes stay in the buffer until then, and
commit appends the partial chunk, dirty pages bottom-up and then the commit
record, all flushed once. 9P fids, FUSE handles and NFS
clients on the same node share one session per path, and local readers see
staged bytes while other nodes see only commits.

- `Twrite` (9P), `flush`/`fsync` (FUSE), `UNSTABLE` writes and `WRITE`/`COMMIT`
  (NFS), and each `sf_index_write`/`sf_index_truncate` call stage and commit at
  the protocol's commit points: 9P `Tclunk` of a fid that wrote or truncated
  and a sync `Twstat`; FUSE `flush`/`fsync`; NFS `COMMIT` and `DATA_SYNC` or
  `FILE_SYNC` `WRITE`.
- Commit appends one v3 commit record naming its pinned base stamp and makes
  one durable flush before replying. A crash before it loses only uncommitted
  staged bytes; a session that never commits leaves no record. Concurrent
  versions at the same path are kept as heads and shown as conflict copies.
- At most `SF_SESSIONS` (64) sessions are open. Opening one more commits the
  least recently used; a session idle for 30 s commits on the daemon tick, and
  a clean shutdown commits all.
- A staging write or truncate that fails restores the session size, dirty
  state and touched chunk ids; flushing the old chunk buffer first makes
  rollback only a list of prior ids. A session opened by that first operation
  is discarded, so idle commit never publishes an empty file or a replacement
  version. A shrink removes dirty pages beyond EOF
  at every level, so a later extend cannot resurrect discarded bytes.
- Commit marks a page appended only after linking it to its parent; a page
  whose content changes clears appended on itself and every ancestor.
  Depth conversion publishes its new top only after every dirty page is
  appended.
- A commit record applied but not yet durable stays pending on the session;
  a retry flushes that record alone and makes no second head. A failed
  commit before append leaves appended pages linked for the retry.
- Compaction and reclaim refuse while any session exists, so a direct caller
  cannot lose staged state. Session dirty pages and directory scratch are
  charged to the index memory cap.
- Any namespace operation on a path commits its session first; the only
  discard is a newly opened session whose first staging operation failed.
- While a session is staging, the daemon's `make_durable` (the flush before
  records leave to a peer) runs at most every 50 ms, so records wait for it
  instead of forcing a flush at every 2.5 ms send slot. Local commits still
  flush before replying.

## Mapping to `wirebus` v2

- One `wirebus` stream per peer and direction, identified by the sending node's session id.
- The replication unit is a WAL record. Each link replays the sender's WAL in order. The receiver merges by dot `(origin, oseq)`, ignoring duplicates, and asks for a resend from `agreed + 1` when it sees a gap (see N-node replication).
- The `wirebus` payload is 1184 bytes (1182 with XOR); records are split into fragments with a 20-byte header (see WAL sync).
- `wirebus` handles the jitter buffer, SACK, retry deadline, and XOR FEC. `semfs` handles ordering, dedup and resend.
- Every seq stays in the WAL, which lets a node that was offline catch up from any point. After compaction it gets `NOOP`s for writes that were since overwritten, then their newer versions: the end state is the same.
- Each node holds the whole WAL and the replayed index, so reads stay local while peers are unreachable.
- Conflicts: immutable versions; the highest live head is shown under the path and other heads under conflict names (legacy v2 records use last-writer-wins).

## 9P core protocol

`p9.h`/`p9.c` are a deterministic 9P2000 message handler on top of `SfWal` + `SfIndex`; `semfsd` owns the socket around it. Messages are little-endian as 9P requires, output buffers belong to the caller, and the fid table is fixed (`SF_P9_MAX_FIDS`).

Supported messages: `Tversion`/`Rversion` (`9P2000`), `Tattach`/`Rattach` (root `/`, no auth), `Twalk`/`Rwalk`, `Topen`/`Ropen`, `Tread`/`Rread`, `Twrite`/`Rwrite`, `Tstat`/`Rstat`, `Tclunk`/`Rclunk`, `Tflush`/`Rflush`, `Tcreate`/`Rcreate` (file, or directory when `perm` contains `DMDIR`; the fid becomes the new open file), `Tremove`/`Rremove` (the fid is always clunked; directories must be empty), `Twstat`/`Rwstat` (rename through `name`, see below; resize through `length`; mode/time/uid are accepted but not stored; changing the `DMDIR` bit is rejected). `Tauth` and other types get `Rerror`; there is no silent fallback.

Mapping to the index:

- A fid stores an absolute path and open mode. Walk builds the path from components and checks that the virtual node or directory exists with `sf_index_exists`. Walks on open fids are refused. As in walk(5): at most 16 names, `newfid == fid` moves that fid, a failure on the first name returns `Rerror`, a failure on a later name returns a short `Rwalk`.
- `Tversion` starts a new session: all fids are closed and msize is renegotiated. `Twstat` is all-or-nothing: the rename is checked with `sf_index_rename_ok` (the checks of `sf_index_rename`, no writes) before the truncate.
- Each fid also records the generation token of its path (`sf_index_generation`). A namespace change (remove, rename-away, replacement, including a delete and create at the same path) bumps the generation, and an ordinary edit does not. A fid whose token no longer matches returns `Stale file handle` (mapped to `ESTALE` by `p9_client`) and still clunks cleanly; this applies across all connections, so a stale held fid cannot write a replacement.
- Rename through `Twstat` `name` deviates from stat(5) in two ways. An existing name is replaced in one index rename, as rename(2) does: a file over a file, an empty directory over an empty directory; so a Linux v9fs `rename(2)` onto an existing file in the same directory works. A `name` that starts with `/` is an absolute target path, so a rename may change directory; standard 9P2000 clients never put `/` in a name, so they are unaffected. The target's parent must be an existing directory; `.`, `..`, empty components and a target inside the source are refused. Errors use strings from the Linux v9fs error table: `Is a directory`, `Not a directory`, `Directory not empty` (target), `Invalid argument` (into itself), `Invalid cross-device link` (non-empty source directory, which `sf_index_rename` cannot move in one step; `mv` then copies and deletes). In the requesting session a rename retargets every other fid on the source path to the new generation and invalidates fids on the replaced target path; fids in other connections naming the old source or the replaced target become stale.
- `p` nodes are files whose content is the value. Virtual directories from path prefixes are listed through `sf_index_list`, sorted lexicographically.
- `Tread` on a file reads staged bytes if a session is open for the path, else the committed record; on a directory it returns a sequence of 9P stat entries.
- `Twrite` and `Topen` with `OTRUNC` stage into the path's session with `pwrite` semantics (overwrite at the offset, extend past the end, fill holes with zeros); maximum final size is `SF_FILE_MAX`. A zero-length `Twrite` returns success without opening a session or changing the size, and `Topen` preserves a dirty flag set by a `Twstat` truncate. `Rwrite` is not durable. `Tclunk` of a fid that wrote or truncated commits the path's session (one record, one durable flush), and a `Twstat` with every field "don't touch" is a sync request that commits and flushes the session. Any namespace operation (`Tremove`, `Tcreate`, a rename through `Twstat`) commits the path's session first. `Tversion` clunks all fids, committing their sessions.
- Replies are limited by the negotiated `msize`. Directory `Tread` returns only whole stat entries; the offset must be on an entry boundary.
- `Tstat` fills in qid, mode (`DMDIR|0755` or `0644`), file length, basename, and uid/gid `semfs`. The qid path is a 64-bit FNV-1a style hash of the path (offset basis 1469598103934665603, not the standard one).
- `t` tags and `e` edges are not yet exposed as virtual files in 9P; graph access goes through the index API. A read-only projection (for example a `.graph/` directory) is deferred.

Prototype limits: one session per `SfP9Session`, no xattr/lock/symlink yet.

### Local socket listener

`p9_server.h`/`p9_server.c` provide `sf_p9_listen`: a listening `AF_UNIX`/`SOCK_STREAM` socket that is owner-only (`0600`) from the start (created under `umask 077`, so there is no window before a `chmod`). Any socket at the path is replaced, including one a running daemon still listens on; any other file is left alone and the call fails. `semfsd` does the framing: fixed `SF_P9_MAX_MSG` buffers per client slot, nonblocking partial reads and writes, `EINTR` handling. A frame `< 7` bytes or larger than `SF_P9_MAX_MSG`/`msize` closes the connection; EOF on a frame boundary closes it cleanly. Each connection gets a new 9P session, and a failed client never stops the others.

## NFSv3 loopback server

`nfs.h`/`nfs.c` answer ONC RPC (RFC 5531) calls for NFSv3 (RFC 1813), MOUNT v3 and portmap v2 over the same `SfWal` + `SfIndex` as 9P, through the same index operations. It is a function from one call buffer to one reply buffer with fixed buffers, no heap and, apart from `statvfs`/`GetDiskFreeSpaceEx` for `FSSTAT`, no system calls besides those inside the index and WAL. `semfsd --nfs-port PORT` adds the transport: a TCP listener on `127.0.0.1:PORT` with RPC record marking (fragments are joined, up to `SF_NFS_MAX_CALL` bytes per call; a larger record closes the connection), up to `SF_NFS_CLIENTS` (4) connections, and a UDP socket on the same port that answers portmap calls only. One daemon, one writer: NFS and 9P clients see one state.

Procedures:

- MOUNT v3: `NULL`, `MNT` (any existing directory; flavors `AUTH_SYS`, `AUTH_NONE`), `UMNT`, `UMNTALL` (no mount list is kept), `EXPORT` (`/` to everyone), `DUMP` (empty).
- portmap v2: `NULL`, `GETPORT` (this port for NFS v3, MOUNT v3 and portmap v2 over TCP; 0 otherwise), `DUMP`; `SET`/`UNSET` return false. It lets clients without port options (Windows, OpenBSD, NetBSD) mount when `semfsd` itself listens on port 111.
- NFSv3: `NULL`, `GETATTR`, `SETATTR` (size through `sf_index_truncate`; mode, uid, gid and times accepted and not stored, as in FUSE; the `ctime` guard is checked), `LOOKUP` (`.` and `..` included), `ACCESS`, `READ`, `WRITE`, `CREATE` (`UNCHECKED`, `GUARDED`, `EXCLUSIVE`), `MKDIR`, `REMOVE`, `RMDIR`, `RENAME`, `READDIR`, `READDIRPLUS`, `FSSTAT`, `FSINFO`, `PATHCONF`, `COMMIT`. `READLINK`, `SYMLINK`, `MKNOD` and `LINK` return `NFS3ERR_NOTSUPP`.
- RPC: version other than 2 gets `RPC_MISMATCH`; credentials must be `AUTH_NONE` with an empty body or a well-formed `AUTH_SYS` (at most 16 gids, name at most 255 bytes), the verifier `AUTH_NONE`; others get `AUTH_BADCRED`/`AUTH_BADVERF`. Unknown programs, versions and procedures get `PROG_UNAVAIL`, `PROG_MISMATCH` and `PROC_UNAVAIL`. Every procedure decodes all of its arguments before it changes anything: a short, overlong or trailing-byte call, an opaque past its bound, a boolean other than 0 or 1, an unknown enum, or a `WRITE` whose count differs from its data gets `GARBAGE_ARGS`. A message that is not a call, or too short to hold the call header, closes the connection.

File handles. A handle is derived from the path and its generation token: version byte 2, the 64-bit path hash (the 9P qid path, also used as `fileid`), the path generation token, path length, then the path itself. A path longer than 45 bytes keeps its last 45 bytes; the server finds it by scanning the live keys and visible conflict names for the one path or directory prefix with that length, hash and tail, and two distinct matches fail closed as `NFS3ERR_STALE`. A malformed handle, a hash that does not match the stored path, or a NUL inside it gets `NFS3ERR_BADHANDLE`; a path that no longer exists or whose generation no longer matches gets `NFS3ERR_STALE`. Per-path generations live in the index and are replicated (a record carries its effective generation stamp), so handles survive restarts, compaction and replication: every node gives the same handle for the same path and generation. A rename, removal or replacement, including a delete and create at the same path, changes the generation and makes old handles stale; ordinary edits keep it. Implicit directories use generation 0.

Durability. `WRITE` with `UNSTABLE` stages into the path's session and replies `UNSTABLE` with the write verifier; `DATA_SYNC` and `FILE_SYNC` stage and then commit the session (one record, one `fsync`/`F_FULLFSYNC`) and reply `FILE_SYNC`, failing with `NFS3ERR_IO` if the flush fails. `COMMIT` commits the path's session (or `fsync`s the WAL when there is none) and fails with `NFS3ERR_IO` if that fails. Close is not a commit point: OpenBSD's NFS client sends `COMMIT` only on `fsync` or `sync`, so unstable data written and closed without one stays in the session until it commits on fsync/sync or the 30 s idle tick. The write verifier is made from the start time and PID, new on every start, so a client holding unstable data from an earlier run resends it.

Times. A v3 file version stores its writer's mtime in Unix seconds and NFS uses it for file mtime and atime (legacy v2 values fall back to the change stamp). File mtime and atime carry the change stamp modulo 1000000000 as their nanosecond part, so two commits in the same second have distinct times: FreeBSD's NFS client keeps cached pages when only ctime changes, and Linux revalidates on mtime too. File ctime, and both times of a directory, use the change stamp: the highest Lamport stamp of the entry and everything under it, live or deleted (`sf_index_stamp`), as whole seconds with nanoseconds 0. ctime is therefore independent of the writer mtime and changes on every commit, even two in the same second, so a stale guarded `SETATTR` is refused with `NFS3ERR_NOT_SYNC`. The change stamp changes with every change of a file, or of anything inside a directory, on this node or synced from another, which is what NFS clients compare to decide whether their caches are still good; OpenBSD's client compares only the seconds of a directory before it trusts a cached name or a cached miss. `time_delta` is 1 s. `EXCLUSIVE` create verifiers are kept in memory (`SF_NFS_EXCL_SLOTS`), not in the times: a retried create after a restart gets `NFS3ERR_EXIST`.

`READDIR` cookies. Entries are listed in order of a 63-bit hash of their name, and the cookie of an entry is that hash (`.` and `..` are 1 and 2). A cookie therefore names a place in the listing that does not move when other entries are added or removed: across calls, an entry that was neither added nor removed is returned exactly once. The cookie verifier is always 0 and never checked; no cookie goes stale. A reply never ends between two entries with the same hash. `count` and `maxcount` bound the whole result; `dircount` is not used.

Errors and limits. `RENAME` of a non-empty directory returns `NFS3ERR_XDEV`, so `mv` copies and deletes (as with FUSE). A node that has not caught up with its peers (frozen) returns `NFS3ERR_ROFS` to writes; a full index returns `NFS3ERR_NOSPC`. `rtmax`/`wtmax` are 64 KiB, `maxfilesize` is `SF_FILE_MAX`; writes, `SETATTR` sizes, `CREATE`/`MKDIR` attributes and read windows past `SF_FILE_MAX` get `NFS3ERR_FBIG` before any namespace change, names are at most 255 bytes, paths at most 1023. `FSSTAT` reports the filesystem holding the WAL through `statvfs`: `f_bsize * f_blocks` total bytes, `f_bsize * f_bfree` free/available bytes, and `f_files`/`f_ffree` total/free files (on Windows `GetDiskFreeSpaceEx` and fixed 4096-byte slots, as it has no inode count); if `statvfs` fails it returns `NFS3ERR_IO`.

Security. The listener binds `127.0.0.1` only; there is no option for another address. `AUTH_SYS` credentials are parsed and ignored: every caller may read and write everything, as the owner. Any local user who can connect to the port has that access, unlike the 9P socket, which is mode `0600`; on a machine shared with other users, leave `--nfs-port` off.

Differences from 9P that clients see:

- Close-to-open consistency: an NFS client revalidates attributes on `open` and flushes its writes on `close`, but between those it may serve reads, attributes, names and directory listings from its cache for up to its attribute cache timeout (`acregmax`/`acdirmax`, often 60 s). A change made through 9P or on another node can take that long to show on an open file or a cached directory; `actimeo=0` (or `noac`) turns this off at some cost. 9P has no client cache.
- A handle is a path and generation: an open file that is renamed, removed or replaced on the server returns `ESTALE` to the process holding it, where a local filesystem would keep the old file. Clients that hide deletes of open files by renaming them (`.nfsXXXX`) see the same.
- Owner, group and modes are fixed (`0644`/`0755`, the daemon's uid/gid); `chmod`, `chown`, `touch -t` succeed and change nothing.
- No hard links, symlinks, device nodes or locks (mount with local locking).

## FUSE client

`semfsd` is the only writer of its WAL. `semfs_fuse` is a 9P2000 client of its socket, like the Linux v9fs mount, so a mounted tree syncs on every platform and behaves the same everywhere. It never opens the WAL.

`p9_client.h`/`p9_client.c` are the client: blocking, one connection, fixed `SF_P9_MAX_MSG` buffers, no heap. Calls take absolute paths. Each call walks a work fid from the root fid, does its work and clunks the fid before returning, so no fid outlives a call. A call sends its requests back to back (walk, the operation, clunk) and then reads the replies in order: plain 9P2000 allows several outstanding tags, and `semfsd` answers one connection's requests in the order sent. If the walk fails, the fid was never made, so the requests behind it fail with `Rerror` too; those are read and dropped, and any other reply to them drops the connection. A path of more than 16 names is walked first, one round trip per 16 names. Replies are checked strictly: size within `msize`, the request's tag, the expected type or `Rerror`, every length field, no trailing bytes, `Rread`/`Rwrite` counts no larger than requested. Anything else drops the connection and fails the call with `EIO`. Each request and its reply must complete within a timeout (30 s in `semfs_fuse`, below macFUSE's 60 s daemon timeout). After a drop, the next call reconnects once (version, attach); since no fid survives a call there is nothing to re-walk. A failed call is never retried, because it may have been applied. `Rerror` strings map to `ENOENT` (`file does not exist`, `not found`), `EEXIST` (`file exists`), `ESTALE` (`Stale file handle`), otherwise `EIO`. Writes return the bytes staged (the full length on success) or a negative errno; a failure after some fragments returns that staged count.

| FUSE operation | 9P messages, `[ ]` = one round trip | Notes |
|---|---|---|
| `getattr` | [walk, stat, clunk] | `0644` files, `0755` directories, caller's uid/gid |
| `readdir` | [walk, open, read] [read]... until a 0-byte reply, [clunk] | whole stat entries; `ENOTDIR` on a file |
| `open` | hold one fid: [walk, open] | `EISDIR` for a directory opened for writing (`semfsd` refuses the open, so nothing is truncated); `fi->fh` is that fid |
| `read` | held fid: [read] per `msize - 11` bytes | a short `Rread` is returned as a short read |
| `write` | held fid: [write] per `msize - 23` bytes | `pwrite` semantics into the path's session; a short `Rwrite` sends the rest; 0 bytes written is `EIO`; a later fragment failure returns the bytes already staged. `Rwrite` is not durable |
| `flush` (every `close(2)`), `fsync` | held fid: [wstat sync, all fields "don't touch"] | commits and flushes the path's session; one durable flush per close or fsync instead of one per write. `flush` sends it only if the handle wrote since its last commit: a shell's `> file` closes a dup of the `O_TRUNC` descriptor before writing, and committing there would publish an empty version. A handle that only truncated commits at `fsync` or `release` |
| `release` | held fid: [clunk] | commits any session the fid left dirty |
| `truncate` | [walk, wstat (length), clunk] | `semfsd` does not truncate a directory: `EISDIR` |
| `create`, `mkdir` | [walk to the parent, create, clunk] | `EEXIST`, `ENOTDIR` for a file parent |
| `unlink` | [walk] [remove] | the qid type must be known before `Tremove`, which takes an empty directory too: `EISDIR` |
| `rmdir` | [walk, open, read] [remove] | `ENOTDIR` by qid type, `ENOTEMPTY` if the read returns an entry |
| `rename` | [walk, wstat (name, absolute when the directory changes), clunk]; with `RENAME_NOREPLACE`/`RENAME_EXCL` first [walk source, clunk] [walk target, clunk] | see below |
| `chmod`, `chown`, `utimens`, `chflags` (macOS, flags 0) | [walk, stat, clunk] | accepted, not stored |

`semfs_fuse` keeps one fid open per handle, so `fi->fh` lives from `open`/`create` to `release`; each handle value carries its connection generation, and a reconnected client rejects handles from the old socket as `EBADF` instead of reusing their fid for another file. `flush` and `fsync` send the sync `Twstat` and `release` clunks. Other calls stay path-based. On NetBSD a path truncate on a path with an open handle goes through that handle's fid and stays staged until the handle commits, so the setattr size updates NetBSD's FUSE sends around writes do not commit a sparse or partial version. On NetBSD, VFS splits `open(O_TRUNC)` into a path truncate to zero followed by open; a truncate to zero with no open handle is staged on a held handle and reused by the matching open (or committed on the next call), so a kill before close keeps the old version. A `Twstat` truncate to the current size is a no-op in `semfsd` and does not mark the session dirty. A rename is one `Twstat` that `semfsd` turns into one `sf_index_rename`: atomic over an existing name of the same type and across directories (absolute `name`, see [9P core protocol](#9p-core-protocol)). The editor pattern, write a temporary file and rename it over the original, keeps the original until the new one is in place. `RENAME_NOREPLACE`/`RENAME_EXCL` look up the target first and return `EEXIST`; another node can still create the name between that look and the rename. A non-empty source directory returns `EXDEV`, so `mv` copies and deletes (not atomic); Linux v9fs gets the same errno from the same `Rerror` string. Renames from v9fs across directories stay `EXDEV`: the kernel client sends only the last name.

Files use `direct_io`, as with v9fs `cache=none`: the kernel keeps no file data, and every `write(2)` reaches `semfsd` before it returns. By default the kernel keeps no names or attributes either (entry and attribute timeouts 0, WinFsp `FileInfoTimeout=0`), so a change from another node shows on the next call. `--cache-timeout SECONDS` lets the kernel keep names and attributes (FUSE `entry_timeout` and `attr_timeout`, WinFsp `FileInfoTimeout`) for up to that long, as NFS does with `actimeo`. That is the staleness bound: a size, type or name that another node, or another client of the same `semfsd`, changed can show its old value for up to that long. File contents never come from a cache: every read reaches `semfsd`. A program that sizes its read from a stale `stat` can still read too little. This mount's own changes go through the kernel, which updates or drops what it keeps (create, write, truncate, rename, unlink), so they show at once. A missing name is never kept (negative timeout 0), so a file created elsewhere is found on the next lookup. A call that fails with `EIO` may still have been applied; its cached entry can then be stale for up to the timeout. OpenBSD's base libfuse FUSE 2.6 API has no `fuse_config`, so the option changes nothing there; pkgsrc fuse on NetBSD receives it as `entry_timeout` and `attr_timeout` mount options. The FUSE loop is forced single-threaded (`-s`) because there is one connection and one request in flight. `xattr` and symlinks are not implemented and fail closed through FUSE's default errors.

Build: `make semfs_fuse` uses `pkg-config fuse3` (macOS: macFUSE; FreeBSD: `pkg install fusefs-libs3`; Debian/Ubuntu: `apt install libfuse3-dev`). On NetBSD it builds against pkgsrc fuse 2.9 (`SEMFS_FUSE26`, FUSE 2.6 wrappers) when `/usr/pkg/include/fuse/fuse.h` and `libfuse.so` exist, else against base librefuse. Without any of them the target prints a skip message; `make test` does not need it, and `test_p9_client` tests the client without FUSE. The fuse3 headers need C11.

Usage: `./semfs_fuse --socket PATH [--cache-timeout SECONDS] MOUNTPOINT [FUSE options]`; `semfsd` must be running, or `semfs_fuse` exits with an error. `sh test_fuse_mount.sh` is a manual kernel mount test (not in `make test`): read, `>`, `>>`, truncate, rename, a second `semfsd` synced over localhost that must see a file written through the first mount. `test_crash.sh` with `MOUNT=fuse` kills `semfsd` under a writer on the mount; the mount stays up and reconnects.

Clients by platform:

- 9P: `semfsd` serves `sf_p9_handle` on a local `AF_UNIX` socket. Linux v9fs mounts it (`trans=unix`); `sh test_9p_mount.sh` is the manual mount test and passes on Raspberry Pi OS (kernel 6.12). plan9port `9p` should work but is not tested. Kernel clients that need TCP (for example macOS `mount_9p`) are not supported.
- FUSE: `semfs_fuse` on macOS (macFUSE), FreeBSD (`fusefs.ko`), Linux (`libfuse3`) and NetBSD (pkgsrc fuse 2.9 + perfused), through `semfsd`'s socket. Tested on the current code on macOS and NetBSD 11.1 (local VM, amd64 emulated); FreeBSD and Linux FUSE passed on 0.1.0, when the adapter still opened the WAL. Base librefuse on NetBSD still has the read-size and lookup bugs listed in README Known limits. pkgsrc fuse's `perfuse_open` asks for 2 MiB socket buffers, above NetBSD's default `kern.sbmax` (256 KiB), and keeps the 8 KiB default on failure; `semfs_fuse` sets `PERFUSE_BUFSIZE=196608` before mounting. perfused returns ENOSYS for `pathconf` ACL names, so `mv` of a non-empty directory (its `cp -p` fallback) fails there; `test_fuse_mount.sh` copies and deletes directly.
- NFS: `semfsd --nfs-port` serves NFSv3 on `127.0.0.1` for the NFS clients built into macOS, Linux, the BSDs and Windows Pro/Enterprise (see [NFSv3 loopback server](#nfsv3-loopback-server)). `sh test_nfs_mount.sh` mounts two synced nodes with the OS client and passes on macOS 27, OpenBSD 8.0 and NetBSD 11.1 (local VM, amd64 emulated); the other clients are not tested. NetBSD's `mount_nfs -o port=P` stores P in host order where the kernel reads network order, so the NetBSD test branch passes the byte-swapped value; mounting without `port=` uses the portmapper reply and works.
- Windows: `semfsd` runs natively and serves 9P on an `AF_UNIX` socket (Windows 10 1803 or later) and NFSv3 with `--nfs-port`. The Windows kernel has no 9P or FUSE client: `semfs_fuse` mounts through WinFsp (installed by the user), and Windows Pro/Enterprise can mount the NFS server with its own Client for NFS. CI tests both on `windows-latest` with `test_win_mount.sh`. Mobile is not supported.

## WAL sync over `wirebus`

`sync.h`/`sync.c` send raw WAL records (`SFW1`, including key/value/CRC) as fragments inside the `wirebus` v2 DATA payload.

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

The maximum fragment payload is 1020 bytes, which fits in the `wirebus` payload (`WB_BODY` 1184, or 1182 with XOR). A large record is split in order; the receiver reassembles it in the fixed `SfSyncRx` buffer, then validates the WAL header, CRC and seq.

Packing. `semfsd` sends one payload per 2.5 ms slot, so one record per payload would cap sync at 400 records/s. A payload therefore carries either one fragment of a split record, or several whole records back to back, each as a one-fragment frame (`frag_count` 1, header + `total_len` bytes), up to 1020 bytes. The receiver applies the frames in order and stops at the first one that is neither merged nor a duplicate (a gap or an invalid frame); records before it stay merged. A frame with `frag_count` > 1 is valid only alone. On localhost with 316-byte records: 122 KB/s with one record per payload, 363 KB/s packed.

Catch-up over TCP. The 2.5 ms slot keeps live latency low but caps a link near 400 KB/s, so a long backlog (a new node, or one back after a week offline) would take minutes. Bulk data over UDP should be congestion-controlled (RFC 8085 §3.1), and replicated systems keep the two jobs apart: Raft has AppendEntries and InstallSnapshot, PostgreSQL streams WAL over TCP. So with `--sync-key`, a sender more than 1000 records (`BULK_MIN`) ahead on a link opens one TCP connection to the peer's sync address (same port number as UDP) and sends the backlog there, paced by the kernel's congestion control.

Each TCP frame is `len[2]` (big-endian) + one sealed message as on UDP (`epoch[4] counter[8] ciphertext tag[16]`). Its keys come from the same derivation with channel byte `b` in place of `0` (see Sync security), so the TCP counter, which also starts at 0, never shares a (key, nonce) pair with UDP.

1. Sender → receiver: hello, plaintext `'S' 'B' 1 seq[8]` with seq 0.
2. Receiver → sender: hello with seq = `agreed + 1` for that link. The stream starts there, with no gap. `agreed` is kept in memory only, so after a receiver restart the stream starts at 1 and records already merged are sent again and dropped as duplicates. A hello from a sender that restarted carries a higher epoch; the receiver resets `agreed` to 0 before it replies (see Peer restart), so the reply is 1.
3. Sender → receiver: payloads of up to 16 KiB laid out as in Packing (one fragment, or whole one-fragment records), durable records only.
4. The sender closes once its whole log is sent. The receiver then asks for `agreed + 1` once on `wirebus`, and live records continue there.

While a stream runs, the receiver ignores record payloads from that peer on `wirebus` (heartbeats and gossip still count), and the sender sends only heartbeats there and ignores resend requests. A daemon runs one stream in each direction; another sender is refused and retries after 2 s. Timeouts: the receiver waits 2 s for the hello, the sender 5 s for the reply; 5 s without progress. Any failure (refused, timeout, a frame that fails verification, a gap) closes the stream and `wirebus` carries on from `agreed + 1`. TCP makes catch-up faster but never decides what is merged. A node does not stream back to a peer that is streaming to it, since those would be the peer's own records; it follows afterward. Each side handles about 256 KiB per loop pass, so the 2.5 ms slots of other links stay on time.

`make_durable` runs only when a record not yet on disk is about to leave. Running it every slot would make a node merging a stream call `F_FULLFSYNC` 400 times a second.

Measured on localhost (macOS arm64): 100,000 records of 316 B at 0.363 MB/s on `wirebus` alone and 86 MB/s over TCP; 30,000 records of 2 KB at 99 MB/s; in a chain A-B-C, C has all 100,000 records 0.71 s after A starts. At that rate the receiver's profile is dominated by HMAC-SHA256 and one `writev` per merged record. `test_daemon.c` runs 3000 records over TCP and again with a listener that never answers (wirebus only), and checks that both end in the same state.

### N-node replication (version vector + LWW)

Topology: every daemon has 1..`SF_SYNC_PEERS_MAX` (default 8) peers, and records are forwarded, so any connected graph (mesh, chain, star) converges. Mechanisms and their sources:

| Mechanism | Basis |
|---|---|
| Lamport timestamp per write, total order `(lamport, origin)` | Lamport, *Time, Clocks, and the Ordering of Events*, CACM 1978 |
| Dot `(origin, oseq)` + version vector (highest contiguous oseq per origin) for dedup | Parker et al., *Detection of Mutual Inconsistency*, IEEE TSE 1983; Almeida et al., *dotted version vectors*, DAIS 2014 |
| Per-link anti-entropy: the sender's log is replayed in order, the receiver dedups per dot and forwards | Demers et al., *Epidemic Algorithms*, PODC 1987; Petersen et al., *Bayou anti-entropy*, SOSP 1997 |
| Last-writer-wins register per key (commutative, idempotent) | Shapiro et al., *CRDTs*, SSS 2011 |
| Tombstone GC once causally stable (matrix clock) | Wuu & Bernstein, *Replicated Log and Dictionary*, PODC 1984 |

Rules:

- Per-link acceptance (`SfSyncRx.agreed`): only the peer's local record `agreed + 1` is processed. `seq <= agreed` is a duplicate; `seq > agreed + 1` is a GAP (request a resend from `agreed + 1`). Each link replays the peer's log in order.
- Merge (`sf_index_commit_remote`): if the dot has `oseq <= vv[origin]`, it is a duplicate. If `oseq == vv+1`, compare `(lamport, origin)` with the key slot's timestamp (tombstones included). If the record wins, it is written as-is (original timestamp) to the local WAL. If it loses, it is written as a NOOP (dot only, no key/value) so the version vector stays contiguous and the record can be forwarded.
- Replay does not compare timestamps: a record enters the WAL as PUT/DELETE only if it won at append time, so local WAL order is already winner order. Replay is deterministic and matches the live state (tested with random restarts in `test_converge.c`).
- Fail-closed: a record is rejected if there is a gap in one origin's stream, if the origin equals self (the dot came back, for example after restoring a backup), or if an unknown origin carries a timestamp `<= gc_watermark` (it could revive a key whose tombstone was already GCed; this is the "death certificate" problem of Demers 1987, Cassandra's *zombies*). `gc_watermark` is the highest stamp of any tombstone at or below the GC horizon, dropped yet or not, including deletes of unknown keys skipped for that reason, and at least the stamp of the last `HORIZON` record. It follows from the records and the horizon alone, so replaying a compacted log rebuilds it.
- Restore from an older copy of a node's own WAL (same origin, shorter log): its peers may hold writes of that origin that the copy lacks, and a new local write would reuse one of those dots with other contents, which the peers would drop as a duplicate. `semfsd` detects it when a peer's heartbeat gossips a write count for the node's origin above the node's own, or a peer offers a record of that origin above it. From then on the node refuses local writes (logged once) and stays frozen until it exits; it still serves reads, and its link to that peer stops at the first record of its own origin, as for any rejected record. To make it writable, start it with a new, empty WAL: it gets a new origin and takes in the whole log, including the writes the copy lacked. Limit: writes accepted before any peer was heard from (restored while every peer is unreachable) reuse dots, and if the peers then hold no more writes of that origin than the node, nothing detects it. Do not bring a node back from a backup of its WAL while its peers keep a newer log; start it empty.
- Node identity: an `IDENT` record with a random 32-bit origin (`/dev/urandom`, fallback clock+pid) is written before the first local write, so `semfsd`, `semfs_fuse`, and `chrono` never share dots. The sync daemon writes it at start so it can announce it from the first heartbeat.
- New node: a sync daemon whose WAL holds no write of its own rejects local writes (`frozen`) until it has caught up with every peer's log once, also when it is restarted before that. Its timestamps then sit above the GC horizon its peers use.
- Result: clients see an old value replaced by the winning value, with no rebase or temporary rollback.

### Tombstone GC

Tombstones (dead slots that keep their timestamp) make late-arriving old writes still lose. A tombstone with timestamp `T` may be discarded when `T <= H`, where:

```
H = min( own lamport,
         for every known node o: L_o if vv[o] >= n_o, otherwise 0 )
```

`(n_o, L_o)` is node o's snapshot (its oseq and its Lamport clock at the same moment), spread by gossip in heartbeats and forwarded between nodes; snapshots only grow. H is 0 while any direct peer has not been heard from yet, or while any origin in the version vector has never sent a snapshot. Correctness: every write of o after the snapshot has a timestamp `> L_o >= T`, and we already hold every write of o before it (`vv[o] >= n_o`).

- Without peers (FUSE, `semfsd` without sync), the recorded horizon is capped at the highest existing Lamport, not "infinity", so the same WAL can later be used with sync without discarding tombstones that are still needed.
- Collection runs when a record cannot reserve memory, or before a slot table doubling that the memory cap would not allow. It first records a `HORIZON` with the highest stamp it drops, so replay discards the same tombstones at the same point.
- Standalone, `gc_candidate` is `UINT64_MAX` in memory, so every tombstone can be collected at once; only the value written to the `HORIZON` record is capped as above. Tombstones from v1 records (origin 0) are always collectable.
- Membership is open: a node never heard from before that writes with a low timestamp is rejected rather than causing divergence.

### Reclaim at a cut

`semfsd --wal W --reclaim CUT` runs offline with every daemon stopped. `--members` prints, after the writer table, a `cut` digest: SHA-256 over the origins sorted by id and their version-vector counts. The version vectors must be equal on every node before reclaiming: each node's `--members` must print the same `cut`, which is the proof that every node holds every record up to that point. A node whose digest differs refuses `--reclaim` without touching the WAL.

Reclaim compacts with two extra rules: every dead v3 commit or delete (not a head) becomes a `NOOP` regardless of its stamp, and every chunk record not reachable from a live head's version tree (pages and data chunks, depth 1-3) becomes a `NOOP`. Heads, reachable chunks and v2 rules stay exactly as in normal compaction. It first records a `HORIZON` at the highest tombstone or live rename record, so a kept rename record cannot bring back an old name. The effective legacy v2 kill is carried in the version header, so its chain need not stay. The same replay-and-compare check runs before replacing the log, so the copy must replay to the same heads and version vectors. Because every node held every record at the cut, dropping dead commits and unreachable chunks is safe; after reclaim the daemons can restart in any order and catch up over the gap-free NOOP records. Run it on every node with the same `CUT`.

### Retire: removing a lost writer

A node that is gone for good never sends a new snapshot, so H stops rising (the usual GC problem with dynamic membership; Bauwens & Gonzalez Boix, VMIL 2019). The operator removes it with `semfsd --wal W --retire ORIGIN`, offline because the daemon locks the WAL. This writes a `RETIRE` record (target origin + `vv[target]` on that node) with the issuing node's dot, so it is replicated, deduped, and replayed like any other record (Bayou also models retirement as a *write*, Petersen et al. 1997).

- Cut: several RETIREs for the same target combine by maximum (commutative). Every target record up to the cut exists on its issuing node, so it is guaranteed to spread. A minimum cut could instead make a node that already holds records above it diverge from the others, and its link stalls (found by `test_retire` in `test_sync.c`).
- Horizon: the target is skipped once `vv[target] >= cut` on this node.
- Target records after the cut are rejected only if their timestamp is `<= gc_watermark` (they could revive a key whose tombstone was discarded). A higher timestamp beats any discarded tombstone, so it is safe to apply on every node.
- A retired node rejects local writes (and prints a warning when it learns it was retired), because its writes no longer hold back GC. It rejoins with a new WAL (new origin).
- Operator precondition: the target is really dead and all its writes have spread (`--members` shows the same write count on every node). Cassandra's `nodetool removenode` has the same precondition.

### Fragments and control

- A fragment ahead of `next_frag`, a later record's fragment while an older record is incomplete, or a first fragment that is missing starts a fragment gap (`SF_SYNC_FRAG_GAP`) without changing the reassembly offset; the receiver requests the missing fragment. A split record's first fragment past `agreed + 1` is a record gap (`SF_SYNC_GAP`) and is not reassembled, so an out-of-order `wirebus` frame for a future record cannot leave partial state that refuses the next in-order frame over TCP. Fragments below `next_frag` and a bad magic/version/length/CRC are rejected with `SF_SYNC_INVALID` without changing state. A peer record rejected by merge is logged to stderr once and the link stops there (fail-closed): nothing more from that peer is merged, deletes included, until space is freed locally, and the sender keeps offering the record (UDP every 20 ms, TCP every 2 s). Only a complete record that fails to parse is logged once per link as unparseable, with the peer's session id and its version byte, and nothing is merged from it; a bad fragment, a sequence mismatch or a frame rejected at its header is not logged that way.
- Handshake: the peer's first heartbeat carries its WAL format in the `FM` entry: `3` for this release. A peer with no `FM` entry is format 2. If the formats differ, the node sends no record and no catch-up stream, merges nothing from that peer, and logs once per peer and run: `peer SESSION uses WAL format N, this node M: not syncing; run the same format on both`. Heartbeats continue so both sides log, and no link mixes formats. A rolling upgrade therefore splits the cluster into format-2 and format-3 parts until every node is upgraded; v2 records written meanwhile are valid history for v3 nodes and concurrent versions show as conflicts. A TCP catch-up stream waits for the handshake before its hello is answered, so a sender that saw the receiver's heartbeat first cannot have its stream accepted and dropped before the receiver saw its own; while its hello waits, the sender keeps sending heartbeats.
- `sf_sync_send_wal` reads local records in order through `sf_wal_read` and splits them into the emit callback.
- Catch-up hello (`SB`): 11-byte payload `SB` + version 1 + `seq` u64, only on the TCP catch-up stream (see Catch-up over TCP).
- Resend (`SR`): 11-byte payload `SR` + version 1 + `seq` u64. On a record GAP, a `wirebus` playout gap between records, or a heartbeat showing the peer has records not yet merged (`tip > agreed + 1`), the receiver requests `agreed + 1` (at most once per 20 ms per link); the sender resets that link's cursor.
- Fragment resend (`SF`): 13-byte payload `SF` + version 1 + `seq` u64 + `frag_index` u16. On a fragment gap, a `wirebus` playout gap while a record is being reassembled, or a heartbeat tip while a record is incomplete, the receiver requests the first missing fragment (at most once per 20 ms per link). The sender rewinds that link's cursor to the record and starts at `frag_index` (reading the record from the WAL), then continues with the records after it. After four `SF` sends for the same gap it falls back to `SR`, so a peer that ignores `SF` still recovers by whole-record resend. This makes a lost fragment on a large record cost the rest of that record, not the whole record from fragment 0.
- Heartbeat (`SH`): `SH` + `tip` u64 + `count` u8 + `count` × (`origin` u32, `n` u64, `lamport` u64), at most `SF_INDEX_ORIGINS_MAX + 3` entries (a static assert checks it fits in one payload). The first origin-0 entry carries the sender's run id in `n` (`lamport` 0), random at each start (see Peer restart); the next origin-0 entry carries `"FM"` `0x0000` and the WAL format u32 in `n` (`lamport` 0). Gossip already skipped origin 0 and reads only the first origin-0 entry for the run id, so older nodes ignore the `FM` entry, and a heartbeat without it is still accepted as format 2. The old 2- and 10-byte formats are still accepted.

## Sync security

`--sync-key FILE` (≥ 32 bytes, regular file with mode `0600`) enables `auth.c` around every `wirebus` datagram (data, parity, SACK):

```
epoch[4] counter[8] ciphertext[n] tag[16]      (28-byte overhead, MTU 1200 → 1228)
```

- Keys per (sender, receiver) pair: `enc = HMAC(psk, "sfe\0" || sender_be32 || receiver_be32)`, `mac = HMAC(psk, "sfm\0" || sender_be32 || receiver_be32)`. The TCP catch-up stream uses `"sfeb"` and `"sfmb"` in place of `"sfe\0"` and `"sfm\0"`. A node with several peers uses the same epoch and a counter starting at 0 on each link; since keys differ per link, the keystream never repeats, and a packet sealed for one peer fails verification at another. Every node holding the PSK is trusted: forwarded records are not authenticated per origin.
- ChaCha20 encryption (RFC 8439) with nonce `epoch || counter`, then HMAC-SHA256 over header + ciphertext, truncated to 16 bytes (*encrypt-then-MAC*). The tag is compared in constant time before decryption.
- `epoch` is read from `WAL.epoch`, incremented, raised to the current Unix time in seconds when that is higher, written in place and fsynced (plus a directory `fsync` when the file is new) before the first packet is sent. The keys depend only on the session ids, so the clock is what keeps the epoch rising when a node starts under the same session with another WAL, and so a new `WAL.epoch`: without it, the new run would start at epoch 1 again, reuse (key, nonce) pairs of the earlier run, and its packets would be dropped as replays until its counter passed the earlier run's. The daemon then waits until the clock has passed its epoch (at most 2 s, usually under 1 s), so the next start gets a higher one unless the clock is set back. The file has fixed-width 22-byte lines: line 0 is the own epoch, then one `session epoch` line per peer; old single-peer files are still readable. The highest authentic peer epoch is stored too, so packets from an old epoch (recordings of a previous session) are rejected, also after a restart. The file is rewritten whole and `ftruncate`d, so old peer lines are not read back; if a session appears twice, the highest epoch wins. Within one epoch, a 64-packet sliding window over `counter` (RFC 4303 §3.4.3) rejects replayed packets, also after the `wirebus` stream is reopened. The window is not saved: after the receiver restarts, packets recorded in the peer's current epoch are accepted once more.
- Packets that fail verification are dropped silently, like lost packets; recovery still goes through SACK/resend.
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

- `--wal` opens or creates the WAL with `repair_tail=true`, then rebuilds the index through replay. `--index-mem BYTES` caps the index heap (default 25% of physical RAM, at least 64 MiB, at most 1 GiB on 32-bit); the offline admin modes accept it too.
- `--socket` opens the local 9P listener. Connections are served nonblocking alongside the sync loop in `SF_DAEMON_CLIENTS` fixed slots (default 4, changeable through `CPPFLAGS`), each with its own request/response buffers and `SfP9Session`, no heap. When the slots are full, new connections wait in the listener backlog until one frees up.
- Sync flags are optional. If used, `--sync-port`, `--sync-session`, and at least one `--sync-peer` + `--sync-peer-session` pair are required (paired in order, max `SF_SYNC_PEERS_MAX`; all ids distinct; one address family). `--sync-peer` accepts `IPv4:PORT`, `[IPv6]:PORT`, or `hostname:PORT` (resolved once at start through `getaddrinfo`). `--wifi` enables the `wirebus` Wi-Fi profile. With `--sync-key`, `semfsd` also listens on TCP at the `--sync-port` number for catch-up; if that fails it warns and syncs over UDP only.
- When idle, the sync sender sends an `SH` heartbeat payload every 2.5 ms so the `wirebus` DATA sequence stays contiguous and the receiver does not see a gap. WAL fragments are sent only on the same tick and are not interleaved with heartbeats. The heartbeat carries the sender's WAL tip and origin snapshots (format under Fragments and control). A receiver that has not merged up to that tip (`tip > agreed + 1`) requests a resend from `agreed + 1`, or the missing fragment when a record is partway reassembled (at most once per 20 ms). This covers the stall where the last record, or the resend request itself, is lost and no later record would trigger gap detection. If a peer is silent for more than 1 second (process paused, network down, host overloaded), `wirebus` closes the receive stream permanently; `semfsd` reopens it and requests a resend from `agreed + 1`. Without this, sync would stop for good after a short pause (found on the Pi; tested with a 1.5-second SIGSTOP in `test_daemon.c`). The same path recovers when the sender's non-wrapping `wirebus` seq runs out (after about 124 days at 400 packets/s): the sender starts a fresh stream, and the receiver closes the old one after 1 s and reopens. No test covers this case.
- Peer restart. The per-link sync cursor starts at WAL seq 1 on every start, and the restarted peer may have another log (same, longer, shorter or different WAL), so `agreed` from its previous run no longer says which of its records were merged. When a receiver sees that a peer restarted, it sets `agreed` for that link to 0 and asks for seq 1; the peer's log is read again and records already held are dropped by dot. Signals: with `--sync-key`, a higher authentic peer epoch on UDP or in a TCP hello, seen before any record of the new run (the `wirebus` stream from that peer is reopened at once); without a key, a change of the run id in the peer's heartbeat. Without a key the restart is seen at the first heartbeat of the new run, sent when the peer has nothing queued for that link; records that arrive before it may be dropped and are read again after it. If the new log is longer, a record past the old `agreed` may be one merge refuses (its origin's earlier records were among those dropped); the peer then keeps offering it and never idles. A peer's log holds each origin's records in order, so a record refused for a gap in its origin's dots shows that `agreed` counted another run: the receiver reads that peer once more from seq 1. A record refused again after that pass, or for any other reason (capacity, watermark, own origin), is logged and asked for again from `agreed` as before. If the receiver merged records of the peer before it learned any run id (the previous run was sending its log the whole time, and stopped before its first heartbeat was played), it cannot tell which run they came from, so the first run id it sees resets `agreed` too. Without a key this costs one extra pass over a peer's log when a receiver starts while that peer is sending it records. A false signal costs one more pass over the peer's log, never a record. A peer running older code sends no run id, so without a key its restart is not seen, and records it sends with a seq at or below the old `agreed` are dropped until the receiver restarts. Concurrent writers on any node are safe (see N-node replication).
- Offline admin (without `--socket`): `--members` prints every origin with its write count (`vv`) and status (`self`/`active`/`retired`), then `cut <digest>` for the version vectors. `--retire ORIGIN` writes a RETIRE record and exits; it fails for an unknown origin, for self, or when this node has already been retired. `--compact` compacts the WAL (see WAL) and prints the size before and after. `--reclaim CUT` checks the cut digest and runs the reclaim compaction, printing the size before and after.
- `SIGINT`/`SIGTERM` stop the loop, close connections, commit every open session, `fsync` the WAL, close and unlink the socket, then exit. A restart recovers state from the WAL. The loop also commits sessions idle for 30 s.

## Cross-OS mount plan

Implementation order:

1. Local API (`index.h`): done.
2. 9P2000 server (`p9.c` + `semfsd`): done, tested end to end by `test_daemon.c` and `test_p9_server.c` with their own clients. Linux v9fs (`trans=unix`) passes `test_9p_mount.sh`; plan9port is not tested; TCP is not implemented.
3. FUSE client (`semfs_fuse`, a 9P client of `semfsd`): done; the kernel mount test and the crash test pass on macOS (macFUSE) and on NetBSD 11.1 (pkgsrc fuse + perfused, local VM amd64 emulated). FreeBSD 15.1 (fusefs) and Linux (fuse3) passed with the earlier adapter that opened the WAL itself.
4. NFS loopback (`nfs.c` + `semfsd --nfs-port`): done, tested end to end by `test_nfs_daemon.c`; the kernel clients of macOS, Linux, FreeBSD 15.1, OpenBSD 8.0 and NetBSD 11.1 (local VM, amd64 emulated) pass `test_nfs_mount.sh`; NetBSD also passes `test_crash.sh` with `MOUNT=nfs`.
5. Windows: `semfsd` with 9P and NFS runs natively (see [Windows](#windows)); a mount through the Windows NFS client is untested, `semfs_fuse` (WinFsp) is not ported. Mobile: no client.

Mounts are 9P clients of `semfsd` and never touch the WAL. A write from a mount goes to the WAL first, then the index is updated, then the sync engine sends the delta.

## Windows

The same sources build as native Win32 programs with mingw-w64 (`wirebus/os.h`, `wirebus/os_win.c`). The WAL format, the sync protocol and the tests are the same; these mappings differ:

- Durability: `sf_wal_durable` and `fsync` call `FlushFileBuffers`, which writes the file data, its metadata and the NTFS log to stable storage. A record is reported durable only after it returns success.
- Directory sync: a directory cannot be flushed without opening it for writing, so `sf_wal_sync_dir` only checks that the directory exists. Renames use `MoveFileExW` with `MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH`, which returns after the rename is committed to the NTFS log.
- Compaction: Windows cannot replace a file that has a handle open, so `sf_wal_replace` closes the live WAL before the rename and opens the result. If the rename fails, the old WAL is opened again and the call fails.
- Locking: `LockFileEx` takes an exclusive lock on one byte at offset 2^62, far past any record, because Windows range locks are mandatory and would otherwise block reads of the log. The lock is held per handle, so a second `sf_wal_open` in the same process also fails; the dev/inode registry stays as the first check. Files are opened with full share mode, so `unlink` and `rename` behave as on POSIX (POSIX delete semantics where the file system supports them).
- Socket: `AF_UNIX` stream sockets need Windows 10 1803 or later. The socket file is a reparse point that `stat` reports as `S_IFSOCK`. Its mode `0600` becomes a protected DACL with full access for the current user, SYSTEM and Administrators, set before `listen`. `stat` reports group and other bits from allow entries for any other account, so the `--sync-key` file check (`mode 0600`) refuses a key readable by other users; `icacls KEY /inheritance:r /grant:r %USERNAME%:F` fixes it.
- Signals: Ctrl+C, Ctrl+Break, closing the console, logoff and shutdown stop the daemon as `SIGINT`/`SIGTERM` do.
- Random: `BCryptGenRandom` replaces `/dev/urandom` for the origin id and the run id.
- NFS: Windows has no uid, so files are reported as owned by uid and gid 4294967294 (-2), the default anonymous identity of the Windows NFS client. The NFS write verifier uses `GetSystemTimePreciseAsFileTime`.
- `semfs_fuse` builds against WinFsp's FUSE3 headers and loads `winfsp-x64.dll` from the install folder recorded in the registry (`HKLM\Software\WinFsp`, 32-bit view), so the program needs no DLL on `PATH`. WinFsp ignores `fuse_config` from `init`, so `open` and `create` set `direct_io` themselves and `main` adds `-o ThreadCount=1,FileInfoTimeout=0,uid=-1,gid=-1`: one dispatcher thread (with `-s` alone WinFsp still starts its default number of dispatcher threads), no attribute cache, the mounting user as owner. `readdir` passes each entry's attributes (`FUSE_CAP_READDIRPLUS`), or WinFsp would send a `getattr` per entry. The volume is case-sensitive.

## Prototype file layout

- `DESIGN.md`: this document.
- `wal.h`, `wal.c`: append-only WAL API and implementation.
- `index.h`, `index.c`: WAL replay into a fixed-arena path/tag/edge index.
- `p9.h`, `p9.c`: 9P2000 message handler on top of WAL + index.
- `p9_server.h`, `p9_server.c`: `sf_p9_listen`, the owner-only `AF_UNIX` listening socket.
- `nfs.h`, `nfs.c`: NFSv3, MOUNT v3 and portmap v2 call handler (ONC RPC, XDR) on top of WAL + index.
- `p9_client.h`, `p9_client.c`: blocking 9P2000 client of a `semfsd` socket.
- `semfs_fuse.c`: high-level FUSE3 mount on top of `p9_client` (build uses `pkg-config fuse3`; on Windows, WinFsp's headers).
- `bench_mount.c`: timings of file operations in a folder or straight over 9P, and the 9P reads the mount tests check with.
- `sync.h`, `sync.c`: WAL record fragmentation and reassembly in the `wirebus` v2 payload, plus the duplicate/gap guard.
- `semfsd.c`: daemon and CLI for WAL + index + AF_UNIX 9P + loopback NFS + wirebus sync.
- `auth.c` / `auth.h`: SHA-256, HMAC-SHA256, ChaCha20, and sync packet seal/open.
- `test_auth.c`: official crypto vectors, tamper, wrong key, reflection, epoch replay, in-epoch replay window, per-link and per-channel key isolation, in-place open.
- `test_wal.c`: replay, re-append, torn tail (including a torn record followed by zeros), damaged CRC, locks, v1/v2/v3 records, torn v3 tails, the read window after truncate and reopen, and a failed append (file size limit) that leaves no bytes behind.
- `test_durable.c`: heartbeats and a daemon start flush the WAL first; after a failed flush nothing is announced.
- `test_index.c`: index reconstruction, tombstones, directory listing, tags, edges/backlinks, duplicate seq, create/remove/rename, reads after compaction (offsets move), a flipped value byte (EIO), allocation failure at each growth point, 1M-entry churn, a log needing more than the cap failing the open, sessions (LRU cap, 30 s idle commit, one flush per multi-write session, namespace commit first), a power-loss cut at every record boundary and inside every record of a multi-write session script, and conflict names (exact UTC name, collision `-oseq`, 255-byte stem cut, hidden real path, materialize on write, delete promoting a conflict head).
- `test_reclaim.c`: horizon-gated v3 commit compaction, reclaim at a cut with unreachable chunk drop, refused digest mismatch, post-reclaim sync.
- `test_model.c`: reference model checker: 3-5 real `SfWal` + `SfIndex` nodes, random sessions, deletes, renames, conflict-name operations, crashes cut back to the durable point, compactions, and random per-link delivery in log order; a brute-force model predicts every node's heads, listing and contents after every step.
- `test_p9.c`: the 9P protocol (version, attach, walk, open, create, read, write, stat, wstat, remove, clunk, error).
- `test_p9_server.c`: runs the real `semfsd` and tests its socket: `0600` mode, refusal to replace a non-socket, split frames, disconnect, short/oversized frames, create/remove, and WAL persistence after shutdown.
- `test_nfs.c`: every NFSv3, MOUNT and portmap procedure through `sf_nfs_handle` with hand-encoded calls, error and limit cases, `UNSTABLE` staging, `DATA_SYNC`/`FILE_SYNC`/`COMMIT` durability with a failing `fsync`, `READDIR` paging while entries change, then a deterministic fuzz loop over truncated and changed calls.
- `test_nfs_daemon.c`: a real `semfsd --nfs-port` over TCP and UDP: NFS write read over 9P and back, an NFS `UNSTABLE` write and a 9P write sharing one session on a path, fragmented and pipelined records, handles and a new write verifier after restart, hostile records, bad ports.
- `test_nfs_mount.sh`: manual; two synced nodes, each mounted with the OS's NFS client.
- `test_p9_client.c`: the 9P client against `sf_p9_handle` in a forked child (every operation and its errno, `msize` 65536 and 256, deep walks, short `Rwrite`, broken, missing and late replies, bit flips) and against a real `semfsd` (held-fid handles, open/read/write/truncate/sync/clunk and their 30-fid limit, death, reconnect, WAL contents after stop).
- `test_sync.c`: large-record fragmentation, idempotent replay, gap/resend, out-of-order fragments, invalid magic, and cross-node transfer over the `wirebus` transport.
- `test_daemon.c`: end-to-end test of two `semfsd` instances: several concurrent 9P sessions on node A; 9P write on A → `wirebus` sync → 9P read on B; write back on B → sync back → 9P read on A; graceful shutdown; WAL persistence after restart. It also runs `chrono run --wal` on node A, syncs the `p/chrono/<start_seconds>-<pid>` record to node B, reads the event over 9P on B, then checks the WAL/index after stop. This pair uses `--sync-key` (encrypted) and checks the contents of `WAL.epoch`; a key with mode `0644` is rejected. With and without a key, a peer restarts with another, shorter WAL (over TCP with a key) and then with the same WAL; the other node must hold all of its log and later writes, each dot once. A node restored from an older copy of its WAL must refuse local writes.
- `test_file.c`: sparse file model, chunk edges, holes, huge offsets, shrink-then-extend, rename without copying data, and a 100 MiB session power-loss cut test.
- `test_fuzz.c`: fuzzes every parser that takes bytes from a peer or a 9P client (`wirebus` frames, SACK, parity, sealed packets, WAL records and files, sync fragments, 9P requests) with mutated valid input and well-formed input with hostile fields. Checks output bounds, forgery and replay, no trailing bytes in a record, and that the merged WAL replays the same. Deterministic per seed (`./test_fuzz ITERATIONS SEED`).
- `Makefile`: `make test` with no external dependencies. `WB_DIR` points to the `wirebus` sources (default `../wirebus`); `CHRONO_DIR` points to the `chrono` module for the trace integration test (default `../chrono`).

## Criteria for moving to the next stage

- All WAL, index, 9P, socket listener, `wirebus` sync, end-to-end daemon, and 9P client tests pass on Mac, Pi, and FreeBSD with sanitizers.
- `semfs_fuse` passes the manual kernel mount and crash tests on macOS, FreeBSD, Linux and NetBSD 11.1 (pkgsrc fuse + perfused, local VM amd64 emulated); `semfsd` passes the Linux v9fs mount test and the NetBSD NFS mount and crash tests.
- Next stage: optional `.graph/` projection, mount tests in CI, a TCP transport for other 9P clients, NFS client tests on OpenBSD and Windows.
