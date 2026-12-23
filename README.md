# etherforge

etherforge keeps a set of files in sync between a few machines on a local network. Each machine runs `semfsd`, which writes every change to a log on disk and serves the files over 9P; `semfs_fuse` can mount the same log through FUSE instead. Machines exchange log records over UDP with `wirebus`, or over TCP when one has fallen far behind. `chrono` runs a command and stores its process events in the same log.

The code is C11 (C99 for older compilers) on POSIX, and builds as native Win32 programs with mingw-w64. FUSE is the only optional dependency.

> Status: beta. Each guarantee under [Data guarantees](#data-guarantees) is checked by `make test` or by a manual script under [Build and test](#build-and-test); the last results are under [Supported platforms](#supported-platforms). Not covered yet: an external security review and use by anyone but the author. A peer with another WAL format is refused at the sync handshake (see [Known limits](#known-limits)). Sync can be encrypted and authenticated with `--sync-key` (see [Security](#security)).

## Contents

- [Architecture](#architecture)
- [Modules](#modules)
- [Supported platforms](#supported-platforms)
- [Quick start](#quick-start)
- [Build and test](#build-and-test)
- [Usage](#usage)
  - [semfsd: filesystem + sync](#semfsd-filesystem--sync)
  - [Access via FUSE](#access-via-fuse)
  - [Access via 9P](#access-via-9p)
  - [chrono: process tracer](#chrono-process-tracer)
  - [wirebus probe: network test](#wirebus-probe-network-test)
- [Data guarantees](#data-guarantees)
- [Known limits](#known-limits)
  - [Capacity](#capacity)
- [Security](#security)
- [Repository layout](#repository-layout)
- [Development conventions](#development-conventions)
- [Further documentation](#further-documentation)

## Architecture

![Node A with its writers, WAL and index, syncing with nodes B and C](docs/architecture.svg)

- The WAL is the only source of truth. The index is rebuilt from it at startup.
- Every write takes one path: memory reservation, WAL append, apply to index, `fsync`. So the WAL never holds a record that fails to replay.
- `wirebus` only carries bytes. Sync sends WAL records unchanged, with their stamp (origin, oseq, Lamport). Each node keeps a version vector, each key is a last-writer-wins register, and peers relay records, so any number of nodes converge (see [semfs/DESIGN.md](semfs/DESIGN.md#n-node-replication-version-vector--lww)).

## Modules

| Module | Contents | Document |
|---|---|---|
| [`wirebus`](wirebus/) | UDP transport v2: adaptive jitter buffer, SACK, deadline-based retry, XOR parity, `probe` for benchmarks | [DESIGN](wirebus/DESIGN.md) |
| [`semfs`](semfs/) | `SFW1` WAL, graph/directory index, 9P2000 server, `semfsd` daemon with N-node sync (version vector + LWW + tombstone GC), FUSE adapter | [DESIGN](semfs/DESIGN.md) |
| [`chrono`](chrono/) | `chrono run -- CMD` tracer: START/EXIT/RESOURCE events (48 bytes per event) in a ring buffer, optionally written to the semfs WAL | [DESIGN](chrono/DESIGN.md) |

Dependencies: `semfs` uses `wirebus` (transport, `monotime.h`, and on Windows `os.h`); `chrono` uses `semfs` (WAL + index) and `wirebus/monotime.h` (and `os.h`).

## Supported platforms

The code uses C11 + POSIX.1-2008, with a C99 + POSIX.1-2001 fallback for old systems. Byte order is serialized explicitly, so nothing depends on endianness, and `-D_FILE_OFFSET_BITS=64` forces 64-bit `off_t`. Only the optional FUSE adapter is outside POSIX. On Windows, `wirebus/os.h` maps the POSIX calls to Win32 and Winsock; see [Windows](#windows).

Tested platforms. The `make test` columns of the first six rows ran on the current code on 18 December 2026, the CI VM row after them on 19 December 2026. So did these Real FUSE cells: macOS (`semfs_fuse` through `semfsd`'s socket: `test_fuse_mount.sh` and 30 cycles of `test_crash.sh`), FreeBSD 15.1 fusefs (40 cycles of `test_crash.sh`), OpenBSD 8.0 fuse(4) (`test_fuse_mount.sh` in CI) and the Raspberry Pi v9fs mount (60 cycles of `test_crash.sh`). On 21 December 2026 the mount scripts with an added 1 GiB file (copy, SHA-256 compare, rename, truncate) passed on the Pi (v9fs, NFS, fuse3) and FreeBSD 15.1 (fusefs, NFS), `test_crash.sh` passed 60 cycles on Pi v9fs, 2 × 60 on Pi fuse3, 40 on FreeBSD fusefs and 40 on Pi NFS, and a Pi and the FreeBSD box synced over a LAN with `--sync-key` (256 MiB file, same SHA-256; concurrent offline edits gave the same conflict copy on both). On 22 December 2026 on NetBSD 11.1 in a local QEMU VM (amd64 emulated): `make test` C11, `test_fuse_mount.sh`, `test_crash.sh` with `MOUNT=fuse` (20 kills, seed 1), `test_nfs_mount.sh` and `test_crash.sh` with `MOUNT=nfs` (20 kills, seed 1) passed; C99 and sanitizers were not run there. On Windows 11 the CI-built programs ran on a real PC: every test program of `make test` except `test_cli.sh` (no POSIX shell installed there), and sync with a macOS node over a LAN. On 22 December 2026 the same PC built and passed `make test` (C11) in MSYS2, `test_win_mount.sh` with WinFsp 2.1 and with the Windows Client for NFS, and 30 cycles of `MOUNT=winfsp test_crash.sh`. On 23 December 2026 `make test` C11 and C99, the FUSE mount script and `test_crash.sh` (20-30 kills) passed again on macOS, Debian 13 (container, fuse3), FreeBSD 15.1 and OpenBSD 8.0 (VM, arm64), the suites, v9fs and NFS on the Pi (60 kills each), and the NFS mount and crash tests on macOS, FreeBSD and OpenBSD. NetBSD 11.1 (emulated) passed the C11 suite, the FUSE and NFS mount scripts and 20 kills on each; CI passed on Windows with WinFsp and NFS mounts. The other rows, and the other Real FUSE cells, ran on version 0.1.0 (when `semfs_fuse` still opened the WAL itself) and have not been repeated since:

| OS | Architecture | Compiler / libc | `make test` C11 | C99 (`STD=-std=c99`) | ASan + UBSan | Real FUSE |
|---|---|---|---|---|---|---|
| macOS 27 | arm64 | Apple clang | ✅ | ✅ | ✅ | ✅ macFUSE |
| Debian 12 (Raspberry Pi OS) | aarch64 | gcc 12.2, glibc 2.36 | ✅ | ✅ | ✅ | ✅ v9fs (9P), fuse3 |
| FreeBSD 15.1 | amd64 | clang 19.1 | ✅ | ✅ | ✅ | ✅ fusefs |
| FreeBSD 15.1 (lib32) | i386 | clang 19.1 `-m32` | ✅ | - | - | - |
| Windows Server 2025 (GitHub Actions `windows-latest`), native | x86_64 | gcc 16.2 (MSYS2 UCRT64), UCRT | ✅ | ✅ | - | - (no mount) |
| Windows 11 build 26300 (PC), native | x86_64 | gcc 16.2 (MSYS2 UCRT64) | ✅ (`test_cli.sh` skipped) | - | - | ✅ WinFsp 2.1, Client for NFS |
| OpenBSD 8.0 (GitHub Actions VM) | amd64 | clang 22.1.6 | ✅ | ✅ | - | ✅ fuse(4), base libfuse |
| NetBSD 11.1 (local VM, amd64 emulated) | amd64 | gcc 12.5.0 | ✅ | - | - | ✅ pkgsrc fuse + perfused |
| FreeBSD 13.0 (UTM VM) | arm64 | clang 11.0.1 | ✅ | ✅ | - | - |
| OpenBSD 8.0 (UTM VM) | arm64 | clang 22.1.6 | ✅ | ✅ | - (no ASan on this target) | ✅ fuse(4), base libfuse |
| Mac OS X 10.6.8 Snow Leopard (UTM VM) | x86_64 | clang with the 10.6 SDK, built on macOS 27 | ✅ | ✅ | - | - |
| Windows XP + Cygwin 2.5.2 (UTM VM) | i386 | gcc 5.4.0, newlib | ✅ | ✅ | - | - |
| FreeBSD 10.4 userland, 2017 (chroot) | amd64 | clang 3.4.1 | ✅ | ✅ | - | - |
| FreeBSD 9.3 userland, 2014 (chroot) | amd64 | gcc 4.2.1, clang 3.4.1 | ✅ clang | ✅ gcc, clang | - | - |
| Debian 12 (container) | aarch64 | gcc 12.2, glibc 2.36 | ✅ | ✅ | - | - |
| Alpine 3.25 (container) | aarch64 | gcc 15.2, musl | ✅ | ✅ | - | - |
| Alpine 3.25 (QEMU) | x86_64 | gcc 15.2, musl | ✅ | ✅ | - | - |
| Alpine 3.25 (QEMU) | s390x big-endian | gcc 15.2, musl | ✅ | ✅ | - | - |
| Debian 8 jessie, 2015 (container) | aarch64 | gcc 4.9.2, glibc 2.19 | ✅ | ✅ | - | - |
| Ubuntu 14.04, 2014 (container) | aarch64 | gcc 4.8.4, glibc 2.19 | ✅ | ✅ | - | - |
| CentOS 7, 2014 (container) | aarch64 | gcc 4.8.5, glibc 2.17 | ✅ | ✅ | - | - |
| Debian 7 wheezy, 2013 (QEMU, `LDLIBS=-lrt`) | i386 | gcc 4.7.2, glibc 2.13 | ✅ | ✅ | - | - |
| Debian 6 squeeze, 2011 (QEMU, `LDLIBS=-lrt`) | i386 | gcc 4.4.5, glibc 2.11 | - (no C11) | ✅ | - | - |

All rows use `-Werror`. `test_frame` exercises the old Darwin clock path (`mach_absolute_time`) with `CLOCK_MONOTONIC` hidden. The Snow Leopard binaries were cross-built on macOS 27 (deployment target 10.6, so they take the `mach_absolute_time` path) and run on a real 10.6.8 install. XP needs the Cygwin packages `gcc-core`, `make` and `diffutils`. Property and stress tests are under [Build and test](#build-and-test).

Old and special systems (code paths exist, not verified for lack of a test machine):

| System | How to build | Notes |
|---|---|---|
| Mac OS X 10.6 native toolchain (Xcode 3.2, gcc 4.2 / clang 1.x) | `make test STD=-std=c99` | Cross-built binaries run on 10.6.8 (above); building with Xcode 3.2 is untested. Old OSXFUSE has no fuse3, so use 9P |
| Older Linux, glibc < 2.11 (CentOS 5, kernel 2.6.18) | `make test STD=-std=c99 LDLIBS=-lrt` | `-lrt` for `clock_gettime`. glibc 2.11 with gcc 4.4 is verified (Debian 6 above); gcc 4.1 should work with C99 but is untested |
| Old FreeBSD kernels (8 to 10) | `make test` (clang) or `STD=-std=c99` (base gcc 4.2) | The 9.3 and 10.4 userlands (libc, compilers) pass above, but in a chroot on a 15.1 kernel; an old kernel is untested. The APIs used (`poll`, `pread`, `writev`, `fcntl` lock, `getaddrinfo`, `CLOCK_MONOTONIC`) exist since FreeBSD 7 |
| Old OpenBSD (before 8.0) | `make test STD=-std=c99` (base gcc 4.2.1 in old releases) | OpenBSD 8.0 is verified above. An OpenBSD 6.0 VM install did not complete. BSD `make` is supported |
| Windows 10 1803 and later | [Windows](#windows) | Windows Server 2025 runs in CI and Windows 11 build 26300 was tested on a PC (above). 1803 is the first release with `AF_UNIX` sockets |
| Other big-endian (PowerPC, MIPS, SPARC) | `make test` | s390x big-endian passes; the format is serialized byte by byte, so it is the same |

## Quick start

```sh
cd etherforge
make test        # all modules in order, stops at the first failure
```

You need a C99 or newer compiler and `make` (GNU or BSD). The default is `-std=c11`; on old compilers use `make STD=-std=c99` (see [Platforms](#supported-platforms)). Optional: `pkg-config` + fuse3 for `semfs_fuse`.

[docs/WALKTHROUGH.md](docs/WALKTHROUGH.md) gives a reading order and runs a three-node sync on one machine.

## Build and test

`make test` and `make clean` at the root run the same target in all three modules. Each module also has its own `Makefile`; the variables below work with both.

| Command | Purpose |
|---|---|
| `make test` | Build + all module tests |
| `make test WERROR=-Werror` | Warnings are errors (used for verification) |
| `make test CC=gcc` / `CC=clang` / `CC="cc -m32"` | Choose compiler/target. `CC` can also come from the environment |
| `make CFLAGS="..."` | Replace all flags, e.g. for sanitizers (see below) |
| `make test CPPFLAGS="-DSF_WAL_VALUE_MAX=1048576"` | Change capacity at compile time (see [Capacity](#capacity)) |
| `make test STD=-std=c99` | C99 mode for old compilers (gcc < 4.7, Xcode 3). The `_Static_assert` shim turns on automatically |
| `make test LDLIBS=-lrt` | glibc < 2.17 (e.g. CentOS 6): `clock_gettime` is in `librt` |
| `make -C semfs stress` | Long random property test: 2000 seeds × 1000 steps of 4-node merge (±2 minutes) |
| `make -C semfs benchmark` | Index + WAL benchmark (`./bench [entries] [bytes]`) |
| `make clean` | Remove build output |
| `make -C semfs semfs_fuse` | Build the FUSE adapter (needs fuse3) |
| `sh semfs/test_fuse_mount.sh` | Real kernel FUSE mount of `semfsd`'s socket; a second `semfsd` synced over localhost must see a file written through the first mount and an editor-style save (temporary file renamed over the original); copies and compares a 5 GiB sparse file (manual, does not change system configuration; `PORT_A`/`PORT_B` pick the sync ports) |
| `sh semfs/test_nfs_mount.sh` | Two synced `semfsd` nodes, each mounted with the OS's own NFSv3 client (macOS, Linux, FreeBSD); the FUSE checks on one mount, a 5 GiB sparse file copy/compare and sync, then a write on each mount read through the other (manual; Linux and FreeBSD need root for `mount`) |
| `sh semfs/test_9p_mount.sh` | Linux v9fs mount of `semfsd`, `fsync`, and a 5 GiB sparse file copy/compare (manual, needs `sudo` for `mount`) |
| `[MOUNT=v9fs\|fuse\|nfs] sh semfs/test_crash.sh [CYCLES] [SEED]` | v9fs (default on Linux, needs `sudo`), `semfs_fuse` (default elsewhere; the mount stays up and reconnects) or the OS NFS client (needs root): a writer creates, rewrites, appends, renames and deletes files while `semfsd` is SIGKILLed at random, and every third restart runs `--compact` first (killed part way every sixth); after each restart the tree must match a reference built from the operations that returned success; an interrupted write leaves the old or the new whole version (on NFS, whose client can commit part of a write, also a prefix of the new one) (manual) |
| `make -C semfs test_powerloss` | Power-cut check: `write` reports each flushed write, `check` verifies them after the machine's power was cut and it rebooted (manual; see the comment in `test_powerloss.c`) |
| `make -C wirebus test-probe` | Test `probe` v2 on loopback |

`-Werror` is off by default so new warnings in newer compilers do not break the build.

### Windows

Build in an MSYS2 UCRT64 shell (packages `make` and `mingw-w64-ucrt-x86_64-gcc`):

```sh
mkdir -p "$(pwd -W | cut -c1-2)/tmp"  # the tests use /tmp, which Windows reads as \tmp on the current drive
make test CC=gcc
```

The programs (`semfs/semfsd.exe`, `chrono/chrono.exe`, `wirebus/probe.exe`, and the tests) are linked statically and use only Windows system DLLs, so they run from any folder on Windows 10 1803 or later without MSYS2. To run the test programs elsewhere, create `\tmp` on that drive and start them from their own folder (`test_daemon.exe` starts `semfsd.exe` and `..\chrono\chrono.exe`). `test_cli.sh` needs a POSIX shell. `bench` and `test_powerloss` are not built for Windows; `semfs_fuse` needs WinFsp (see [Access via FUSE](#access-via-fuse)). Differences in behavior are listed in [semfs/DESIGN.md](semfs/DESIGN.md#windows), [chrono/DESIGN.md](chrono/DESIGN.md#windows) and [wirebus/DESIGN.md](wirebus/DESIGN.md#windows).

Sanitizers (ASan + UBSan):

```sh
SAN='-O1 -g -std=c11 -Wall -Wextra -Werror -pedantic -D_FILE_OFFSET_BITS=64 -I../wirebus -I../semfs -fsanitize=address,undefined -fno-omit-frame-pointer'
for m in wirebus semfs chrono; do (cd "$m" && make clean && make test CFLAGS="$SAN") || break; done
```

Test coverage:

| Test | Contents |
|---|---|
| `test_wal` | Replay, torn tail (including a torn record followed by zeros), corrupt CRC, inter-process and in-process locks, mixed v1/v2 records, meta records (NOOP/IDENT/HORIZON), CRC-protected stamps, read window after truncate and reopen, a failed append (file size limit) leaves no bytes |
| `test_index` | Arena and slot compaction, capacity preflight, `pwrite`/truncate semantics, create/remove/rename, tags/edges move on rename and are deleted on unlink, WAL compaction (seqs kept, copy must replay to the same index, stale temp file, v1 logs), v2-history delete and replay, directory head order, conflict/compact/reclaim cuts at every record boundary, and allocation, append, short-write, sync and replace-sync failure injection |
| `test_gc` | 8-slot index: tombstones hold back new keys, the horizon drops exactly the stable tombstones, `HORIZON` records make replay identical, unknown origins below the watermark are rejected, a horizon without peers does not pass Lamport, a full origin table is rejected before reaching the WAL |
| `test_file` | Sparse file model over random writes, truncates and renames across chunk edges, holes, 2^32/2^40 offsets, shrink-then-extend, rename without copying, and power-loss cuts inside a 100 MiB session |
| `test_reclaim` | v3 commit compaction kept above the GC horizon and folded to a v3 NOOP at or below it; reclaim at a three-node cut drops unreachable chunks, refuses a mismatched digest and syncs on |
| `test_converge` | Random property test against an oracle: 4 nodes, random writes/deletes/directory create/remove/rename/sends (including duplicates), restarts (replay, half of them after a WAL compaction), GC. After each round every node must match the oracle `max(lamport, origin)` per key and the same directory heads and generations. Deterministic per seed: `./test_converge SEED_COUNT STEPS` |
| `test_sync` | Fragments, gap/resend, duplicates, LWW with origin tie-break, relay through a third node, zombie loses to tombstone, rejections (origin gap, own origin, unknown origin below the watermark), retire (maximum cut under concurrency, writes before the cut still arrive, a retired node becomes read-only, replay) |
| `test_p9`, `test_p9_server` | `msize` limits, directory listing in whole entries, `OTRUNC`, `create`/`remove`/`wstat` (rename over an existing name, absolute targets and bad ones, a refused rename truncates nothing), a sparse file up to `SF_FILE_MAX` and refusal past it; `test_p9_server` drives the socket of a real `semfsd` (split and oversized frames, disconnects, `0600` mode) |
| `test_auth` | SHA-256 vectors, HMAC RFC 4231, ChaCha20 RFC 8439, tampering, wrong key, reflection, epoch replay, replay within an epoch (window of 64), key isolation between links, TCP and UDP channel keys kept apart |
| `test_durable` | Heartbeats and a daemon start flush the WAL first; after a failed flush nothing is announced |
| `test_daemon` | End to end over encrypted UDP: 2 nodes, IPv6 when available, convergence of concurrent writes, peer paused for 1.5 seconds, 3-node chain A-B-C (two-way relay), `--retire` via CLI then synced to other nodes, loose key rejected, `chrono` rejected while the WAL is held, catch-up of 3000 records over TCP and again with TCP blocked (`wirebus` only, same final state), four 64 KiB values through the default fault proxy over UDP with no TCP stream |
| `test_nfs` | Every NFSv3, MOUNT and portmap procedure driven with hand-encoded RPC calls: RPC and credential errors, forged, stale and long-path handles, names of every XDR pad length, create modes, write durability (a failing fsync fails `WRITE` and `COMMIT`), read and write limits up to `SF_FILE_MAX` and `FBIG` past it, `FSSTAT` from `statvfs` and `FSINFO` `maxfilesize`, guarded `SETATTR`, rename and remove errors, `READDIR` paging at every reply size with entries added and removed between pages; then 500,000 truncated, extended and byte-changed calls (deterministic seed) that must never crash |
| `test_nfs_daemon` | A real `semfsd --nfs-port`: RPC over TCP, a write over NFS read back over 9P and the reverse, a call split into two fragments sent together with a second call, handles valid and a new write verifier after restart, hostile records close only their connection, bad or busy ports refused |
| `test_p9_client` | 9P client used by `semfs_fuse`, against `sf_p9_handle` in a forked child and against a real `semfsd`: every operation and its errors (`ENOENT`, `EEXIST`, `ENOTEMPTY`, `EISDIR`, `ENOTDIR`, `EINVAL`, `EXDEV`), rename over an existing file or empty folder and across directories, reads and writes across `msize` (65536 and 256), walks deeper than 16 names, short `Rwrite`, truncated, oversized, mis-tagged, mistyped and trailing replies, a server that dies or stops answering (bounded by the timeout), bit flips in replies, reconnect after `semfsd` restarts |
| `test_fuse_mount.sh`, `test_9p_mount.sh` | Real FUSE mount of `semfsd` with sync to a second node, real Linux 9P mount; 5 GiB sparse file copy and compare |
| `fuzz/record`, `fuzz/commit`, `fuzz/replay` | libFuzzer harnesses (built by `make -C semfs fuzz`, run by `fuzz-run`): v3/v2 WAL record parsing round trip, version commit and page id decoding round trip, and WAL replay of arbitrary bytes with slot/listing consistency. Standalone corpus replay runs in `make test`; CI fuzzes each for 60 s and keeps crashes |
| `soak.sh` | Not in `make test`: three `semfsd` nodes in a chain through two fault proxies at the default fault rates, random small/large writes, concurrent conflict versions, a `kill -9` restart of a random node at least every 2 minutes, then SHA-256 of every file equal on all nodes and against the model. `sh semfs/soak.sh [SECONDS] [SEED]` |
| `test_fuzz` | Every parser that reads peer or client bytes (`wirebus` frames, SACK and parity, sealed packets, WAL records and whole WAL files, sync fragments and packed payloads, 9P requests), fed mutated valid input and well-formed input with hostile fields. Checks: outputs in bounds, no forged or replayed packet opens, a parsed record has no trailing bytes, the merged WAL replays to the same version vector. Standard library only; deterministic per seed: `./test_fuzz ITERATIONS SEED`, best run under the sanitizers above |
| `test_frame`, `test_transport` | Datagram format, jitter buffer, SACK, parity; fallback clock (Snow Leopard/`gettimeofday` path), sequence exhaustion and stream restart |

The semfs suite also passes with `SF_WAL_VALUE_MAX=1048576`.

Benchmark (`make -C semfs benchmark`; 256 B files, every write flushed to media). The semfs rows for macOS are medians of 5 runs on the current code; the other figures are from version 0.1.0:

| Operation | macOS arm64, internal SSD | Pi 4 aarch64, USB SSD | FreeBSD amd64, ZFS |
|---|---:|---:|---:|
| create / rewrite | 3.9 / 3.8 ms | 1.1 / 1.2 ms | 0.81 / 0.82 ms |
| random lookup (includes `snprintf` of the name) | 0.25 µs | 0.67 µs | 0.55 µs |
| WAL replay at startup | 0.48 µs/record | 1.25 µs/record | 1.21 µs/record |
| live sync on `wirebus`, 316-byte records, 2 nodes on localhost | 363 KB/s | - | - |
| catch-up over TCP, 100,000 records of 316 B (31 MB), localhost | 86 MB/s | 18.5 MB/s | 36.8 MB/s |

Write time is the cost of flushing the disk cache. Without `F_FULLFSYNC`, macOS records 16 µs, but the data is still in cache and can be lost on power failure. CPU per write, flush aside, is about 16 µs. Lookup uses FNV-1a open addressing. Replay uses slicing-by-8 CRC and reads the log through a 320 KiB window (the earlier two `pread` calls per record were 3.4x to 5.6x slower). The write path does one `writev` per record.

Live sync packs small records into one payload per 2.5 ms slot, so it is limited by `wirebus` pacing, not CPU (see [Known limits](#known-limits)). TCP catch-up is CPU-bound: HMAC-SHA256, and one `writev` per merged record. The 3000-record test in `test_daemon` takes 0.05 s over TCP and 2.5 s on `wirebus` alone.

## Usage

### semfsd: filesystem + sync

Single node, accessed through a local 9P socket:

```sh
cd semfs && make semfsd
./semfsd --wal ~/brain.wal --socket /tmp/semfs.sock
```

Several nodes with a shared key. Each node needs only some of the others as peers (max. 8 per daemon); records are relayed, so any connected graph (chain, star, mesh) works:

```sh
# once: create the key, copy it to the other nodes over a secure channel (scp/ssh)
(umask 077 && head -c 32 /dev/urandom > sync.key)

# node A (192.0.2.10)
./semfsd --wal a.wal --socket /tmp/a.sock \
  --sync-port 31001 --sync-peer 192.0.2.5:31002 \
  --sync-session 101 --sync-peer-session 102 --sync-key sync.key

# node B (192.0.2.5): connected to A and C
./semfsd --wal b.wal --socket /tmp/b.sock \
  --sync-port 31002 --sync-session 102 --sync-key sync.key \
  --sync-peer 192.0.2.10:31001 --sync-peer-session 101 \
  --sync-peer 192.0.2.7:31003 --sync-peer-session 103

# node C (192.0.2.7): knows only B, still receives A's writes through B
./semfsd --wal c.wal --socket /tmp/c.sock \
  --sync-port 31003 --sync-peer 192.0.2.5:31002 \
  --sync-session 103 --sync-peer-session 102 --sync-key sync.key
```

A new node (empty WAL) rejects local writes until it has caught up once with the logs of all its peers.

A node that is gone for good (broken disk, device sold) holds back tombstone GC until you retire it:

```sh
./semfsd --wal b.wal --members            # list writers: origin, write count, status
# stop semfsd on this node first (the WAL is locked), then:
./semfsd --wal b.wal --retire 3323322723  # origin from --members
# start semfsd again: the RETIRE record syncs to all nodes
```

The WAL keeps a record for every write. To drop the data of overwritten writes (each leaves a 48-byte header), stop semfsd and run:

```sh
./semfsd --wal b.wal --compact            # prints the size before and after
```

Run it on a node that has caught up (that origin's `writes` count matches on all nodes). Also drop the old node's `--sync-peer` from nodes that linked to it directly; a silent link also holds back GC.

To drop dead v3 commits and chunks no current head reaches, stop semfsd on every node, compare the `cut` digest printed by `--members` on each, and run `--reclaim CUT` with the same digest on every node before restarting:

```sh
./semfsd --wal b.wal --members            # last line: cut <digest>
./semfsd --wal b.wal --reclaim <digest>   # refuses if the digest does not match
```

| Option | Description |
|---|---|
| `--wal PATH` | WAL file (created if missing). Only one process may hold it |
| `--socket PATH` | 9P `AF_UNIX` socket, mode `0600`. Max 103 bytes on macOS/BSD, 107 on Linux |
| `--sync-port PORT` | Local UDP port. With `--sync-key`, also a TCP port with the same number for catch-up (open both in a firewall) |
| `--sync-peer ADDR` | `IPv4:PORT`, `[IPv6]:PORT`, or `hostname:PORT`. Can be repeated (max. 8) |
| `--sync-session ID` | This node's `wirebus` session id |
| `--sync-peer-session ID` | Peer session id, paired with `--sync-peer` in order. All ids must be distinct |
| `--sync-key FILE` | Shared key (≥ 32 random bytes, mode `0600`). Enables encryption + authentication. Without it the daemon prints a warning and sends plaintext |
| `--wifi` | `wirebus` profile for Wi-Fi (larger burst reserve) |

`SIGINT`/`SIGTERM` stop the daemon cleanly: it closes connections, `fsync`s the WAL, and removes the socket.

### Access via FUSE

```sh
make -C semfs semfs_fuse
mkdir -p ~/brain
./semfs/semfsd --wal ~/brain.wal --socket /tmp/brain.sock &
./semfs/semfs_fuse --socket /tmp/brain.sock ~/brain  # add -f for foreground
umount ~/brain                                       # Linux: fusermount3 -u ~/brain
```

`semfs_fuse` is a 9P2000 client of a running `semfsd`; it never opens the WAL, so the mounted tree syncs like any other client of that node. Supported: `getattr`, `readdir`, `open` (including `O_TRUNC`), `read`, `write` (`pwrite` semantics), `truncate`, `create`, `mkdir`, `unlink`, `rmdir`, `rename` (including `RENAME_NOREPLACE`/`RENAME_EXCL`), and `utimens`/`chmod`/`chown` (accepted, not stored). A `write(2)` returns success after `semfsd` has staged every `Twrite`; the staged bytes become durable when the session commits at `flush`/`fsync` (a close calls `flush`), or on the idle commit or shutdown. `Rwrite` itself is not durable. Tested on a real mount: shell `>`, `>>`, `dd conv=notrunc`, `mkdir`, `rename(2)` onto an existing file and across directories, `mv` of non-empty folders, `rm`, `rmdir`. A rename is atomic, including over an existing file (write a temporary file, rename it over the original) and across directories. Only a non-empty folder returns `EXDEV`, so `mv` copies and then deletes. By default the kernel caches nothing (attribute and entry timeouts 0, `direct_io`), so changes from other nodes show on the next call. `--cache-timeout SECONDS` (for example `1`) lets the kernel keep names and attributes that long; a size or name changed on another node can then show its old value for up to that long, as with NFS `actimeo`. File contents are never cached. Each call sends its 9P requests together and reads the replies afterwards, so most calls take one round trip to `semfsd` (see [semfs/DESIGN.md](semfs/DESIGN.md#fuse-client)). If `semfsd` goes away, the call in flight fails with `EIO` and later calls with `ENOTCONN`; each call tries to reconnect once, so the mount works again after `semfsd` restarts. No call waits longer than 30 seconds for a reply.

On Windows, `semfs_fuse` runs on [WinFsp](https://github.com/winfsp/winfsp)'s FUSE3 layer. WinFsp is a file system driver (GPLv3 with a FLOSS exception) that the user installs; it is not shipped here. Build with the WinFsp "Developer" feature installed (`make -C semfs semfs_fuse CC=gcc`, or `WINFSP=DIR` for another install folder); `semfs_fuse.exe` finds WinFsp's DLL through the registry, as WinFsp documents. The mount point is a drive letter (`Z:`) or a folder that does not exist yet; WinFsp creates it and removes it when `semfs_fuse` exits, also when it is killed. Stop it with Ctrl+C. CI installs WinFsp 2.2 on `windows-latest` and runs `semfs/test_win_mount.sh`: `>`, `>>`, `dd conv=notrunc`, `truncate`, `mkdir`, `ls`, `mv` (onto an existing file, across directories, a non-empty folder), `rm`, `rmdir`, each checked over 9P, then a kill of `semfs_fuse` with a file open and a remount. Differences from Linux FUSE:

- Names are case-sensitive, as on POSIX; Windows programs that change the case of a name they open do not find the file.
- The owner is the user who mounts; modes `0644`/`0755` are mapped to ACLs by WinFsp. `chmod` and `chown` are accepted and change nothing, as elsewhere. No symlinks, hard links or extended attributes.
- One WinFsp dispatcher thread and no data cache. No attribute cache unless `--cache-timeout` is given (WinFsp `FileInfoTimeout`), so by default every Windows call is at least one 9P round trip.

### Access via 9P

`semfsd` serves 9P2000 on an `AF_UNIX` socket, with at most 4 clients at once and 32 fids per session. Supported messages: `version`, `attach`, `walk`, `open` (including `OTRUNC`), `create` (files and directories), `read`, `write`, `stat`, `wstat` (rename, also over an existing name and, with an absolute name, across directories; length change; mode/time are accepted but not stored), `remove` (directories must be empty), `clunk`, `flush`. `auth` is rejected; socket permissions control access. `msize` is negotiated (256 to 65536) and honored in every reply.

Linux can mount it with the kernel 9P client; macOS and FreeBSD, which have no kernel 9P client for `AF_UNIX`, mount it with `semfs_fuse`. Both go through `semfsd`, so a mounted tree behaves the same on every platform. `sh semfs/test_9p_mount.sh` runs the FUSE test's file operations against the v9fs mount:

```sh
sudo mount -t 9p -o trans=unix,version=9p2000,dfltuid=$(id -u),dfltgid=$(id -g) /tmp/semfs.sock /mnt
```

plan9port should also work (`9p -a unix!/tmp/semfs.sock ls /`), but is untested.

### Access via NFS

`semfsd --nfs-port PORT` also serves NFSv3 over TCP on `127.0.0.1:PORT`, so the NFS client built into the OS can mount the tree without extra drivers. It is off unless the option is given and never listens on another address. MOUNT v3 and portmap v2 answer on the same port; portmap also answers over UDP there. Up to 4 NFS connections at once. Mount commands (`20490` is an example port):

| OS | Command | Notes |
|---|---|---|
| macOS | `mount_nfs -o vers=3,tcp,port=20490,mountport=20490,locallocks 127.0.0.1:/ ~/semfs` | No `sudo` needed for a mount point you own. Tested |
| Linux | `sudo mount -t nfs -o vers=3,proto=tcp,port=20490,mountport=20490,mountproto=tcp,mountvers=3,nolock 127.0.0.1:/ /mnt` | Needs root. Not tested |
| FreeBSD | `sudo mount_nfs -o nfsv3,tcp,port=20490,mountport=20490,nolockd 127.0.0.1:/ /mnt` | Needs root. Not tested |
| OpenBSD, NetBSD | run `semfsd --nfs-port 111` as root, then `mount_nfs -T -3 127.0.0.1:/ /mnt` | These clients always ask the portmapper on port 111 for the MOUNT port. On OpenBSD 8.0 and on NetBSD 11.1 (local VM, amd64 emulated) `test_nfs_mount.sh` passes, writes on each node showing on the other, and `test_crash.sh` passes with `MOUNT=nfs`. NetBSD's `mount_nfs -o port=P` stores P in host byte order where the kernel reads network order, so the tests pass the byte-swapped value there; without `port=`, the portmapper lookup works |
| Windows Pro/Enterprise ("Client for NFS", an optional feature) | run `semfsd --nfs-port 111`, then `mount -o anon,nolock,mtype=hard \\127.0.0.1\! Z:` | The client has no port option and always asks the portmapper on port 111; Windows lets any user bind it. Names are case-insensitive (`casesensitive=no`). A non-empty folder cannot be moved: the client reports the server's `EXDEV` as an I/O error, so `mv` does not copy. Tested in CI on Windows Server 2025 (`Install-WindowsFeature NFS-Client`) by `semfs/test_win_mount.sh` with `MOUNT=nfs` |

With `port` and `mountport` given, macOS, Linux and FreeBSD never contact a portmapper. Locking must stay local (`locallocks`, `nolock`, `nolockd`): there is no NLM server. Every file is mode `0644`, every directory `0755`, both owned by the user running `semfsd` (on Windows, which has no uid, by 4294967294: the anonymous uid and gid the Windows client uses by default). The client's credentials are ignored: anyone who can connect to the loopback port can read and write the whole tree. `sh semfs/test_nfs_mount.sh` mounts two synced nodes and runs the FUSE test's file operations. The differences from 9P (handles that go stale after a remove, rename-away or replacement, client caches) are in [semfs/DESIGN.md](semfs/DESIGN.md#nfsv3-loopback-server).

### chrono: process tracer

```sh
cd chrono && make chrono
./chrono run -- /bin/sleep 1                      # START/EXIT/RESOURCE events
./chrono run --summary -- make -C ../wirebus test # summary of duration, CPU, maxrss
./chrono run --filter EXIT -- ls                  # only specific types
./chrono run --wal ~/brain.wal -- ./build.sh      # store in semfs: /chrono/<start_seconds>-<pid>
```

Each run is one file (one line per event) in one WAL record, so it is never stored half-way. The exit code follows the command: 127 if it is not found, 126 if it cannot be executed, 128+n if it was killed by signal n, and 1 if `chrono` itself fails (for example, `semfsd` holds the WAL). While waiting, `chrono` ignores SIGINT/SIGQUIT like `time(1)`, so Ctrl-C stops the command and the result is still reported. To record into a running node, write to a WAL the daemon is not using, or stop the daemon first.

### wirebus probe: network test

```sh
cd wirebus && make probe
./probe serve 192.0.2.5 192.0.2.10                     # server side (IPv4 or IPv6)
./probe ping  192.0.2.10 192.0.2.5                     # v1 RTT
./probe v2 ping 192.0.2.10 192.0.2.5 burst 30 42       # v2 stream: clean|random|burst
./probe serve fd00::5 fd00::10                             # IPv6; link-local: fe80::1%en0
MAC_IP=... PI_IP=... BSD_IP=... sh mesh.sh 30 42           # 3-node test (needs SSH to the nodes)
```

[wirebus/DESIGN.md](wirebus/DESIGN.md) explains how to read the results and lists measurement baselines.

## Data guarantees

| Aspect | Guarantee |
|---|---|
| Integrity | Every WAL record has a CRC32. A torn tail (interrupted append, or zero-fill after a crash) is cut off on open. A corrupt record with a valid record after it makes open fail without cutting anything, so those records survive. A complete record whose length field is damaged is recognized by its CRC and also makes open fail. Other damage to the *last* record looks the same as a torn append and is cut |
| Atomicity | A session commits as one WAL record, so a file a reader sees is before or after a whole session, not mixed; a crash loses only uncommitted staged writes. A rename is one WAL record carrying the new name and the old-name tombstone, so a crash leaves the old names or the new name, never both or neither. Index memory is reserved before append, so the WAL and the index never diverge; a failed staging write or truncate leaves staged state unchanged, and a commit whose flush failed retries only the flush. Replay succeeds for a WAL written by a build with the same or larger limits (`--index-mem`, `SF_WAL_VALUE_MAX`); a build with a smaller cap refuses to load it |
| Durability | Writes are staged in a per-path session and reach media when that session commits: 9P `Rclunk` of a fid that wrote or truncated, a sync `Twstat`, FUSE `fsync` and a `flush` after a write (a truncate with no write commits at `release`), NFS `COMMIT` or a `DATA_SYNC`/`FILE_SYNC` `WRITE`, and namespace operations or a clean shutdown. `Rwrite` and an NFS `UNSTABLE` reply are not durable. Commit uses `fsync`, or `F_FULLFSYNC` on macOS (where `fsync` only reaches the disk cache; on a filesystem that refuses `F_FULLFSYNC` it falls back to `fsync`). A failed flush returns an error, but the record is already in the log and can still appear after a restart. Until that restart every later write fails too. The WAL and the epoch file are flushed before anything goes to a peer, so a crash never takes back a write or nonce another node has seen. While a session stages, peer-bound records wait for a flush at most every 50 ms |
| Single writer | Inter-process `fcntl` lock + in-process dev/inode registry. A second writer fails instead of overwriting |
| Sync consistency | Nodes that have received each other's logs hold the same contents per key and equal version vectors (strong eventual consistency), tested against a random oracle (`test_converge`) |
| Conflicts | Concurrent file versions are all kept as heads; the highest `(lamport, origin)` shows under the path and the rest under conflict names, identical on every node (legacy v2 records still resolve by last-writer-wins). A version stops being a head only when a later commit names it as its base |
| Duplicate / lost writes | Dedup per `(origin, oseq)` dot. Rejected (fail-closed): a hole in one origin's stream, a node's own dot coming back (backup restore; that node then refuses local writes), a foreign node with a stamp below the GC horizon |
| Rename | One WAL record writes the new name and kills the old name (and a replaced target), so a crash leaves either the old state or the new one, never both names or neither. Tags and edges move in later records; a crash between leaves them naming the old path until the move records arrive |
| Sync packets (with `--sync-key`) | ChaCha20 + HMAC-SHA256 (see [Security](#security)). Forged, corrupt, or replayed packets from an old session are dropped like lost packets |

## Known limits

| Area | Limit | Reason / workaround |
|---|---|---|
| Capacity | The index keeps WAL record offsets on the heap, capped by `--index-mem` (default 25% of physical RAM, at least 64 MiB, at most 1 GiB on 32-bit). Dirty session pages, rollback ids, directory listing/conflict scratch and the conflict collision cache count against the cap; each open session's 64 KiB chunk buffer and its 1024-id top array are outside it. Past the cap writes are rejected before reaching the WAL, and a log needing more than the cap fails to open | Heap growth by doubling, bounded by the cap, see [Capacity](#capacity) |
| Large files in sync | A record up to 64 KiB is 66 fragments, one per 2.5 ms slot. A lost fragment is requested on its own (`SF`) and the sender resumes at that fragment, so each gap costs the remaining suffix, not the whole record. A record that fails its WAL CRC is resent whole. Without `--sync-key`, a corrupted payload is seen only at that record CRC, so a lossy unauthenticated path can still need whole-record retries; with `--sync-key`, corrupt datagrams are dropped like losses and recovered per fragment. Measured with the default fault proxy (8% drop, 5% corrupt, 5% duplicate, 10% delay, measured 12% drop+corrupt; macOS arm64, UDP only, no TCP stream): four 64 KiB values took 7.85 s on `main` (same sync code before this fix) and 1.94 s after (0.74 s with no faults); one 64 KiB value took 0.50 s after. Without `--sync-key`, one 64 KiB value at the same rates still took over 20 s in 2 of 3 trials | Use `--sync-key` on a lossy path and keep `SF_WAL_VALUE_MAX` at 64 KiB |
| N-node sync | Max. 8 direct peers and 32 origins (writer nodes) over the WAL's lifetime. Records from a 33rd origin are rejected before reaching the WAL (the WAL still replays); retired origins keep their slot | Fixed arena limit; raise `SF_SYNC_PEERS_MAX`/`SF_INDEX_ORIGINS_MAX` through `CPPFLAGS` |
| Sync throughput | Live records: about 400 KB/s per link (one 1020-byte payload per 2.5 ms slot). A peer more than 1000 records behind gets the backlog over one TCP stream (86 MB/s on localhost). "Behind" is the sender's position on that link, which starts over at every restart, so a restarted node with more than 1000 records streams its log to each peer once and the peers drop the duplicates; one catch-up stream in each direction per daemon, other peers wait their turn | `wirebus` is paced for latency. Without `--sync-key`, or with the TCP port blocked, catch-up stays on `wirebus`: same result, slower |
| Echo | A link replays the sender's whole log, including records the receiver wrote itself; those are dropped as duplicates on arrival | Each link replays the log in order (Bayou anti-entropy). Skipping them needs a skip frame in the protocol (not implemented). The TCP echo runs after a catch-up, never alongside it |
| Nodes gone for good | Hold back tombstone GC until the operator runs `semfsd --retire` (see [semfsd](#semfsd-filesystem--sync)). Retire is safe only if the node is really dead and all its writes have spread | Same as Cassandra's `removenode`. A node that turns out to be alive becomes read-only; it rejoins with a new WAL |
| Conflicts | Concurrent committed versions of a file are never dropped: they stay as heads; the highest stamp shows under the path and the others under `.sync-conflict-YYYYMMDD-HHMMSS-origin.ext` names (identical on every node). Long stems and extensions are cut to fit 255 bytes and the path limit; names that would collide in one directory add `-oseq` from the head dot, and timestamps that clamp to the same UTC string count as equal. A real path of the same name hides a derived one; `semfsd --conflicts` lists it, and for a parent too deep for the suffix it lists the original path with a trailing `.`. Legacy v2 records still resolve among themselves by last-writer-wins | File contents are not merged at the byte level |
| File size | Files up to `SF_FILE_MAX` (64 TiB) are stored as immutable 64 KiB chunks in a 1-3 level tree; the commit holds inline bytes up to `SF_INLINE_MAX` = 63,365 B or tree ids. Same-chunk writes in one session stay in its 64 KiB buffer until the chunk is full or the session commits. A 1-byte change writes one chunk, at most two pages and the commit. NFS `maxfilesize` is `SF_FILE_MAX`; NFS `FSSTAT` reports the host filesystem via `statvfs` | Writes, truncates or `SETATTR` past `SF_FILE_MAX` are refused (`EFBIG`/error) |
| Retained chunks | Online, every chunk record stays in the log, even when replaced or orphaned by a crashed session. Dead v3 commits are compacted to NOOP only at or below the GC horizon. Offline, `semfsd --reclaim CUT` drops dead commits and chunks unreachable from a head once all nodes print the same `cut` digest from `--members` | The log grows with every changed chunk until an operator stops all nodes and runs the reclaim at a common cut; online it never deletes chunk data |
| Sessions | At most 64 open sessions per node (one per path; opening one more commits the least recently used); a session idle for 30 s commits, and a clean shutdown commits all. A crash loses writes staged in a session that had not committed. A failed write or truncate leaves an existing session's staged size and bytes unchanged, and a newly opened session whose first staging fails is discarded so idle commit never publishes an empty file or replacement version; compaction and reclaim refuse while a session is open | Protocol commit points above. A client that closes its connection without clunking or fsyncing waits for the idle timeout or shutdown; an NFS client that closes after `UNSTABLE` writes without `fsync`/`sync` (OpenBSD does) also waits for the idle commit |
| Concurrent writes in a session | Two local writers of one path share its session (last staged write wins per byte); another node's commit is not merged, only overwritten or overwriting at commit | One session per path per node |
| Concurrent rename | Rename is write new name + delete old name. Two nodes renaming the same file at once can produce two copies | No data is lost (Kleppmann et al. 2022 discuss an atomic move operation) |
| Rename | A non-empty folder cannot be renamed in one step: `EXDEV`, so `mv` copies and deletes. Linux v9fs (plain 9P2000) also returns `EXDEV` across directories; `semfs_fuse` renames across directories in one step. A rename is one atomic record. In the requesting 9P session, fids on the source follow the rename and fids on a replaced target are invalidated; in other connections, fids naming a removed, renamed-away or replaced path return `Stale file handle` (`ESTALE`). NFS handles carry a per-path generation and return `NFS3ERR_STALE` after remove, rename-away or replacement, including a delete and create at the same path | Moving a tree cannot be atomic, and a rename does not follow fids across connections. The kernel 9P client sends only the last name |
| Metadata | Mode and owner are not stored; a v3 version stores its writer's mtime (Unix seconds), used for file mtime and atime on 9P and NFS. NFS file mtime and atime take the change stamp modulo 1000000000 as nanoseconds so two commits in one second differ for client caches; file ctime and directory times come from the change stamp in whole seconds, never the writer mtime. Tags and edges move or are deleted with their path | The semantic graph is deliberately separate from file contents |
| Concurrency | One thread per process; `semfs_fuse` is forced to `-s` and serves one FUSE call at a time | Deliberate: the write path is bound by flushing to media (see Benchmark) and lookup takes under 1 µs, so locks would add cost without adding throughput |
| NetBSD FUSE | Base librefuse still reads a file renamed onto an existing one cut to the old size, and the test's cleanup can hang; use pkgsrc fuse 2.9 + perfused (local VM, amd64 emulated: `test_fuse_mount.sh` and `test_crash.sh` `MOUNT=fuse` pass). perfused returns ENOSYS for `pathconf` ACL names, so `mv` of a non-empty directory (its `cp -p` fallback) fails; `test_fuse_mount.sh` copies and deletes directly there | The librefuse bug is upstream: `puffs_fuse_node_read` caps each read at the cached `pn_va.va_size`, and only write and truncate update it; `puffs_fuse_node_lookup` reuses the node without copying fresh attributes, and getattr fills only the kernel's copy. pkgsrc fuse's `perfuse_open` asks for 2 MiB socket buffers, above the default `kern.sbmax` (256 KiB), and keeps NetBSD's 8 KiB default on failure, too small for a 128 KiB reply; `semfs_fuse` sets `PERFUSE_BUFSIZE=196608` |
| Upgrade from WAL v1 | Nodes syncing on the old version must be in sync with each other before upgrading | v1 records have no stamp, so they are treated as one shared history |
| Mixed WAL formats | Heartbeats carry the WAL format (`FM` entry). A peer with another format is refused at the handshake: no record or catch-up stream crosses, and each side logs once per peer and run. Heartbeats continue so both sides can see it. A peer older than this check does not log it | Run the same format on both nodes. No link mixes formats |
| chrono | Own child processes only; no syscall tracing or PMU | See [chrono/DESIGN.md](chrono/DESIGN.md) |

### Capacity

The index holds one slot per path/tag/edge (deleted ones stay until tombstone GC frees them), its hash table, and the path/tag/edge names on the heap. Slots store the WAL record offset, length and cached file size; file contents are not kept in RAM. Arrays grow by doubling up to the cap:

| Setting | Default | Meaning |
|---|---|---|
| `--index-mem BYTES` | 25% of physical RAM, at least 64 MiB, at most 1 GiB on 32-bit | Cap on index heap memory, including dirty session pages, rollback ids, directory listing/conflict scratch and the conflict collision cache. Past it writes fail as index full before the WAL append; a log needing more than the cap fails to open |
| `SF_WAL_VALUE_MAX` | 64 KiB | Maximum size of one record value (64 KiB to 16 MiB): chunk 0..64 KiB, inline file up to `SF_INLINE_MAX` = `SF_WAL_VALUE_MAX - 2171` (63,365 B; the largest header carries a base, legacy kill, generation and two rename kills). Must be the same on all syncing nodes: a node with a smaller limit rejects larger records (fail-closed) |

```sh
make -C semfs semfsd CPPFLAGS="-DSF_WAL_VALUE_MAX=1048576"
./semfs/semfsd --wal W --socket S --index-mem 67108864
```

Index memory is the heap cap above; dirty session pages, rollback ids, directory scratch and the conflict collision cache are part of it. Each open session also keeps a 64 KiB chunk buffer, and each large session a 1024-id top array, outside the cap.

## Security

- With `--sync-key`, every datagram is encrypted with ChaCha20 and authenticated with HMAC-SHA256 (16-byte tag, encrypt-then-MAC). Keys are derived per (sender, receiver) pair from the shared key and both session ids, so no two links share a key and nonce, and one peer's packets are not accepted by another. The nonce is an epoch (incremented and `fsync`ed to `WAL.epoch` at every start) plus a per-packet counter. Packets from an old epoch are rejected; within one epoch, a 64-packet sliding window (RFC 4303 §3.4.3) rejects replays.
- **Do not delete `WAL.epoch` or restore an older copy of it** while the key is in use. A new epoch starts at the current Unix time in seconds when that is higher than the file's, so a lost file or another WAL under the same session is safe while the clock is correct; with the clock set back, nonces can repeat, and peers that saw a higher epoch drop this node's packets without an error, so its writes stop reaching them. If the clock was wrong, create a new key.
- The key file must be a regular file with mode `0600` (like an SSH key). If other users can read it, the daemon rejects it and does not start.
- Without `--sync-key`, sync runs in plaintext without authentication (compatible with old versions) and the daemon prints a warning. Use it only on a trusted LAN or over a tunnel (WireGuard/Tailscale).
- TCP catch-up (only with `--sync-key`) listens on the sync port number. A connection must send an authenticated hello within 2 seconds, and its hello reply waits until the receiver has seen the peer's heartbeat so both formats are known; the sender keeps sending heartbeats while it waits. The stream is closed at the first frame that fails verification. Its keys come from a separate derivation (channel `b`), so TCP and UDP never share a (key, nonce) pair. One stream is served at a time and extra connections are closed at once, so a connection flood can only push catch-up back to `wirebus`; it cannot reach the merge code. After a receiver restart, a recorded hello from the peer's current epoch is accepted once more and holds that peer's `wirebus` records for up to 5 s.
- The cryptography in `semfs/auth.c` passes the FIPS 180-4, RFC 4231 and RFC 8439 vectors but has no third-party audit. For sensitive data, run it over WireGuard anyway. Report vulnerabilities as described in [SECURITY.md](SECURITY.md).
- The 9P socket has mode `0600`, so only its owner can connect. The daemon will not overwrite a socket path that is not a socket.
- The NFS port (`--nfs-port`, off by default) listens on `127.0.0.1` only, but any local user can connect to it, and NFS `AUTH_SYS` credentials are not checked: whoever connects can read and write the whole tree. Leave it off on a machine shared with other users. `semfs/test_nfs` fuzzes its RPC decoder (`./test_nfs ROUNDS`).
- All network and protocol input is checked for length and range; unknown or corrupt messages are rejected (fail-closed). `semfs/test_fuzz` covers every such parser; for a long session under ASan/UBSan, run `./test_fuzz 2000000 SEED`.
- No command in this repo changes system configuration or the firewall, or installs packages.

## Repository layout

```
etherforge/
├── README.md            this document
├── LICENSE              ISC
├── CONTRIBUTING.md      how to report bugs and send patches
├── SECURITY.md          what is protected, how to report a vulnerability
├── CODE_OF_CONDUCT.md
├── CHANGELOG.md
├── Makefile             make test / make clean for all modules
├── .github/             CI, issue and PR templates (CI: Linux, macOS, Windows)
├── docs/WALKTHROUGH.md  guided tour of the code
├── docs/architecture.svg  the diagram above
├── wirebus/             UDP transport v2 + probe + mesh.sh + Win32 layer (os.h, os_win.c)
├── semfs/               WAL, index, 9P, NFS, sync, semfsd, semfs_fuse
│   ├── wal.[ch]         SFW1 format, lock, read cursor, truncate
│   ├── index.[ch]       index arena, compaction, commit/write/truncate/create/remove/rename
│   ├── test_converge.c  N-node property test against an oracle (make stress)
│   ├── test_fuzz.c      stdlib fuzzer for every network and 9P parser
│   ├── bench.c          index + WAL benchmark (make benchmark)
│   ├── auth.[ch]        SHA-256, HMAC, ChaCha20, sync packet sealing
│   ├── p9.[ch]          9P2000 handler
│   ├── p9_server.[ch]   owner-only AF_UNIX listening socket
│   ├── nfs.[ch]         NFSv3, MOUNT and portmap handler (ONC RPC)
│   ├── sync.[ch]        fragments, resend, peer record merge
│   ├── p9_client.[ch]   blocking 9P2000 client (used by semfs_fuse)
│   ├── semfsd.c         daemon
│   ├── semfs_fuse.c     FUSE3 mount of a semfsd socket
│   └── test_*.c, test_fuse_mount.sh, test_9p_mount.sh, test_nfs_mount.sh
└── chrono/              tracer + WAL bridge
```

## Development conventions

- Language: C11 + POSIX.1-2008, with a C99 fallback for old compilers. No compiler extensions, no new dependencies.
- Memory: packet/replay buffers are fixed; heap is allocated only when the index grows, by doubling, bounded by `--index-mem`, failure handled as index full.
- Errors: fail-closed. Functions return `bool` or an enum. Input is rejected before it reaches the WAL.
- Tests first: every bug fix comes with a regression test. Before finishing, run `make test WERROR=-Werror` and the sanitizers on all modules. For portability changes, repeat on Linux and BSD.
- Comments: explain why, not what. Mark shortcuts as `shortcut: <limit>, <when to replace>`.

## Further documentation

- [docs/WALKTHROUGH.md](docs/WALKTHROUGH.md): reading order, one write followed end to end, invariants, labs, where to make a change
- [CONTRIBUTING.md](CONTRIBUTING.md): code rules, the test commands to run before a patch
- [wirebus/DESIGN.md](wirebus/DESIGN.md): datagram format, transport v2, profiles, measurement results
- [semfs/DESIGN.md](semfs/DESIGN.md): WAL format, index, 9P, sync, conflict resolution, daemon, FUSE
- [chrono/DESIGN.md](chrono/DESIGN.md): event structure, output format, WAL integration

## License

[ISC](LICENSE): free to use, modify, and distribute for any purpose, as long as the copyright notice and the license text stay with the copies.
