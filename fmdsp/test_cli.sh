#!/bin/sh
set -eu

tmp1=$(mktemp "${TMPDIR:-/tmp}/fmdsp-cli.XXXXXX")
tmp2=$(mktemp "${TMPDIR:-/tmp}/fmdsp-cli.XXXXXX")
cleanup() {
    rm -f "$tmp1" "$tmp2"
}
trap cleanup EXIT

./fmdsp_cli --frames 64 --rate 48000 --freq 440 \
    --attack 8 --release 8 --release-at 32 --out "$tmp1"
./fmdsp_cli --frames 64 --rate 48000 --freq 440 \
    --attack 8 --release 8 --release-at 32 --out "$tmp2"
test "$(wc -c < "$tmp1")" -eq 128
cmp "$tmp1" "$tmp2"

tail_bytes=$(dd if="$tmp1" bs=1 skip=80 count=48 2>/dev/null | od -An -v -t u1 | tr -d ' \n')
test "${#tail_bytes}" -eq 48 # 48 bytes read, each printed as "0"
test "${tail_bytes#*[!0]}" = "$tail_bytes"

size=$(./fmdsp_cli --frames 16 --rate 8000 --freq 220 | wc -c | tr -d ' ')
test "$size" -eq 32

./fmdsp_cli --frames 4 --freq 65535 >/dev/null
if ./fmdsp_cli --frames 4 --freq 65536 >/dev/null 2>&1; then
    exit 1
fi
if ./fmdsp_cli --frames 0 2>/dev/null; then
    exit 1
else
    test "$?" -eq 2
fi
if ./fmdsp_cli --frames 8 --op 9:65536:1000 2>/dev/null; then
    exit 1
else
    test "$?" -eq 2
fi
