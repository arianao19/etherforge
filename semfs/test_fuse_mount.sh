#!/bin/sh
# Manual kernel mount check; needs FUSE (macFUSE on macOS, fuse3 on Linux/FreeBSD,
# base libfuse on OpenBSD, base librefuse on NetBSD).
# Not part of `make test`: mounting depends on host setup. Changes no system config.
# Two semfsd nodes sync over localhost; A and B are each mounted through
# their 9P socket. A write on A's mount must show up on B's.
# Usage: sh test_fuse_mount.sh   (PORT_A/PORT_B pick other UDP/TCP ports;
# CACHE=SECONDS passes --cache-timeout to semfs_fuse)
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
    ./semfs_fuse --socket "$tmp/$1.sock" ${CACHE:+--cache-timeout "$CACHE"} \
        "$tmp/$1" -f &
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
# rename(2) itself, so a failure is not hidden by mv's copy fallback.
rename() { perl -e 'rename($ARGV[0], $ARGV[1]) or die "rename: $!\n"' "$1" "$2"; }
echo old > "$mnt/notes/c.txt"
rename "$mnt/notes/b.txt" "$mnt/notes/c.txt" # onto an existing file
test "$(cat "$mnt/notes/c.txt")" = "draft"
test ! -e "$mnt/notes/b.txt"
mkdir "$mnt/other"
rename "$mnt/notes/c.txt" "$mnt/other/c.txt" # across directories
test "$(cat "$mnt/other/c.txt")" = "draft"
test ! -e "$mnt/notes/c.txt"
mv "$mnt/other/c.txt" "$mnt/notes/c.txt"
rmdir "$mnt/other"
# A non-empty folder cannot move in one step (EXDEV): mv copies and deletes.
# NetBSD's perfused returns ENOSYS for pathconf ACL queries, so mv's cp -p
# fallback fails there; copy and delete here (what mv does).
if test "$(uname)" = NetBSD; then
    mkdir "$mnt/moved"
    cp -R "$mnt/notes/." "$mnt/moved/"
    rm -rf "$mnt/notes"
else
    mv "$mnt/notes" "$mnt/moved"
fi
test "$(cat "$mnt/moved/c.txt")" = "draft"
test ! -e "$mnt/notes"
if rmdir "$mnt/moved" 2>/dev/null; then echo "rmdir of non-empty dir succeeded" >&2; exit 1; fi
rm "$mnt/moved/c.txt"
rmdir "$mnt/moved"
test ! -e "$mnt/moved"

# Written through A's mount, read through B's.
on_b() { # path text
    tries=0
    until test "$(cat "$tmp/b/$1" 2>/dev/null)" = "$2"; do
        tries=$((tries + 1))
        test "$tries" -lt 100 || { echo "$1 on A did not reach B" >&2; exit 1; }
        sleep 0.1
    done
}
mkdir "$mnt/shared"
echo "from a" > "$mnt/shared/note"
on_b shared/note "from a"
# Editor-style save: write a temporary file, rename it over the original.
printf 'saved\n' > "$mnt/shared/.note.tmp"
rename "$mnt/shared/.note.tmp" "$mnt/shared/note"
test "$(cat "$mnt/shared/note")" = saved
test ! -e "$mnt/shared/.note.tmp"
on_b shared/note saved
tries=0 # the delete of the old name is the rename's last record
while test -e "$tmp/b/shared/.note.tmp"; do
    tries=$((tries + 1))
    test "$tries" -lt 100 || { echo "rename on A left both names on B" >&2; exit 1; }
    sleep 0.1
done
check_5g "$mnt"
tries=0
until test -f "$tmp/b/five" &&
      test "$(size_of "$tmp/b/five")" -eq $((5120 * 1048576)); do
    tries=$((tries + 1))
    test "$tries" -lt 100 || { echo "5 GiB file on A did not reach B" >&2; exit 1; }
    sleep 0.1
done
echo "fuse mount test passed"
