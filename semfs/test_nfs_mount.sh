#!/bin/sh
# Manual kernel mount check through semfsd's NFSv3 server and the OS's own
# NFS client (macOS mount_nfs, Linux mount -t nfs, FreeBSD, OpenBSD and
# NetBSD mount_nfs).
# Two synced nodes, each mounted; a write on one must show on the other.
# Not part of `make test`: mounting depends on host setup (Linux and the BSDs
# need root; OpenBSD and NetBSD also port 111). Changes no system config.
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
tmp=$(mktemp -d "${TMPDIR:-/tmp}/semfs-nfs.XXXXXX")
a=$tmp/a
b=$tmp/b
mkdir "$a" "$b"
pid_a=
pid_b=
cleanup() {
    set +e
    umount "$a" 2>/dev/null
    umount "$b" 2>/dev/null
    test -n "$pid_a" && kill "$pid_a" && wait "$pid_a"
    test -n "$pid_b" && kill "$pid_b" && wait "$pid_b"
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

# Unused local ports (TCP for NFS, UDP for sync): any high number is fine,
# derived from the PID so parallel runs do not collide.
base=$((20000 + $$ % 20000))
nfs_a=$base
nfs_b=$((base + 1))
sync_a=$((base + 2))
sync_b=$((base + 3))
case $(uname) in
# These clients ask the portmapper on port 111 for the MOUNT port, so node A
# serves there. B is mounted with A's MOUNT reply and port=: every node gives
# the same handle for a path, so A's root handle is valid on B.
OpenBSD|NetBSD) nfs_a=111 ;;
esac
dd if=/dev/urandom of="$tmp/key" bs=32 count=1 2>/dev/null # OpenBSD head has no -c
chmod 600 "$tmp/key"

# Node A has history; node B starts empty and catches up from A.
../chrono/chrono run --wal "$tmp/wal.a" -- /bin/sh -c 'exit 0' >/dev/null
./semfsd --wal "$tmp/wal.a" --socket "$tmp/a.sock" --nfs-port "$nfs_a" \
    --sync-port "$sync_a" --sync-session 1 --sync-key "$tmp/key" \
    --sync-peer "127.0.0.1:$sync_b" --sync-peer-session 2 &
pid_a=$!
./semfsd --wal "$tmp/wal.b" --socket "$tmp/b.sock" --nfs-port "$nfs_b" \
    --sync-port "$sync_b" --sync-session 2 --sync-key "$tmp/key" \
    --sync-peer "127.0.0.1:$sync_a" --sync-peer-session 1 &
pid_b=$!

# NetBSD mount_nfs stores the port option in host byte order where the kernel
# reads network byte order (getnfsargs.c lacks htons), so hand it the swapped
# value; its kernel then connects to the port semfsd listens on.
swap_port() { # port
    echo $(((( $1 & 255 ) << 8) | ( ($1 >> 8) & 255 )))
}
mount_node() { # port dir
    tries=0
    until
        case $(uname) in
        Darwin) mount_nfs -o vers=3,tcp,port="$1",mountport="$1",locallocks,actimeo=0 \
                    127.0.0.1:/ "$2" ;;
        Linux) mount -t nfs -o vers=3,proto=tcp,port="$1",mountport="$1",mountproto=tcp,mountvers=3,nolock,actimeo=0 \
                    127.0.0.1:/ "$2" ;;
        FreeBSD) mount_nfs -o nfsv3,tcp,port="$1",mountport="$1",nolockd,actimeo=0 \
                    127.0.0.1:/ "$2" ;;
        OpenBSD) mount_nfs -3 -T -o port="$1",noac 127.0.0.1:/ "$2" ;;
        NetBSD) mount_nfs -3 -T -o port="$(swap_port "$1")",noac \
                    127.0.0.1:/ "$2" ;;
        *) echo "no mount command for $(uname)" >&2; exit 1 ;;
        esac
    do
        tries=$((tries + 1))
        test "$tries" -lt 20 || { echo "mount on port $1 failed" >&2; exit 1; }
        sleep 0.2
    done
}
mount_node "$nfs_a" "$a"
mount_node "$nfs_b" "$b"

# The same checks as test_fuse_mount.sh, on node A.
test "$(ls "$a/chrono" | wc -l | tr -d ' ')" -eq 1
file=$(find "$a/chrono" -type f | head -n 1)
grep -q "kind=START" "$file"
test "$(wc -l < "$file" | tr -d ' ')" -eq 3
printf 'hello' > "$file"
printf ' world' >> "$file"
test "$(cat "$file")" = "hello world"
printf 'X' | dd of="$file" bs=1 seek=1 conv=notrunc 2>/dev/null
test "$(cat "$file")" = "hXllo world"
: > "$file"
test ! -s "$file"
mkdir "$a/notes"
echo draft > "$a/notes/a.txt"
mv "$a/notes/a.txt" "$a/notes/b.txt"
test "$(cat "$a/notes/b.txt")" = "draft"
test ! -e "$a/notes/a.txt"
# A non-empty directory moves by copy and delete (the server says EXDEV).
mv "$a/notes" "$a/moved"
test "$(cat "$a/moved/b.txt")" = "draft"
test ! -e "$a/notes"
if rmdir "$a/moved" 2>/dev/null; then echo "rmdir of non-empty dir succeeded" >&2; exit 1; fi
rm "$a/moved/b.txt"
rmdir "$a/moved"
test ! -e "$a/moved"

# Written through A's mount, read through B's. OpenBSD's NFS client only
# sends COMMIT on fsync/sync, not close; UNSTABLE data stays in the server's
# session until then, so sync both mounts to reach the commit point.
echo "from node a" > "$a/synced.txt"
sync
tries=0
until test "$(cat "$b/synced.txt" 2>/dev/null)" = "from node a"; do
    tries=$((tries + 1))
    test "$tries" -lt 100 || { echo "write did not reach node b" >&2; exit 1; }
    sleep 0.1
done
# And back: B's change shows on A.
echo "from node b" >> "$b/synced.txt"
sync
tries=0
until test "$(cat "$a/synced.txt" 2>/dev/null)" = "from node a
from node b"; do
    tries=$((tries + 1))
    test "$tries" -lt 100 || { echo "write did not reach node a" >&2; exit 1; }
    sleep 0.1
done
check_5g "$a"
tries=0
until test -f "$b/five" &&
      test "$(size_of "$b/five")" -eq $((5120 * 1048576)); do
    tries=$((tries + 1))
    test "$tries" -lt 100 || { echo "5 GiB file on A did not reach B" >&2; exit 1; }
    sleep 0.1
done
echo "nfs mount test passed"
