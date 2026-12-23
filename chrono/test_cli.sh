#!/bin/sh
set -eu

tmpwal=$(mktemp "${TMPDIR:-/tmp}/chrono-cli-wal.XXXXXX")
cleanup() {
    rm -f "$tmpwal"
}
trap cleanup EXIT

# A native Windows chrono (mingw-w64, run from an MSYS2 shell) has no POSIX
# signals to receive or report; those checks are skipped with a note.
windows=false
case "$(uname -s)" in
MINGW* | UCRT* | CLANG*) windows=true ;;
esac
skip() {
    echo "test_cli.sh: skipped on Windows: $*"
}

out=$(./chrono run -- /bin/sh -c 'echo child-ok')
printf '%s\n' "$out" | grep -q '^child-ok$'
printf '%s\n' "$out" | grep -Eq '^seq=1 .* kind=START pid=[0-9]+ code=0 arg0=0 arg1=0$'
printf '%s\n' "$out" | grep -Eq '^seq=2 .* kind=EXIT pid=[0-9]+ code=0 arg0=[0-9]+ arg1=0$'
printf '%s\n' "$out" | grep -Eq '^seq=3 .* kind=RESOURCE pid=[0-9]+ code=[0-9]+ arg0=[0-9]+ arg1=[0-9]+$'

out=$(./chrono run --filter START,EXIT -- /bin/sh -c 'echo child-ok')
printf '%s\n' "$out" | grep -Eq '^seq=1 .* kind=START '
printf '%s\n' "$out" | grep -Eq '^seq=2 .* kind=EXIT '
if printf '%s\n' "$out" | grep -q 'kind=RESOURCE'; then
    exit 1
fi

set +e
out=$(./chrono run --summary -- /bin/sh -c 'exit 7')
rc=$?
set -e
test "$rc" -eq 7
printf '%s\n' "$out" | grep -Eq '^summary events=3 dropped=0 exit=7 duration_ns=[0-9]+ user_ns=[0-9]+ sys_ns=[0-9]+ maxrss_bytes=[0-9]+$'

# Shell convention: 127 not found, 126 not executable; the error is printed.
set +e
err=$(./chrono run -- ./no-such-command-here 2>&1 >/dev/null)
rc=$?
set -e
test "$rc" -eq 127
printf '%s\n' "$err" | grep -q 'no-such-command-here'
set +e
./chrono run -- "$tmpwal" >/dev/null 2>&1 # exists, mode 0600: not executable
rc=$?
set -e
test "$rc" -eq 126

if ./chrono run --filter BAD -- true 2>/dev/null; then
    exit 1
else
    test "$?" -eq 2
fi

out=$(./chrono run --wal "$tmpwal" -- /bin/sh -c 'exit 0')
printf '%s\n' "$out" | grep -q 'kind=RESOURCE'
test -s "$tmpwal"
# With stderr closed the WAL is not mistaken for it.
./chrono run --wal "$tmpwal" -- /bin/sh -c 'exit 0' >/dev/null 2>&-
./chrono run --wal "$tmpwal" -- true >/dev/null
# A small file that is no WAL is left alone.
printf 'pay rent friday' >"$tmpwal"
if ./chrono run --wal "$tmpwal" -- true >/dev/null 2>&1; then
    exit 1
fi
test "$(cat "$tmpwal")" = 'pay rent friday'
if ./chrono run --wal /nonexistent-dir/chrono.wal -- true 2>/dev/null; then
    exit 1
else
    test "$?" -eq 1
fi

# rc CODE CMD...: CMD must exit with CODE; stdout and stderr are dropped.
rc() {
    want=$1
    shift
    set +e
    "$@" >/dev/null 2>&1
    got=$?
    set -e
    if test "$got" -ne "$want"; then
        echo "expected exit $want, got $got: $*" >&2
        exit 1
    fi
}

# Every argument error is exit 2 with usage; help is 0.
rc 2 ./chrono
rc 0 ./chrono --help
rc 0 ./chrono -h
rc 2 ./chrono bogus
rc 2 ./chrono run
rc 2 ./chrono run --
rc 2 ./chrono run --summary
rc 2 ./chrono run --filter
rc 2 ./chrono run --filter '' -- true
rc 2 ./chrono run --filter START, -- true
rc 2 ./chrono run --filter ,START -- true
rc 2 ./chrono run --filter start -- true
rc 2 ./chrono run --wal
rc 2 ./chrono run --bogus -- true
rc 0 ./chrono run --help
test "$(./chrono run --filter ALL -- true | wc -l)" -eq 3
test "$(./chrono run --filter EXIT,EXIT -- true | wc -l)" -eq 1
# Without --, the first non-option word starts the command; "-" is a name.
rc 3 ./chrono run /bin/sh -c 'exit 3'
rc 127 ./chrono run -

if $windows; then
    skip "exit 128 + signal and SIGINT/SIGQUIT while waiting (no POSIX signals;" \
        "chrono reports the full exit code and ignores Ctrl+C/Ctrl+Break instead)"
else
# Killed by signal n: exit 128 + n, also in the EXIT event.
rc 137 ./chrono run -- /bin/sh -c 'kill -KILL $$'
set +e
out=$(./chrono run --filter EXIT -- /bin/sh -c 'kill -TERM $$')
code=$?
set -e
test "$code" -eq 143
printf '%s\n' "$out" | grep -q ' kind=EXIT .* code=143 '

# SIGINT and SIGQUIT reach chrono while it waits: it keeps waiting and reports.
set +e
out=$(./chrono run --summary -- /bin/sh -c 'kill -INT $PPID; kill -QUIT $PPID; exit 5')
code=$?
set -e
test "$code" -eq 5
printf '%s\n' "$out" | grep -q '^summary events=3 dropped=0 exit=5 '
# ...but the child gets the inherited action back: 130 normally, 0 when this
# script itself runs with SIGINT ignored (e.g. a background job).
set +e
/bin/sh -c 'kill -INT $$' 2>/dev/null
plain=$?
set -e
rc "$plain" ./chrono run -- /bin/sh -c 'kill -INT $$'
fi

# Long argument lists reach the child unchanged (5000 args, ~80 KB with
# pointers: under ARG_MAX on Linux, macOS and the BSDs).
args=5000
if $windows; then
    args=3000 # ~24 KB: a Windows command line holds 32767 characters
    skip "5000 arguments (over the command line limit); 3000 instead"
fi
n=$(./chrono run -- /bin/sh -c 'echo $#' sh \
    $(awk -v n="$args" 'BEGIN { for (i = 0; i < n; i++) print "arg" i }') |
    head -n 1)
test "$n" -eq "$args"

# Output that cannot be written is an error, not a silent success.
# (Not through rc: its own >/dev/null would replace the redirection.)
set +e
./chrono run --summary -- true >&- 2>/dev/null
code=$?
set -e
test "$code" -eq 1
if $windows; then
    skip "/dev/full (an MSYS2 device, not a Windows one)"
elif test -w /dev/full; then # Linux, FreeBSD: every write fails with ENOSPC
    set +e
    ./chrono run -- true >/dev/full 2>/dev/null
    code=$?
    set -e
    test "$code" -eq 1
fi
