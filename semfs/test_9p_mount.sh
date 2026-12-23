#!/bin/sh
# Manual Linux v9fs mount of semfsd's socket; needs sudo for mount(8).
# Not part of `make test`. The kernel loads the 9p modules on first mount.
set -eu
cd "$(dirname "$0")"
. ./mount_lib.sh

make semfsd chrono >/dev/null
tmp=$(mktemp -d "${TMPDIR:-/tmp}/semfs-9p.XXXXXX")
mnt=$tmp/mnt
mkdir "$mnt"
pid=
cleanup() {
    set +e
    sudo umount "$mnt" 2>/dev/null
    test -n "$pid" && kill "$pid" && wait "$pid"
    rm -rf "$tmp"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

../chrono/chrono run --wal "$tmp/wal" -- /bin/sh -c 'exit 0' >/dev/null
./semfsd --wal "$tmp/wal" --socket "$tmp/sock" &
pid=$!
tries=0
until test -S "$tmp/sock"; do
    tries=$((tries + 1))
    test "$tries" -lt 50 || { echo "socket did not appear" >&2; exit 1; }
    sleep 0.1
done
# Plain 9P2000 has no numeric ids: map every file to the caller.
sudo mount -t 9p -o "trans=unix,version=9p2000,dfltuid=$(id -u),dfltgid=$(id -g)" \
    "$tmp/sock" "$mnt"

test "$(ls "$mnt/chrono" | wc -l | tr -d ' ')" -eq 1
file=$(find "$mnt/chrono" -type f | head -n 1)
grep -q "kind=START" "$file"
test "$(wc -l < "$file" | tr -d ' ')" -eq 3
printf 'hello' > "$file"
printf ' world' >> "$file"
test "$(cat "$file")" = "hello world"
printf 'X' | dd of="$file" bs=1 seek=1 conv=notrunc 2>/dev/null
test "$(cat "$file")" = "hXllo world"
: > "$file"
test ! -s "$file"
mkdir "$mnt/notes"
echo draft > "$mnt/notes/a.txt"
mv "$mnt/notes/a.txt" "$mnt/notes/b.txt"
test "$(cat "$mnt/notes/b.txt")" = "draft"
test ! -e "$mnt/notes/a.txt"
if rmdir "$mnt/notes" 2>/dev/null; then echo "rmdir of non-empty dir succeeded" >&2; exit 1; fi
rm "$mnt/notes/b.txt"
rmdir "$mnt/notes"
test ! -e "$mnt/notes"
# Linux v9fs fsync sends the sync Twstat (commit and flush).
dd if=/dev/zero of="$mnt/fsynced" bs=1 count=1 conv=fsync 2>/dev/null
test "$(wc -c < "$mnt/fsynced" | tr -d ' ')" -eq 1
check_5g "$mnt"
echo "9p mount test passed"
