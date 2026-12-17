#!/bin/sh
# Manual kernel mount check; needs FUSE (macFUSE on macOS, fuse3 on Linux/FreeBSD).
# Not part of `make test`: mounting depends on host setup. Changes no system config.
set -eu
cd "$(dirname "$0")"
make semfs_fuse chrono >/dev/null
tmp=$(mktemp -d "${TMPDIR:-/tmp}/semfs-fuse.XXXXXX")
mnt=$tmp/mnt
mkdir "$mnt"
pid=
cleanup() {
    set +e
    # Unconditional: mount(8) may print a resolved path (/private/tmp on macOS).
    fusermount3 -u "$mnt" 2>/dev/null || umount "$mnt" 2>/dev/null
    test -n "$pid" && wait "$pid"
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

../chrono/chrono run --wal "$tmp/wal" -- /bin/sh -c 'exit 0' >/dev/null
./semfs_fuse --wal "$tmp/wal" "$mnt" -f &
pid=$!
tries=0
until ls "$mnt/chrono" >/dev/null 2>&1; do
    tries=$((tries + 1))
    test "$tries" -lt 50 || { echo "mount did not appear" >&2; exit 1; }
    sleep 0.1
done

# One file per run, one line per event (START, EXIT, RESOURCE).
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
mv "$mnt/notes" "$mnt/moved"
test "$(cat "$mnt/moved/b.txt")" = "draft"
if rmdir "$mnt/moved" 2>/dev/null; then echo "rmdir of non-empty dir succeeded" >&2; exit 1; fi
rm "$mnt/moved/b.txt"
rmdir "$mnt/moved"
test ! -e "$mnt/moved"
echo "fuse mount test passed"
