# Changelog

All notable changes are listed here. Dates are UTC. Format: [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## Unreleased

### Added

- semfs: NFS `FSINFO` now reports `maxfilesize` `SF_FILE_MAX`, and `FSSTAT` reports the host filesystem from `statvfs` (`f_bsize`, `f_blocks`, `f_bfree`, `f_files`, `f_ffree`; `GetDiskFreeSpaceEx` on Windows) instead of index memory and slot counts. 9P, FUSE and NFS accept sparse files up to `SF_FILE_MAX` and refuse past it. Tests: `test_p9`/`test_nfs` at the limit and past it, `FSSTAT` compared with `statvfs`; mount scripts copy and compare a 5 GiB sparse file and `test_9p_mount.sh` checks `fsync`.
- semfs: v3 compaction turns a dead commit or delete into a v3 `NOOP` only once its stamp is at or below the GC horizon, keeping it above the horizon for delayed nodes; chunk records stay online. `semfsd --wal W --members` now ends with a `cut` SHA-256 digest of the version vectors, and `semfsd --wal W --reclaim CUT` refuses a mismatch and otherwise compacts away dead v3 commits and chunk records unreachable from any live head, checking the replay matches the same heads before replacing the log. Tests: `test_reclaim` covers horizon-gated v3 compaction, reclaim at a three-node cut, digest refusal and continued sync.
- Native Windows build (mingw-w64, Windows 10 1803 or later) of `semfsd`, `chrono`, `probe` and every test in `make test`, through a small portability layer (`wirebus/os.h`, `wirebus/os_win.c`). CI builds and tests it on `windows-latest` in C11 and C99. The programs are single `.exe` files that need only Windows system DLLs.
- semfsd: `--nfs-port PORT` serves NFSv3 (with MOUNT v3 and portmap v2) on `127.0.0.1`, so the NFS client built into macOS, Linux, the BSDs and Windows Pro/Enterprise can mount the tree without a third-party driver. Same index and WAL as 9P; every write is on disk before the reply. Tests: `test_nfs`, `test_nfs_daemon`, and the manual `semfs/test_nfs_mount.sh`.
- semfs_fuse on Windows through WinFsp's FUSE3 layer (WinFsp installed by the user; the DLL is found through the registry). `semfs/test_win_mount.sh` mounts with it, and with the Windows Client for NFS, in CI on `windows-latest`; `bench_mount` times file operations on a mount, a local folder and 9P.
- semfs_fuse builds on OpenBSD against base libfuse (FUSE 2.6 API, files created through `mknod`) and on NetBSD against base librefuse. CI runs `make test` (C11 and C99) on OpenBSD 8.0 and NetBSD 11.1 VMs, and `test_fuse_mount.sh` on OpenBSD.
- `semfs/test_nfs_mount.sh` on OpenBSD and NetBSD: node A serves on port 111 for their portmapper lookup, node B is mounted with `port=`.
- `semfs/test_crash.sh`: SIGKILL test on a real v9fs or FUSE mount (`MOUNT=v9fs|fuse|winfsp`). `test_powerloss`: power-cut check.
- `semfsd --compact`: rewrites overwritten writes as 48-byte `NOOP` headers with the same seq and stamp, checks the copy replays to the same index, then renames it into place.
- `semfs/p9_client.[ch]`: blocking 9P2000 client with a reply timeout and strict reply checks; `test_p9_client` runs it against `semfsd`.
- semfsd: sync heartbeats carry the WAL format (`FM` entry). Peers of different formats refuse each other at the handshake: no record or catch-up stream crosses, and each side logs once per peer and run. A peer record that fails to parse is logged once per link with the peer and the record's version byte. Tests: `test_daemon` fake-peer run.
- `semfs/bench`: measures SHA-256, CRC-32, 64 KiB append plus durable flush, streamed writes plus one flush, and GETATTR, READDIR, lookup, read and replay time with RSS.
- semfs: large files up to `SF_FILE_MAX` (64 TiB) are immutable versions with a depth 1-3 tree of 64 KiB chunks (v3 `c` records) and 12,288-byte page records (1024 ids each), dot ids and holes read as zeros. Sessions keep a 64 KiB chunk buffer and dirty pages, append full/evicted chunks during staging, write pages bottom-up before the commit, rewrite the boundary chunk short on shrink so discarded bytes never reappear, and copy only the tree on rename. Commit trees are validated on apply and remote merge. Dot arrays map each origin's oseq to its WAL offset. 9P, NFS and FUSE allow files up to `SF_FILE_MAX`. Tests: `test_file` (sparse model, chunk edges, 2^32/2^40 offsets, shrink-then-extend, rename without copying, 100 MiB session power-loss cuts), multi-chunk conflict in `test_converge`, large sync in `test_daemon`, large files in `test_nfs`/`test_p9`; `bench_large` covers the large-file rows.
- semfs: WAL records now use version 3 for file versions: a commit carries size, mtime, optional base stamp and inline bytes; a delete carries no value or a 20-byte base stamp. The index keeps version heads: the highest live head shows under the path and concurrent heads under deterministic `.sync-conflict-YYYYMMDD-HHMMSS-origin.ext` names, with `-oseq` on collisions and the stem cut to 255 bytes. Conflict names are readable, unlinkable, renameable and writable (writing first materializes a real file); deleting the shown name promotes a conflict head; a real path hides a derived one and `semfsd --conflicts` lists hidden heads. Legacy v2 records open unchanged and stay LWW among themselves. File mtime is used for 9P/NFS times. Handshake format is 3. Tests: `test_model` reference model checker, `test_index` conflict cases, torn v3 tails in `test_wal`, mixed-format and `--conflicts` in `test_daemon`.
- semfs: writes stage in a per-path session and commit at the protocol's durable points: 9P `Rclunk`/sync `Twstat`, FUSE `flush`/`fsync`, NFS `COMMIT`/`DATA_SYNC`/`FILE_SYNC`; `Rwrite` and NFS `UNSTABLE` replies are no longer durable. A commit is one record and one durable flush; at most 64 sessions are open (LRU commit), an idle session commits after 30 s, a clean shutdown commits all, and namespace operations commit the path's session first. Local 9P/FUSE/NFS clients share one session per path and see staged bytes. Peer-bound flushes wait at most 50 ms while a session stages. 9P v9fs and FUSE saves are atomic per session instead of per write. Tests: multi-write sessions, power-loss cut at every record boundary, session cap/idle/flush count in `test_index`; held-fid `p9_client` handles; shared 9P/NFS session in `test_nfs_daemon`.
- semfs: the index keeps WAL record offsets instead of copying file contents into RAM; slots, hash and keys grow on the heap by doubling under `--index-mem` (default 25% of physical RAM, at least 64 MiB, at most 1 GiB on 32-bit). The 4096-entry and 4 MiB value limits are gone (`SF_INDEX_MAX_ENTRIES`, `SF_INDEX_KEY_BYTES`, `SF_INDEX_VALUE_BYTES`). Reads check the record CRC and key; a flipped value byte fails with `EIO`. Index-full writes are refused before the WAL append; a log needing more than the cap fails to open. Tests: offset reads after compaction, flipped bytes, injected allocation failure, 1M-entry churn.

### Changed

- License is now ISC: the copyright notice must stay with copies. 0.1.0 remains under 0BSD.
- semfs_fuse now needs a running semfsd: it mounts through its socket (`--socket PATH` replaces `--wal PATH`) and no longer opens the WAL. A FUSE mount now syncs, and behaves like the Linux v9fs mount. Renames stay atomic, over an existing name and across directories; a non-empty folder returns `EXDEV` as before. `fallback.[ch]` and `test_mount` are gone.
- semfsd: `Twstat` rename replaces an existing name of the same type (an empty directory over an empty directory) in one step instead of failing, so a Linux v9fs `rename(2)` over an existing file works. A name starting with `/` is an absolute target, for renames across directories. Rename errors use strings Linux v9fs maps to errnos (`EISDIR`, `ENOTDIR`, `ENOTEMPTY`, `EINVAL`, `EXDEV`).

### Fixed

- semfs: a failed WAL flush after an applied commit leaves the session pending and retries only the flush, not a second commit; failed staging writes and truncates restore size, dirty state and touched chunk ids; a shrink removes dirty pages beyond EOF; depth conversion publishes its top only when complete; a page is marked appended only after linking and changed pages clear appended through their ancestors. Compaction and reclaim refuse while sessions exist. Tests: `test_file` shrink/retry/rollback/pending-sync cases and `test_index` compact-while-open and reservation rollback.
- semfs: index allocations and record validation happen before the WAL append, and a forced post-append rollback reloads the index with staged sessions preserved. Dirty session pages and directory list/conflict scratch count against `--index-mem`; allocation products are checked on 32-bit; large legacy v2 files rename as one chunk and a depth-1 commit. Tests: `test_index` reservation, memory-cap, directory-scratch and legacy rename cases.
- semfs: conflict names from long stems and extensions are truncated to fit 255 bytes and the full path limit instead of disappearing, and truncated names colliding in one directory get `-oseq` from the head dot so replicas agree. Capacity and conflict-name scans no longer repeat over all entries or all head pairs. Test: `test_index` conflict name edges.
- semfs: 9P client handles carry their connection generation, so a reconnect cannot reuse an old fid for another file; FUSE write limits use the full 64-bit offset on 32-bit. Legacy reads use `memmove`, zero-length copies skip NULL sources and conflict timestamps use bounded digit formatting (fixes UBSan, ASan and OpenBSD `memcpy` overlap aborts, and GCC format-truncation). Tests: reconnect handle case in `test_p9_client`; ASan+UBSan run and strict malloc runs of `test_index`.
- wirebus: a sender woken once per 20 ms tick could send seven DATA at the tick and the eighth on its next wakeup, 2.5 ms later. That one counted as a batch of its own and, being on time, ended the late run of every batch head, so the schedule never moved and three of eight DATA stayed late. In about one `test_daemon` run in five on NetBSD, a UDP-only catch-up took 14-64 s instead of 2.6 s, and 2200 records took over 20 s. An arrival less than T/2 per number after its batch's first now belongs to that batch.
- wirebus: a batch read over more than T/2 (a slow host, or an XOR between DATA) counted as several. Its on-time tail ended the late run of its head, so the schedule never moved and about a third of each batch stayed late: without `--sync-key`, catch-up of 2200 records on NetBSD took up to 21 s instead of 0.6 s. A batch is now arrivals each under T/2 after the one before.
- semfsd: a sync port that cannot be bound is logged with its error; the TCP catch-up warning gives the error too.
- wirebus: on a 100 Hz kernel (OpenBSD, NetBSD) `poll(1 ms)` sleeps 20 ms, so DATA left and arrived eight at a time. Resynchronization required arrivals 0.5T-2T apart, which batches never are: a receiver a window behind dropped every DATA and closed after 1 s, and one whose first DATA left mid-tick lost the first of each batch for good. Arrivals under T/2 apart now count as one batch, paced when 0.5T-2T apart per number advanced. `test_daemon` passes on the OpenBSD and NetBSD CI VMs and runs there again.
- semfsd NFS: mtime and ctime moved only in their nanoseconds. OpenBSD's client trusts a cached name, or a cached miss, while a directory's seconds stay the same, so a file synced from another node never appeared. The change stamp is now whole seconds.
- Test scripts on OpenBSD: `test_nfs_mount.sh` used `head -c` and `test_probe.sh` used `unlink(1)`, neither of which OpenBSD has.
- wirebus: a receiver whose playout fell a whole window behind the sender dropped every new DATA as outside the window and could stay so until the sender went idle (seen once in about 50 UDP-only catch-ups on a Raspberry Pi, 2 min instead of 3 s). Three paced new DATA past the window now move the playout forward; the skipped numbers count as gaps.
- semfs: replay truncated a record with a damaged length that ended where an older copy of a record started, as if it were a torn tail. It is now refused as corruption, as DESIGN.md says.
- semfs: a node with no IDENT and a full origin table logged and synced an IDENT, then refused the write. It now refuses before writing anything.
- wirebus: a reordered DATA never entered the jitter history, so the LAN target fell to 2 ms and sustained reordering arrived late. Every original arrival is now sampled once against the highest number seen.
- wirebus: with XOR on, a skipped number now reserves (K−1)T plus the jitter target, so parity for a group's first member can still arrive in time; before, LAN with XOR4 recovered 35 of 121 single losses in the fault test without reordering.
- semfs: tail repair cut every valid record after one with a damaged length field, and cut a complete last record whose length was damaged; both now make open fail. A header torn at a sector edge made the WAL fail to open.
- semfs: a rename near the slot limit could stop halfway, leaving a tag on the old name. It is now refused before the first record.
- semfsd: a SIGTERM right after start could kill the daemon before its signal handlers were set, without an `fsync`.
- semfsd: a rejected peer record was logged every 20 ms; it is now logged once.
- semfsd: a peer that restarted under the same `--sync-session` with a different, shorter WAL had its records up to the old position dropped, and its TCP catch-up refused, until the receiver restarted. A receiver now reads a restarted peer's log again from the start (restart seen from the peer's epoch with `--sync-key`, from a run id in the heartbeat without). A node restored from an older copy of its own WAL refuses local writes once a peer shows it holds more of that node's writes, so its new writes no longer reuse dots that peers drop.
- semfsd: a peer that had merged records from a restarted node before it saw any heartbeat of the node's previous run did not notice the restart without `--sync-key`; it now reads that node's log again from the start.
- semfsd: without `--sync-key`, a node restarted with a longer WAL could stall its link for good: a peer that had read the old log skipped as many new records, refused the next, and kept asking for it, so the node never idled to send its new run id. A record refused for a gap in its origin's dots now makes the peer read the node's log once more from seq 1.
- semfsd: with `--sync-key`, a node started under the same session with another WAL (so a new `WAL.epoch`) began again at epoch 1. It reused nonces of its earlier run, and peers dropped its packets as replays until its counter passed the earlier run's. The epoch now starts at the current Unix time in seconds when that is higher.
- chrono: a failed write of the event output now exits 1. SIGINT and SIGQUIT are ignored from before `fork`, not after.
- Docs: macOS benchmark figures are medians of 5 runs on the internal SSD (the table said USB SSD); limits of tail repair, replay, flushing, rename, the replay window and TCP catch-up after restarts are stated.

