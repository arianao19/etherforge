#!/bin/sh
# Manual kernel mount check; needs FUSE (macFUSE on macOS, fuse3 on Linux/FreeBSD).
# Not part of `make test`: mounting depends on host setup. Changes no system config.
# Two semfsd nodes sync over localhost; A and B are each mounted through
# their 9P socket. A write on A's mount must show up on B's.
# Usage: sh test_fuse_mount.sh   (PORT_A/PORT_B pick other UDP/TCP ports)
set -eu
cd "$(dirname "$0")"
make semfsd semfs_fuse chrono >/dev/null
tmp=$(mktemp -d "${TMPDIR:-/tmp}/semfs-fuse.XXXXXX")
port_a=${PORT_A:-$((20000 + $$ % 20000))}
port_b=${PORT_B:-$((port_a + 1))}
mkdir "$tmp/a" "$tmp/b"
pids= mounts=
cleanup() {
    set +e
    # Unconditional: mount(8) may print a resolved path (/private/tmp on macOS).
    for m in $mounts; do
        fusermount3 -u "$m" 2>/dev/null || umount "$m" 2>/dev/null
    done
    for p in $pids; do kill "$p" 2>/dev/null; wait "$p"; done
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

node() { # name port peer_port session peer_session
    ./semfsd --wal "$tmp/$1.wal" --socket "$tmp/$1.sock" \
        --sync-port "$2" --sync-session "$4" \
        --sync-peer "127.0.0.1:$3" --sync-peer-session "$5" \
        2>>"$tmp/$1.log" &
    pids="$pids $!"
    n=0
    until test -S "$tmp/$1.sock"; do
        n=$((n + 1))
        test "$n" -lt 50 || { cat "$tmp/$1.log" >&2; exit 1; }
        sleep 0.1
    done
    ./semfs_fuse --socket "$tmp/$1.sock" "$tmp/$1" -f &
    pids="$pids $!"
    mounts="$mounts $tmp/$1"
}

../chrono/chrono run --wal "$tmp/a.wal" -- /bin/sh -c 'exit 0' >/dev/null
node a "$port_a" "$port_b" 1 2
node b "$port_b" "$port_a" 2 1
mnt=$tmp/a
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
# Not expressible in 9P2000 (EXDEV): mv falls back to copy and delete.
echo old > "$mnt/notes/c.txt"
mv "$mnt/notes/b.txt" "$mnt/notes/c.txt"
test "$(cat "$mnt/notes/c.txt")" = "draft"
mv "$mnt/notes" "$mnt/moved"
test "$(cat "$mnt/moved/c.txt")" = "draft"
if rmdir "$mnt/moved" 2>/dev/null; then echo "rmdir of non-empty dir succeeded" >&2; exit 1; fi
rm "$mnt/moved/c.txt"
rmdir "$mnt/moved"
test ! -e "$mnt/moved"

# Written through A's mount, read through B's.
mkdir "$mnt/shared"
echo "from a" > "$mnt/shared/note"
tries=0
until test "$(cat "$tmp/b/shared/note" 2>/dev/null)" = "from a"; do
    tries=$((tries + 1))
    test "$tries" -lt 100 || { echo "write on A did not reach B" >&2; exit 1; }
    sleep 0.1
done
echo "fuse mount test passed"
