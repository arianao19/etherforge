# chrono: process tracer

## Goal

`chrono` runs a command and records when it started, when it ended, and what resources it used:

- Events carry monotonic timestamps and go into a fixed-size ring buffer supplied by the caller.
- No heap allocation on the recording path.
- The first phase covers only its own child processes (`chrono run -- CMD ...`). It does not attach to other processes and does not trace kernel syscalls yet.

## Principles and guardrails

- C11, plus POSIX calls for the monotonic clock and child processes.
- Fixed-size 48-byte event record; `CLOCK_MONOTONIC` timestamp in nanoseconds.
- The ring has a fixed capacity. When it is full, the oldest event is overwritten and `dropped` is incremented.
- The ring assigns `seq`, starting at 1. The local ring has no `seq` gaps, because overwrites are counted in `dropped`.
- The tracer attaches only to child processes it creates, never to processes owned by other users.

## Event structure

| Field | Size | Meaning |
|---|---:|---|
| `seq` | 8 | monotonic sequence number from the ring |
| `ts_ns` | 8 | local monotonic timestamp (ns) |
| `arg0` | 8 | extra argument (e.g. duration/address) |
| `arg1` | 8 | extra argument |
| `code` | 8 | event code (e.g. exit status) or extra metric |
| `pid` | 4 | PID of the child/recording process |
| `kind` | 2 | event kind |
| `flags` | 2 | future flags |

Total 48 bytes. Event kinds: `START`, `STOP`, `MARK`, `SYSCALL`, `SIGNAL`, `EXIT`, `SAMPLE`, `RESOURCE`. For `RESOURCE`: `arg0 = maxrss_bytes`, `arg1 = user_cpu_ns`, `code = sys_cpu_ns`. Telemetry is taken with `getrusage(RUSAGE_CHILDREN)` after `waitpid`; `ru_maxrss` is normalized to bytes (macOS already reports bytes, Linux/FreeBSD are multiplied by 1024).

`chrono run` supports `--summary` (one compact line `summary events=... dropped=... exit=... duration_ns=... user_ns=... sys_ns=... maxrss_bytes=...`) and `--filter K1,K2,...` (`ALL`, `START`, `EXIT`, `RESOURCE`, etc.; unknown names exit with code 2).

## CLI output format

One line per event:

```text
seq=1 ts_ns=... kind=START pid=123 code=0 arg0=0 arg1=0
seq=2 ts_ns=... kind=EXIT pid=123 code=0 arg0=... arg1=0
```

`chrono run -- CMD [ARGS...]` starts the child with `fork`/`execvp`, records `START` before waiting, `EXIT` after `waitpid` with `code` set to the exit status (or `128 + signal`) and `arg0` to the duration in ns, then `RESOURCE` from `getrusage`. The CLI exits with the child's status: its own exit code, `128 + n` if it was killed by signal n, 127 if the command was not found and 126 if it could not be executed (shell convention; the `execvp` error message is printed to stderr). While waiting for the child, `chrono` ignores SIGINT and SIGQUIT like `time(1)`: Ctrl-C from the terminal stops the child, and `chrono` still prints and stores the result.

## `semfs` WAL integration

`chrono_wal.h`/`chrono_wal.c` write the event ring to the `semfs` WAL (`SFW1`), with no heap on the recording path:

- One run = one file = one WAL record. Key `p/chrono/<start_seconds>-<pid>` (semfs path namespace `p`; `<start_seconds>` is the Unix time when `chrono` started, recorded before `fork`). Value: all events produced by `chrono_format_event`, one line per event ending in a newline.
- `chrono run --wal PATH -- CMD...` opens/creates the WAL (`repair_tail=true`), loads the semfs index, then writes the run with a single `sf_index_commit` (capacity preflight, so the WAL can always be replayed by `semfsd`) and `fsync`. With one record, a run is never half-written and takes one index slot.
- The OS can reuse PIDs. If the name already exists (same PID in the same second), the new run gets a `.1`, `.2`, ... suffix up to `.999`; past that the run is refused. An older run is never overwritten.
- The `/chrono` listing sorts lexicographically, which is start-time order (until the year 2286, when Unix time becomes 11 digits).
- If the WAL cannot be opened or written, or the event output cannot be written (closed stdout, full disk), the CLI exits with code 1; the ring is still built first.

## Windows

`chrono` starts the command with `CreateProcessW` in a job object instead of `fork`/`execvp`. Events and output keep the same format; these values differ:

- The command is searched the way `CreateProcess` does (the directory of `chrono`, the current directory, system directories, then `PATH`; `.exe` is added). `cmd /c` runs shell built-ins and `.bat` files.
- A command that cannot start records no events: there is no child. `chrono` prints the error and exits 127 (not found) or 126 (any other error), as on POSIX.
- `EXIT` carries the full 32-bit exit code. A crashed child reports its NTSTATUS (for example `3221225477` for an access violation), not `128 + signal`. A child stopped by `TerminateProcess` reports the code given to it.
- `RESOURCE` user and system time come from the job, so they include every process the child started, as `RUSAGE_CHILDREN` does for waited-for descendants. Max RSS is the peak working set of the direct child only: the job has no peak resident size.
- `pid` is the Windows process id.
- Ctrl+C and Ctrl+Break go to the child (same console) while `chrono` keeps waiting and then reports, like the ignored `SIGINT`/`SIGQUIT` on POSIX.
- `test_cli.sh` skips the signal checks and `/dev/full`, and passes 3000 instead of 5000 arguments (a command line holds at most 32767 characters). Each skip prints its reason.

## Core API

- `chrono_ring_init(ring, storage, capacity)`: binds the ring to fixed storage owned by the caller.
- `chrono_record(ring, ts_ns, kind, pid, code, arg0, arg1)`: adds an event; returns `false` only for invalid arguments.
- `chrono_ring_count/at`: reads events from the oldest without copying.
- `chrono_format_event`: formats one event into a caller buffer.
- `chrono_wal_write(path, ring, pid, started)`: writes the whole ring as a single file `/chrono/<started>-<pid>` in the `semfs` WAL.
- `chrono_now_ns`: local monotonic clock.

## File layout

- `DESIGN.md`: this document.
- `chrono.h`, `chrono.c`: API and implementation of the ring/format/clock.
- `chrono_wal.h`, `chrono_wal.c`: bridge from the event ring to the `semfs` WAL.
- `chrono_main.c`: CLI `chrono run [--summary] [--filter ...] [--wal PATH] -- CMD...` + `getrusage` telemetry.
- `test_chrono.c`: deterministic tests for the ring, wrap/dropped, ordering, format and monotonic clock.
- `test_chrono_wal.c`: tests for persisting runs to the `semfs` WAL (one file per run), PID reuse in the same second (`.1` suffix), listing order, and replay after reopen.
- `test_cli.sh`: CLI tests: START/EXIT/RESOURCE events, filter, summary, exit code, invalid filter, `--wal`.
- `Makefile`: `make test` (unit + WAL + CLI) and the `chrono` target (`SEMFS_DIR ?= ../semfs`).

## Next steps

- Per-OS child observation backend (e.g. ptrace/ktrace on FreeBSD/Linux, or instrumenting `chrono_record` inside the child), still limited to its own child processes.
- Periodic sample events and binary/text export, still with no heap on the hot path.
