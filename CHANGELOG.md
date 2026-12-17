# Changelog

All notable changes are listed here. Dates are UTC. Format: [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## Unreleased

First public release.

### Modules

- `wirebus`: UDP transport v2 with adaptive jitter buffer, selective ACK, deadline-aware retry and XOR parity; `probe` for measurements.
- `semfs`: WAL `SFW1` (v1 and v2 records), fixed-arena index with tags and edges, 9P2000 over `AF_UNIX`, FUSE3 adapter, `semfsd` with N-node sync (version vectors, last-writer-wins on `(lamport, origin)`, relay, tombstone GC by gossiped horizon, `--retire` for dead nodes), optional ChaCha20 + HMAC-SHA256 sync encryption.
- `chrono`: process tracer (`chrono run`), each run stored as one WAL record.
- `fmdsp`: integer-only 6-operator FM core with attack/release envelope and a PCM CLI.

### Wire and file formats

- WAL ops: PUT 1, DELETE 2, NOOP 3, IDENT 4, HORIZON 5, RETIRE 6. v1 WALs still open.
- Sync keys are derived per (sender, receiver) pair. Peers must run the same version.
- A sync payload carries one fragment of a large record or several whole small records (see `semfs/DESIGN.md`, Packing).

### Performance (measured, see README Benchmark)

- WAL replay reads through a 320 KiB window instead of two `pread` calls per record: 3.9x to 5.6x faster startup.
- Sync packs small records into one 2.5 ms slot: 122 to 363 KB/s with 316-byte records.
- The WAL keeps one read cursor per reader: with several sync links a read no longer rescans the log (4 ms to 1.8 us per read at 40,000 records).
- `chrono` stores a run at `/chrono/<start_seconds>-<pid>`, one line per event.