## [0.1.0] - 2026-12-18

First public release.

### Modules

- `wirebus`: UDP transport v2 with adaptive jitter buffer, selective ACK, deadline-aware retry and XOR parity; `probe` for measurements.
- `semfs`: WAL `SFW1` (v1 and v2 records), fixed-arena index with tags and edges, 9P2000 over `AF_UNIX`, FUSE3 adapter, `semfsd` with N-node sync (version vectors, last-writer-wins on `(lamport, origin)`, relay, tombstone GC by gossiped horizon, `--retire` for dead nodes), optional ChaCha20 + HMAC-SHA256 sync encryption.
- `chrono`: process tracer (`chrono run`), each run stored as one WAL record at `/chrono/<start_seconds>-<pid>`, one line per event.

### Wire and file formats

- WAL ops: PUT 1, DELETE 2, NOOP 3, IDENT 4, HORIZON 5, RETIRE 6. v1 WALs still open.
- Sync keys are derived per (sender, receiver) pair. Peers must run the same version.
- A sync payload carries one fragment of a large record or several whole small records (see `semfs/DESIGN.md`, Packing).
- With `--sync-key`, a peer more than 1000 records behind catches up over TCP on the sync port number: `len[2]` + sealed message, keys of channel `b`, an `SB` hello each way (see `semfs/DESIGN.md`, Catch-up over TCP).

### Performance (measured, see README Benchmark)

- WAL replay reads through a 320 KiB window instead of two `pread` calls per record: 3.4x to 5.6x faster startup.
- Sync packs small records into one 2.5 ms slot: 122 to 363 KB/s with 316-byte records.
- Catch-up over TCP: 100,000 records of 316 B in 0.36 s instead of 85 s (localhost: 0.363 MB/s on `wirebus` alone, 86 MB/s over TCP).
- `make_durable` runs only when a record not yet on disk is about to leave, not every 2.5 ms slot; `sf_wal_read` reads through a window and append no longer seeks per record. With no stream back to a peer that is streaming to us, TCP catch-up went from 57 to 86 MB/s.
- The WAL keeps one read cursor per reader: with several sync links a read no longer rescans the log (4 ms to 1.8 us per read at 40,000 records).

### Testing

- `semfs/test_fuzz`: standard-library fuzzer for every parser that reads network or 9P input (mutated and hostile well-formed input), part of `make test`; run longer with `./test_fuzz ITERATIONS SEED` under ASan/UBSan.
