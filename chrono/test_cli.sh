#!/bin/sh
set -eu

tmpwal=$(mktemp "${TMPDIR:-/tmp}/chrono-cli-wal.XXXXXX")
cleanup() {
    rm -f "$tmpwal"
}
trap cleanup EXIT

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

if ./chrono run --filter BAD -- /bin/true 2>/dev/null; then
    exit 1
else
    test "$?" -eq 2
fi

out=$(./chrono run --wal "$tmpwal" -- /bin/sh -c 'exit 0')
printf '%s\n' "$out" | grep -q 'kind=RESOURCE'
test -s "$tmpwal"
if ./chrono run --wal /nonexistent-dir/chrono.wal -- /bin/true 2>/dev/null; then
    exit 1
else
    test "$?" -eq 1
fi
