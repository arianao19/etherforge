#!/bin/sh
# Manual Linux v9fs mount of semfsd's socket; needs sudo for mount(8).
# Not part of `make test`. The kernel loads the 9p modules on first mount.
set -eu
cd "$(dirname "$0")"
size_of() { # path
    case $(uname) in
    Darwin|FreeBSD|OpenBSD|NetBSD) stat -f %z "$1" ;;
    *) stat -c %s "$1" ;;
    esac
}

# A 5 GiB sparse file: the logical size crosses 32 bits, the written blocks
# near the start and past 4 GiB are copied and compared (a dense copy would
# move 5 GiB through the mount).
check_5g() { # dir
    block=1048576
    blocks=5120
    mid=4096
    src=$1/five
    dst=$1/five.copy
    dd if=/dev/zero of="$src" bs=$block count=0 seek=$blocks 2>/dev/null
    printf 'head' | dd of="$src" bs=1 conv=notrunc 2>/dev/null
    printf 'middle-data' | dd of="$src" bs=$block seek=$mid conv=notrunc 2>/dev/null
    dd if="$src" of="$tmp/five.head" bs=1 count=4 2>/dev/null
    dd if="$src" of="$tmp/five.mid" bs=$block skip=$mid count=1 2>/dev/null
    dd if=/dev/zero of="$dst" bs=$block count=0 seek=$blocks 2>/dev/null
    dd if="$tmp/five.head" of="$dst" bs=1 conv=notrunc 2>/dev/null
    dd if="$tmp/five.mid" of="$dst" bs=$block seek=$mid conv=notrunc 2>/dev/null
    test "$(size_of "$dst")" -eq $((blocks * block))
    dd if="$dst" of="$tmp/five.copy.head" bs=1 count=4 2>/dev/null
    dd if="$dst" of="$tmp/five.copy.mid" bs=$block skip=$mid count=1 2>/dev/null
    cmp "$tmp/five.head" "$tmp/five.copy.head"
    cmp "$tmp/five.mid" "$tmp/five.copy.mid"
}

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
trap cleanup EXIT INT TERM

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
