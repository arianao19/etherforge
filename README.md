# etherforge

English | [Bahasa Indonesia](README.id.md)

A set of small system components in plain C11 for home/lab networks: real-time UDP transport, a WAL-based virtual filesystem synced between nodes, a process tracer, and an FM synth core. No module has external dependencies (except the optional FUSE), none uses the heap on the hot path, and all are designed to *fail closed*.

> **Status:** a prototype tested across platforms. Sync between nodes can be encrypted and authenticated with `--sync-key`. See [Security](#security).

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
  - [fmdsp: offline FM synth](#fmdsp-offline-fm-synth)
  - [wirebus probe: network test](#wirebus-probe-network-test)
- [Data guarantees](#data-guarantees)
- [Known limits](#known-limits)
  - [Capacity](#capacity)
- [Security](#security)
- [Repository layout](#repository-layout)
- [Development conventions](#development-conventions)
- [Further documentation](#further-documentation)

## Architecture

```
             9P client (AF_UNIX)       mount FUSE         chrono run --wal
                     │                     │                    │
                     ▼                     ▼                    │
              ┌─────────────┐       ┌────────────┐              │
              │   semfsd    │       │ semfs_fuse │              │
              └──────┬──────┘       └─────┬──────┘              │
                     │   sf_index_write / sf_index_commit       │
                     ▼                     ▼                    ▼
              ┌──────────────────────────────────────────────────────┐
              │ index (fixed arena)  ◄── replay ──  WAL "SFW1" (CRC)  │
              └──────────────────────────────────────────────────────┘
                     │ WAL records (fragments "SS", resend "SR")
                     ▼
              ┌─────────────┐   UDP, jitter buffer, SACK, XOR FEC   ┌─────────────┐
              │ wirebus v2  │ ◄───────────────────────────────────► │ wirebus v2  │
              └─────────────┘                                        └─────────────┘
                  node A                                                 node B
```

- The **WAL** is the only source of truth. The index is rebuilt from the WAL at startup.
- Every write goes through one path: capacity *preflight* → WAL append → apply to index → `fsync`. Because of this, the WAL never contains a record that fails to replay.
- `wirebus` is only a transport pipe. Sync sends WAL records as they are, together with their stamp (origin, oseq, Lamport). Any number of nodes works: each node keeps a version vector, each key is a *last-writer-wins* register, and records are relayed between peers, so all nodes converge to the same contents (see [semfs/DESIGN.md](semfs/DESIGN.md#n-node-replication-version-vector--lww)).

## Modules

| Module | Contents | Document |
|---|---|---|
| [`wirebus`](wirebus/) | UDP transport v2: adaptive jitter buffer, SACK, deadline-based retry, XOR parity, `probe` for benchmarks | [DESIGN](wirebus/DESIGN.md) |
| [`semfs`](semfs/) | `SFW1` WAL, graph/directory index, 9P2000 server, `semfsd` daemon with N-node sync (version vector + LWW + tombstone GC), FUSE adapter | [DESIGN](semfs/DESIGN.md) |
| [`chrono`](chrono/) | `chrono run -- CMD` tracer: START/EXIT/RESOURCE events (48 bytes per event) in a ring buffer, can be written to the semfs WAL | [DESIGN](chrono/DESIGN.md) |
| [`fmdsp`](fmdsp/) | 6-operator fixed-point FM synth core (deterministic across architectures), envelope, PCM render CLI | [DESIGN](fmdsp/DESIGN.md) |

Module dependencies: `semfs` uses `wirebus` (transport and `monotime.h`), `chrono` uses `semfs` (WAL + index) and `wirebus/monotime.h`. `fmdsp` stands alone.

## Supported platforms

The code uses C11 + POSIX.1-2008, with a C99 + POSIX.1-2001 fallback for old systems. Byte order is always serialized explicitly, so nothing depends on endianness, and 64-bit `off_t` is forced through `-D_FILE_OFFSET_BITS=64`. The only non-POSIX part is the FUSE adapter (optional).

**Verified** matrix (18 December 2026; every row ran on the final code):

| OS | Architecture | Compiler / libc | `make test` C11 | C99 (`STD=-std=c99`) | ASan + UBSan | Real FUSE |
|---|---|---|---|---|---|---|
| macOS 27 | arm64 | Apple clang | ✅ | ✅ | ✅ | ✅ macFUSE |
| Debian 12 (Raspberry Pi OS) | aarch64 | gcc 12.2, glibc 2.36 | ✅ | ✅ | ✅ | ✅ fuse3, v9fs (9P) |
| FreeBSD 15.1 | amd64 | clang 19.1 | ✅ | ✅ | ✅ | ✅ fusefs |
| FreeBSD 15.1 (lib32) | i386 | clang 19.1 `-m32` | ✅ | - | - | - |
| FreeBSD 13.0 (UTM VM) | arm64 | clang 11.0.1 | ✅ | ✅ | - | - |
| OpenBSD 8.0 (UTM VM) | arm64 | clang 22.1.6 | ✅ | ✅ | - (no ASan on this target) | - |
| Mac OS X 10.6.8 Snow Leopard (UTM VM) | x86_64 | clang with the 10.6 SDK, built on macOS 27 | ✅ | ✅ | - | - |
| Windows XP + Cygwin 2.5.2 (UTM VM) | i386 | gcc 5.4.0, newlib | ✅ | ✅ | - | - |
| FreeBSD 10.4 userland, 2017 (chroot) | amd64 | clang 3.4.1 | ✅ | ✅ | - | - |
| FreeBSD 9.3 userland, 2014 (chroot) | amd64 | gcc 4.2.1, clang 3.4.1 | ✅ clang | ✅ gcc, clang | - | - |
| Debian 12 (container) | aarch64 | gcc 12.2, glibc 2.36 | ✅ | ✅ | - | - |
| Alpine 3.25 (container) | aarch64 | gcc 15.2, **musl** | ✅ | ✅ | - | - |
| Alpine 3.25 (QEMU) | x86_64 | gcc 15.2, musl | ✅ | ✅ | - | - |
| Alpine 3.25 (QEMU) | **s390x big-endian** | gcc 15.2, musl | ✅ | ✅ | - | - |
| Debian 8 jessie, 2015 (container) | aarch64 | gcc 4.9.2, glibc 2.19 | ✅ | ✅ | - | - |
| Ubuntu 14.04, 2014 (container) | aarch64 | gcc 4.8.4, glibc 2.19 | ✅ | ✅ | - | - |
| CentOS 7, 2014 (container) | aarch64 | gcc 4.8.5, glibc 2.17 | ✅ | ✅ | - | - |
| Debian 7 wheezy, 2013 (QEMU, `LDLIBS=-lrt`) | i386 | gcc 4.7.2, glibc 2.13 | ✅ | ✅ | - | - |
| Debian 6 squeeze, 2011 (QEMU, `LDLIBS=-lrt`) | i386 | gcc 4.4.5, glibc 2.11 | - (no C11) | ✅ | - | - |

All rows use `-Werror`. gcc 4.8 has no `<stdatomic.h>`: fmdsp automatically uses a `volatile` fallback (safe because it only does relaxed loads/stores of aligned int32). The old Darwin clock path (`mach_absolute_time`) is exercised in `test_frame` with `CLOCK_MONOTONIC` hidden. The Snow Leopard binaries were cross-built on macOS 27 (deployment target 10.6, so the `mach_absolute_time` clock path) and run on a real 10.6.8 install. XP needs Cygwin packages `gcc-core`, `make` and `diffutils`. Property and stress tests: see [Build and test](#build-and-test).

**Old and special systems** (no machine available to test yet, so the status is *not verified*; the code paths exist):

| System | How to build | Notes |
|---|---|---|
| Mac OS X 10.6 native toolchain (Xcode 3.2, gcc 4.2 / clang 1.x) | `make test STD=-std=c99` | Running on 10.6.8 is verified above with cross-built binaries; building with Xcode 3.2 itself is not tested. FUSE: old OSXFUSE does not provide fuse3, so use 9P |
| Older Linux, glibc < 2.11 (CentOS 5, kernel 2.6.18) | `make test STD=-std=c99 LDLIBS=-lrt` | `-lrt` for `clock_gettime`. glibc 2.11 with gcc 4.4 is verified (Debian 6 above); gcc 4.1 should work with C99 but is not tested |
| Old FreeBSD kernels (8 to 10) | `make test` (clang) or `STD=-std=c99` (base gcc 4.2) | The 9.3 and 10.4 userlands (libc, compilers) are verified above, but in a chroot on a 15.1 kernel; an old kernel itself is not tested. The APIs used (`poll`, `pread`, `writev`, `fcntl` lock, `getaddrinfo`, `CLOCK_MONOTONIC`) have existed since FreeBSD 7 |
| Old OpenBSD (before 8.0) | `make test STD=-std=c99` (base gcc 4.2.1 in old releases) | OpenBSD 8.0 is verified above. An OpenBSD 6.0 VM was tried, but the install did not complete. BSD `make` is supported |
| Windows 10/11 | WSL2 (recommended) or Cygwin/MSYS2 | - |
| Other big-endian (PowerPC, MIPS, SPARC) | `make test` | s390x big-endian already passes; the format is the same because it is serialized byte by byte |

## Quick start

```sh
cd etherforge
make test        # all modules in order, stops at the first failure
```

Minimum requirements: a C99 or newer compiler and `make` (GNU make or BSD make). The default is `-std=c11`; old compilers use `make STD=-std=c99` (see [Platforms](#supported-platforms)). Optional: `pkg-config` + fuse3 for `semfs_fuse`.

New to the code? [docs/WALKTHROUGH.md](docs/WALKTHROUGH.md) gives a reading order and runs a three-node sync on one machine.

## Build and test

`make test` and `make clean` at the root run the same target in all four modules. Each module also has its own `Makefile` that can be run from its folder; the variables below apply to both.

| Command | Purpose |
|---|---|
| `make test` | Build + all module tests |
| `make test WERROR=-Werror` | Strict mode: warnings are errors (used for verification) |
| `make test CC=gcc` / `CC=clang` / `CC="cc -m32"` | Choose compiler/target. `CC` can also come from the environment |
| `make CFLAGS="..."` | Replace all flags, for example for sanitizers (see below) |
| `make test CPPFLAGS="-DSF_WAL_VALUE_MAX=1048576"` | Change capacity at compile time (see [Capacity](#capacity)) |
| `make test STD=-std=c99` | C99 mode for old compilers (gcc < 4.7, Xcode 3). The `_Static_assert` and atomics shims turn on automatically |
| `make test LDLIBS=-lrt` | glibc < 2.17 (e.g. CentOS 6): `clock_gettime` is in `librt` |
| `make -C semfs stress` | Long random property test: 2000 seeds × 1000 steps of 4-node merge (±2 minutes) |
| `make -C semfs benchmark` | Index + WAL benchmark (`./bench [entries] [bytes]`) |
| `make clean` | Remove build output |
| `make -C semfs semfs_fuse` | Build the FUSE adapter (needs fuse3) |
| `sh semfs/test_fuse_mount.sh` | Real kernel FUSE mount test (manual, does not change system configuration) |
| `sh semfs/test_9p_mount.sh` | Linux v9fs mount of `semfsd` (manual, needs `sudo` for `mount`) |
| `make -C wirebus test-probe` | Test `probe` v2 on loopback |

`-Werror` is intentionally off by default, so the build does not fail just because a newer compiler adds a new kind of warning.

**Sanitizers** (ASan + UBSan):

```sh
SAN='-O1 -g -std=c11 -Wall -Wextra -Werror -pedantic -D_FILE_OFFSET_BITS=64 -I../wirebus -I../semfs -fsanitize=address,undefined -fno-omit-frame-pointer'
for m in wirebus semfs chrono fmdsp; do (cd "$m" && make clean && make test CFLAGS="$SAN") || break; done
```

**Test coverage:**

| Test | Contents |
|---|---|
| `test_wal` | Replay, torn tail (including a torn record followed by zeros), corrupt CRC, inter-process and in-process locks, mixed v1/v2 records, meta records (NOOP/IDENT/HORIZON), CRC-protected stamps, read window after truncate and reopen, failed append (file size limit) leaves no bytes |
| `test_index` | Arena and slot compaction, capacity preflight, `pwrite`/truncate semantics, create/remove/rename, tags/edges move on rename and are deleted on unlink |
| `test_gc` | 8-slot index: tombstones hold back new keys, the horizon drops exactly the stable tombstones, `HORIZON` records make replay identical, unknown origins below the watermark are rejected, a horizon without peers does not pass Lamport, a full origin table is rejected before reaching the WAL |
| `test_converge` | Random property test against an oracle: 4 nodes, random writes/deletes/sends (including duplicates), restarts (replay), GC. After each round all nodes must match the oracle `max(lamport, origin)` per key. Deterministic per seed: `./test_converge SEED_COUNT STEPS` |
| `test_sync` | Fragments, gap/resend, duplicates, LWW with origin tie-break, relay through a third node, zombie loses to tombstone, rejections (origin gap, own origin, unknown origin below the watermark), retire (maximum cut under concurrency, writes before the cut still arrive, a retired node becomes read-only, replay) |
| `test_p9`, `test_p9_server` | `msize` limits, directory listing in whole entries, `OTRUNC`, `create`/`remove`/`wstat`; `test_p9_server` drives the socket of a real `semfsd` (split and oversized frames, disconnects, `0600` mode) |
| `test_auth` | SHA-256 vectors, HMAC RFC 4231, ChaCha20 RFC 8439, tampering, wrong key, reflection, epoch replay, replay within an epoch (window of 64), key isolation between links, TCP and UDP channel keys kept apart |
| `test_daemon` | End to end over encrypted UDP: 2 nodes, IPv6 when available, convergence of concurrent writes, peer paused for 1.5 seconds, 3-node chain A-B-C (two-way relay), `--retire` via CLI then synced to other nodes, loose key rejected, `chrono` rejected while the WAL is held, catch-up of 3000 records over TCP and again with TCP blocked (`wirebus` only, same final state) |
| `test_mount`, `test_fuse_mount.sh`, `test_9p_mount.sh` | Mount adapter, real FUSE mount, real Linux 9P mount |
| `test_fuzz` | Every parser that reads peer or client bytes (`wirebus` frames, SACK and parity, sealed packets, WAL records and whole WAL files, sync fragments and packed payloads, 9P requests), fed mutated valid input and well-formed input with hostile fields. Checks: outputs in bounds, no forged or replayed packet opens, a parsed record has no trailing bytes, the merged WAL replays to the same version vector. Standard library only; deterministic per seed: `./test_fuzz ITERATIONS SEED`, best under the sanitizers above |
| `test_frame`, `test_transport` | Datagram format, jitter buffer, SACK, parity; fallback clock (Snow Leopard/`gettimeofday` path), sequence exhaustion and stream restart |

The semfs suite has also been run with large capacity (`SF_WAL_VALUE_MAX=1 MiB`, 32 MiB index, 16384 entries).

**Benchmark** (`make -C semfs benchmark`; 256 B files, every write flushed to media):

| Operation | macOS arm64, USB SSD | Pi 4 aarch64, USB SSD | FreeBSD amd64, ZFS |
|---|---:|---:|---:|
| create / rewrite | 3.8 / 3.8 ms | 1.1 / 1.2 ms | 0.81 / 0.82 ms |
| random lookup (includes `snprintf` of the name) | 0.15 µs | 0.67 µs | 0.55 µs |
| WAL replay at startup | 0.44 µs/record | 1.25 µs/record | 1.21 µs/record |
| live sync on `wirebus`, 316-byte records, 2 nodes on localhost | 363 KB/s | - | - |
| catch-up over TCP, 100,000 records of 316 B (31 MB), localhost | 86 MB/s | 18.5 MB/s | 36.8 MB/s |

Write time is the physical cost of flushing the disk cache (without `F_FULLFSYNC`, macOS records 16 µs, but the data is still in cache and can be lost on power failure). Apart from the flush, CPU per write is about 16 µs. Lookup uses FNV-1a open addressing hashing, replay uses slicing-by-8 CRC and reads the log through a 320 KiB window (before: two `pread` calls per record, 3.4x to 5.6x slower), and the write path does one `writev` per record. Live sync sends one payload per 2.5 ms slot and packs small records into it, so a link carries at most about 400 KB/s; that is the `wirebus` pacing, not CPU. A peer more than 1000 records behind gets the backlog over one TCP stream instead, where the limit is CPU (HMAC-SHA256, and one `writev` per merged record). The 3000-record test in `test_daemon` takes 0.05 s over TCP and 2.5 s on `wirebus` alone.

## Usage

### semfsd: filesystem + sync

Single node, access through a local 9P socket:

```sh
cd semfs && make semfsd
./semfsd --wal ~/brain.wal --socket /tmp/semfs.sock
```

Several nodes syncing with each other, encrypted with a shared key. Each node only needs to know some of the other nodes (max. 8 peers per daemon); records are relayed, so any connected graph (chain, star, mesh) is enough:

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

A new node (empty WAL) rejects local writes until it has caught up with the logs of all its peers once; after that it runs normally.

**Removing a node that is gone for good** (broken disk, device sold). That node holds back tombstone GC until it is removed:

```sh
./semfsd --wal b.wal --members            # list writers: origin, write count, status
# stop semfsd on this node first (the WAL is locked), then:
./semfsd --wal b.wal --retire 3323322723  # origin from --members
# start semfsd again: the RETIRE record syncs to all nodes
```

Run it on a node that has caught up (that origin's `writes` column is the same on all nodes). Also remove its `--sync-peer` from the nodes that used to connect to it directly, because a link that is never heard from also holds back GC.

| Option | Description |
|---|---|
| `--wal PATH` | WAL file (created if missing). Only one process may hold it |
| `--socket PATH` | 9P `AF_UNIX` socket, mode `0600`. Max 103 bytes on macOS/BSD, 107 on Linux |
| `--sync-port PORT` | Local UDP port. With `--sync-key`, also a TCP port with the same number, for catch-up (open both in a firewall) |
| `--sync-peer ADDR` | `IPv4:PORT`, `[IPv6]:PORT`, or `hostname:PORT`. Can be repeated (max. 8) |
| `--sync-session ID` | This node's `wirebus` session id |
| `--sync-peer-session ID` | Peer session id, paired with `--sync-peer` in order. All ids must be distinct |
| `--sync-key FILE` | Shared key (≥ 32 random bytes, mode `0600`). Enables encryption + authentication. Without this option the daemon prints a warning and sends plaintext |
| `--wifi` | `wirebus` profile for Wi-Fi (larger burst reserve) |

`SIGINT`/`SIGTERM` stop the daemon cleanly: connections are closed, the WAL is `fsync`ed, the socket is removed.

### Access via FUSE

```sh
make -C semfs semfs_fuse
mkdir -p ~/brain
./semfs/semfs_fuse --wal ~/brain.wal ~/brain        # add -f for foreground
umount ~/brain                                      # Linux: fusermount3 -u ~/brain
```

Supported: `getattr`, `readdir`, `open`, `read`, `write` (`pwrite` semantics), `truncate`, `create`, `mkdir`, `unlink`, `rmdir`, `rename`, and `utimens`/`chmod`/`chown` (accepted, not stored). Shell `>`, `>>`, `dd conv=notrunc`, `mkdir`, `mv` (files and non-empty folders), `rm`, `rmdir` have been tested on a real mount. Renaming a non-empty folder returns `EXDEV`, so `mv` automatically copies and then deletes. The adapter holds the WAL exclusively, so do not run it at the same time as `semfsd` on the same WAL.

### Access via 9P

`semfsd` serves 9P2000 on an `AF_UNIX` socket, with at most 4 clients at once and 32 fids per session. Supported messages: `version`, `attach`, `walk`, `open` (including `OTRUNC`), `create` (files and directories), `read`, `write`, `stat`, `wstat` (rename within the same directory and length change; mode/time are accepted but not stored), `remove` (directories must be empty), `clunk`, `flush`. `auth` is rejected; access is limited by socket permissions. `msize` is negotiated (256 to 65536) and honored in every reply.

Linux can mount it with the kernel 9P client; `sh semfs/test_9p_mount.sh` runs the same file operations as the FUSE test against it:

```sh
sudo mount -t 9p -o trans=unix,version=9p2000,dfltuid=$(id -u),dfltgid=$(id -g) /tmp/semfs.sock /mnt
```

plan9port should also work (`9p -a unix!/tmp/semfs.sock ls /`); it is not tested.

### chrono: process tracer

```sh
cd chrono && make chrono
./chrono run -- /bin/sleep 1                      # START/EXIT/RESOURCE events
./chrono run --summary -- make -C ../fmdsp test   # summary of duration, CPU, maxrss
./chrono run --filter EXIT -- ls                  # only specific types
./chrono run --wal ~/brain.wal -- ./build.sh      # store in semfs: /chrono/<start_seconds>-<pid>
```

One run is stored as one file (one line per event) in one WAL record, so it is never stored half-way. The `chrono` exit code follows the command it ran: 127 if the command is not found, 126 if it cannot be executed, 128+n if it was killed by signal n, and 1 if `chrono` itself fails (for example, the WAL is held by `semfsd`). While waiting, `chrono` ignores SIGINT/SIGQUIT like `time(1)`, so Ctrl-C stops the command but the result is still reported. To record into a running node, write to a WAL the daemon is not using, or stop the daemon first.

### fmdsp: offline FM synth

```sh
cd fmdsp && make fmdsp_cli
./fmdsp_cli --frames 48000 --rate 48000 --freq 440 --attack 480 --release 4800 \
  --release-at 24000 --op 0:131072:12000 --out tone.pcm
# Play (PCM s16le mono):  ffplay -f s16le -ar 48000 -ac 1 tone.pcm
```

`--freq` 1 to 65535 Hz (Q16.16 limit), `--rate` 8000 to 192000 Hz. The output is deterministic: the same input produces the same bytes on every architecture.

### wirebus probe: network test

```sh
cd wirebus && make probe
./probe serve 192.0.2.5 192.0.2.10                     # server side (IPv4 or IPv6)
./probe ping  192.0.2.10 192.0.2.5                     # v1 RTT
./probe v2 ping 192.0.2.10 192.0.2.5 burst 30 42       # v2 stream: clean|random|burst
./probe serve fd00::5 fd00::10                             # IPv6; link-local: fe80::1%en0
sh mesh.sh 30 42                                           # 3-node test (needs SSH to the nodes)
```

How to read the results, and measurement baselines, are in [wirebus/DESIGN.md](wirebus/DESIGN.md).

## Data guarantees

| Aspect | Guarantee |
|---|---|
| Integrity | Every WAL record has a CRC32. A torn tail (interrupted append or zero-fill after a crash) is cut off on open. A corrupt record in the middle makes open fail without cutting anything, so valid records after it are not lost |
| Atomicity | Capacity preflight before append: the WAL and the index never diverge, and replay always succeeds |
| Durability | 9P/FUSE writes are flushed to media before success is returned, surviving power loss: `fsync`, or `F_FULLFSYNC` on macOS (where `fsync` only reaches the disk cache). The WAL and the epoch file are flushed before anything is sent to a peer, so a crash never takes back a write or nonce that another node has already seen |
| Single writer | Inter-process `fcntl` lock + in-process dev/inode registry. A second writer fails instead of overwriting |
| Sync consistency | All nodes that have received each other's logs hold the same contents per key (*strong eventual consistency*), tested with a random oracle (`test_converge`). Version vectors are equal |
| Conflicts | Concurrent writes to the same key: the largest `(lamport, origin)` stamp wins on every node, including against a delete (tombstone). No rebase, no rollback |
| Duplicate / lost writes | Dedup per `(origin, oseq)` dot. A hole in one origin's stream, a node's own dot coming back (backup restore), or a foreign node with a stamp below the GC horizon is rejected (*fail-closed*) |
| Rename | Two records (write the new name, then delete the old name). A crash in between leaves both names, never loses both |
| Sync packets (with `--sync-key`) | Encrypted with ChaCha20 and authenticated with HMAC-SHA256 (encrypt-then-MAC). Forged, corrupt, or replayed packets from an old session are dropped like lost packets |

## Known limits

| Area | Limit | Reason / workaround |
|---|---|---|
| Capacity | Fixed at compile time (defaults below). Writes that exceed the limit are rejected before reaching the WAL | Heap-free arena. Raise it through `CPPFLAGS`, see [Capacity](#capacity) |
| Large files in sync | A record is sent whole. If one fragment is lost, the whole record is resent | With a large `SF_WAL_VALUE_MAX` on a network that drops packets often, sync gets slower (data stays correct) |
| N-node sync | Max. 8 direct peers and 32 origins (writer nodes) over the WAL's lifetime. Records from a 33rd origin are rejected before reaching the WAL (the WAL can still be replayed); retired origins keep their slot | Fixed arena limit; raise `SF_SYNC_PEERS_MAX`/`SF_INDEX_ORIGINS_MAX` through `CPPFLAGS` |
| Sync throughput | Live records: about 400 KB/s per link (one 1020-byte payload per 2.5 ms slot, small records packed). A backlog of more than 1000 records goes over TCP (86 MB/s on localhost); one catch-up stream in each direction per daemon, other peers wait their turn | `wirebus` is paced for latency. Without `--sync-key`, or with the TCP port blocked, catch-up stays on `wirebus`: same result, slower |
| Echo | A link replays the sender's whole log, including records the receiver wrote itself; they are dropped as duplicates on arrival | Each link replays the log in order (Bayou anti-entropy). Skipping them needs a skip frame in the protocol (not implemented). The TCP echo runs after a catch-up, never alongside it |
| Nodes gone for good | Hold back tombstone GC until the operator runs `semfsd --retire` (see [semfsd](#semfsd-filesystem--sync)). Retire is only safe if that node is really dead and all its writes have spread (the `writes` count in `--members` is the same on all nodes) | Same as Cassandra's `removenode`. A node that turns out to be alive becomes read-only; it rejoins with a new WAL |
| Conflicts | Last-writer-wins per key: losing concurrent writes are not visible (they remain in the WAL as NOOP) | Deliberate choice; file contents are not merged at the byte level |
| Concurrent rename | Rename = write new name + delete old name. Two nodes renaming the same file at the same time can produce two copies | Data is never lost (Kleppmann et al. 2022 discuss an atomic *move* operation) |
| Rename | 9P: only within the same directory (9P2000 protocol limit). FUSE: non-empty folders are moved by copy+delete (`EXDEV`) | Each entry is its own record, so moving a tree cannot be atomic |
| Metadata | Mode, owner, and timestamps are not stored | The semantic graph is deliberately separate from file contents. Tags and edges move/are deleted together with their path |
| Concurrency | One thread per process (FUSE is forced to `-s`) | Deliberate: the write path is bound by flushing to media (see Benchmark), lookup is under 1 µs; locks would only add cost without throughput |
| Upgrade from WAL v1 | Nodes syncing with the old version must be in sync with each other before upgrading | v1 records have no stamp, so they are treated as one shared history |
| chrono | Only its own child processes, no syscall tracing/PMU | See [chrono/DESIGN.md](chrono/DESIGN.md) |
| fmdsp | No DX7/FM-1 SysEx, MIDI/BLE, or audio backend yet | See [fmdsp/DESIGN.md](fmdsp/DESIGN.md) |

### Capacity

| Macro | Default | Meaning |
|---|---|---|
| `SF_INDEX_MAX_ENTRIES` | 4096 | Number of live paths/tags/edges. Deleted slots are reused |
| `SF_INDEX_KEY_BYTES` | 256 KiB | Total bytes of path/tag/edge names |
| `SF_INDEX_VALUE_BYTES` | 4 MiB | Total live file contents (compacted automatically) |
| `SF_WAL_VALUE_MAX` | 64 KiB | Maximum size of one file (4 KiB to 16 MiB). **Must be the same on all syncing nodes**; a node with a smaller limit rejects larger records (*fail-closed*) |

Example: files up to 1 MiB with a 64 MiB index.

```sh
make -C semfs clean
make -C semfs semfsd CPPFLAGS="-DSF_WAL_VALUE_MAX=1048576 -DSF_INDEX_VALUE_BYTES=67108864"
```

The process's static memory is roughly `SF_INDEX_VALUE_BYTES + SF_INDEX_KEY_BYTES + 48 × SF_INDEX_MAX_ENTRIES + 4 × SF_WAL_VALUE_MAX` (40-byte slot + 2 hash buckets of 4 bytes per entry; default ≈ 4.7 MB).

## Security

- **Sync:** with `--sync-key`, every datagram is encrypted with ChaCha20 and authenticated with HMAC-SHA256 (16-byte tag, *encrypt-then-MAC*). The encryption and MAC keys are derived per (sender, receiver) pair from the shared key and both session ids, so two links never use the same key and nonce, and packets for one peer are not accepted by another. The nonce consists of an *epoch* (incremented and `fsync`ed to `WAL.epoch` at every start) and a per-packet counter. Packets from an old epoch are rejected; within one epoch, a 64-packet sliding window (RFC 4303 §3.4.3) rejects replayed packets.
- **Do not delete `WAL.epoch` or restore an older copy of it** while the key is still in use. If that file is lost, create a new key, because the epoch will start from 1 again and nonces can repeat.
- The key file must be a regular file with mode `0600` (like an SSH key). A key readable by other users is rejected and the daemon does not start.
- Without `--sync-key`, sync runs in plaintext without authentication (compatible with old versions) and the daemon shows a warning. Use it only on a trusted LAN or over a tunnel (WireGuard/Tailscale).
- **TCP catch-up** (only with `--sync-key`): the daemon listens on TCP at the sync port number. A connection must send an authenticated hello within 2 seconds and is closed at the first frame that fails verification. Its keys come from a separate derivation (channel `b`), so TCP and UDP never share a (key, nonce) pair. One stream is served at a time and extra connections are closed at once, so a connection flood can only push catch-up back to `wirebus`; it cannot stop sync or reach the merge code.
- The cryptography is implemented in-house without dependencies and tested against official vectors (FIPS 180-4, RFC 4231, RFC 8439), but **has not been audited by a third party**. For sensitive data, still run it over WireGuard.
- The 9P socket is created with mode `0600`, so only the owning user can connect. The daemon refuses to overwrite a socket path that is not a socket.
- All network and protocol input is validated for length and range. Unknown or corrupt messages are rejected (*fail-closed*). `semfs/test_fuzz` feeds every such parser mutated and hostile input; run it under ASan/UBSan for a long session with `./test_fuzz 2000000 SEED`.
- No command in this repo changes system configuration or the firewall, or installs packages.

## Repository layout

```
etherforge/
├── README.md            this document (README.id.md: Indonesian)
├── LICENSE              0BSD
├── CONTRIBUTING.md      how to report bugs and send patches
├── CHANGELOG.md
├── Makefile             make test / make clean for all modules
├── .github/workflows/   CI: Linux, macOS, FreeBSD
├── docs/WALKTHROUGH.md  guided tour of the code
├── wirebus/             UDP transport v2 + probe + mesh.sh
├── semfs/               WAL, index, 9P, sync, semfsd, semfs_fuse
│   ├── wal.[ch]         SFW1 format, lock, read cursor, truncate
│   ├── index.[ch]       index arena, compaction, commit/write/truncate/create/remove/rename
│   ├── test_converge.c  N-node property test against an oracle (make stress)
│   ├── test_fuzz.c      stdlib fuzzer for every network and 9P parser
│   ├── bench.c          index + WAL benchmark (make benchmark)
│   ├── auth.[ch]        SHA-256, HMAC, ChaCha20, sync packet sealing
│   ├── p9.[ch]          9P2000 handler
│   ├── p9_server.[ch]   owner-only AF_UNIX listening socket
│   ├── sync.[ch]        fragments, resend, peer record merge
│   ├── fallback.[ch]    mount API (SfMount) for FUSE
│   ├── semfsd.c         daemon
│   ├── semfs_fuse.c     FUSE3 adapter
│   └── test_*.c, test_fuse_mount.sh, test_9p_mount.sh
├── chrono/              tracer + WAL bridge
└── fmdsp/               FM synth + CLI
```

## Development conventions

- **Language:** C11 + POSIX.1-2008, with a C99 fallback for old compilers. No compiler extensions, no new dependencies.
- **Memory:** no heap on the hot path. Fixed-size buffers, explicit limits in headers.
- **Errors:** *fail-closed*. Functions return `bool`/enum. Input is rejected before it is logged to the WAL, so the WAL never contains a record that replay rejects.
- **Tests first:** every bug fix comes with a regression test. Before finishing, run `make test WERROR=-Werror` and the sanitizers on all modules. For portability changes, repeat on Linux and BSD.
- **Comments:** explain *why*, not *what*. Shortcuts are marked `shortcut: <limit>, <when to replace>`.

## Further documentation

- [docs/WALKTHROUGH.md](docs/WALKTHROUGH.md): reading order, one write followed end to end, invariants, labs, where to make a change
- [CONTRIBUTING.md](CONTRIBUTING.md): code rules, the test commands to run before a patch
- [wirebus/DESIGN.md](wirebus/DESIGN.md): datagram format, transport v2, profiles, measurement results
- [semfs/DESIGN.md](semfs/DESIGN.md): WAL format, index, 9P, sync, conflict resolution, daemon, FUSE
- [chrono/DESIGN.md](chrono/DESIGN.md): event structure, output format, WAL integration
- [fmdsp/DESIGN.md](fmdsp/DESIGN.md): fixed-point FM model, envelope, API

## License

[0BSD](LICENSE): free to use, modify, and distribute for any purpose, with no attribution requirement.
