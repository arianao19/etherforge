#!/bin/sh
# Mount test for native Windows in an MSYS2 shell; CI runs both methods.
# winfsp: semfs_fuse (WinFsp installed) mounts semfsd's socket on a folder.
# nfs: the Windows Client for NFS mounts semfsd --nfs-port 111 on Z:.
# Each change made through the mount is read back over 9P. Then (winfsp)
# semfs_fuse is killed with a file open and mounted again: what was written
# before the kill is there.
# Usage: [MOUNT=winfsp|nfs] sh test_win_mount.sh   (BENCH=1 then prints timings)
# CACHE=SECONDS passes --cache-timeout to semfs_fuse.
set -eu
cd "$(dirname "$0")"
method=${MOUNT:-winfsp}
case $method in
winfsp) make semfsd semfs_fuse bench_mount >/dev/null ;;
nfs) make semfsd bench_mount >/dev/null ;;
*) echo "MOUNT must be winfsp or nfs" >&2; exit 2 ;;
esac
tmp=$(mktemp -d "${TMPDIR:-/tmp}/semfs-win.XXXXXX")
mnt=$tmp/mnt # WinFsp creates the folder: it must not exist
test "$method" = nfs && mnt=/z
sock=$tmp/sock
pid= fuse= nfs=
nfs_cmd() { MSYS2_ARG_CONV_EXCL='*' "/c/Windows/System32/$@"; }
cleanup() {
    set +e
    test -n "$fuse" && kill "$fuse" 2>/dev/null && wait "$fuse"
    test -n "$nfs" && nfs_cmd umount.exe -f Z: >/dev/null
    test -n "$pid" && kill "$pid" 2>/dev/null && wait "$pid"
    rm -rf "$tmp"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

wait_for() { # message command...
    message=$1
    shift
    n=0
    until "$@" >/dev/null 2>&1; do
        n=$((n + 1))
        test "$n" -lt 100 || { echo "$message" >&2; cat "$tmp"/*.log >&2; exit 1; }
        sleep 0.1
    done
}
mount_it() {
    if test "$method" = nfs; then
        nfs_cmd mount.exe -o anon,nolock,mtype=hard '\\127.0.0.1\!' Z: >/dev/null
        nfs=1
        return
    fi
    ./semfs_fuse --socket "$sock" ${CACHE:+--cache-timeout "$CACHE"} \
        "$(cygpath -w "$mnt")" 2>>"$tmp/fuse.log" &
    fuse=$!
    wait_for "mount did not appear" test -d "$mnt"
}
# 9P paths start with / : keep MSYS2 from turning them into Windows paths.
p9tool() { MSYS2_ARG_CONV_EXCL='*' ./bench_mount "$1" "$(cygpath -w "$sock")" "$2"; }
p9() { p9tool --cat "$1"; }
is() { # path content: as read over 9P
    got=$(p9 "$1") || { echo "9P read of $1 failed" >&2; exit 1; }
    test "$got" = "$2" || { echo "9P $1: '$got', want '$2'" >&2; exit 1; }
}
listed() { # path: in its directory's 9P listing
    parent=${1%/*}
    p9tool --ls "${parent:-/}" | grep -qx "${1##*/}/\{0,1\}"
}
gone() {
    if listed "$1"; then echo "9P $1 still exists" >&2; exit 1; fi
}

nfs_port=
test "$method" = nfs && nfs_port="--nfs-port 111" # the client asks portmap on 111
./semfsd --wal "$tmp/wal" --socket "$sock" $nfs_port 2>>"$tmp/semfsd.log" &
pid=$!
wait_for "semfsd did not start" test -e "$sock"
mount_it

f=$mnt/a.txt
printf 'hello' > "$f"
is /a.txt hello
printf ' world' >> "$f"
is /a.txt 'hello world'
printf 'X' | dd of="$f" bs=1 seek=1 conv=notrunc 2>/dev/null
is /a.txt 'hXllo world'
test "$(cat "$f")" = 'hXllo world'
truncate -s 5 "$f"
is /a.txt hXllo
truncate -s 8 "$f"
test "$(wc -c < "$f" | tr -d ' ')" -eq 8
test "$(p9 /a.txt | od -An -c | tr -d ' \n')" = 'hXllo\0\0\0'
: > "$f"
is /a.txt ''

mkdir "$mnt/d"
echo one > "$mnt/d/x"
echo two > "$mnt/d/y"
test "$(ls "$mnt/d" | tr '\n' ' ')" = 'x y '
test "$(p9tool --ls /d | tr '\n' ' ')" = 'x y '
mv "$mnt/d/x" "$mnt/d/z"
is /d/z one
gone /d/x
mv -f "$mnt/d/y" "$mnt/d/z" # over an existing file
is /d/z two
gone /d/y
mkdir "$mnt/e"
mv "$mnt/d/z" "$mnt/e/z" # across directories
is /e/z two
gone /d/z
rm "$mnt/e/z"
gone /e/z
rmdir "$mnt/e"
gone /e
mkdir "$mnt/n"
echo k > "$mnt/n/k"
if rmdir "$mnt/n" 2>/dev/null; then echo "rmdir of non-empty dir succeeded" >&2; exit 1; fi
if test "$method" = nfs; then
    # The client reports the EXDEV of a non-empty folder as an I/O error, so
    # mv does not copy; nothing moves.
    if mv "$mnt/n" "$mnt/n2" 2>/dev/null; then echo "mv of non-empty dir succeeded" >&2; exit 1; fi
    is /n/k k
else
    mv "$mnt/n" "$mnt/n2" # EXDEV: mv copies and deletes
    is /n2/k k
    gone /n
fi
if test "$method" = nfs; then
    echo "nfs mount test passed"
else
    # Names are case-sensitive, as on POSIX.
    echo lower > "$mnt/case"
    test ! -e "$mnt/CASE"

    # Killed with a file open. Writes are synchronous (no cache), so everything
    # written before the kill is in semfsd.
    printf 'closed\n' > "$mnt/kept"
    exec 3>"$mnt/open"
    printf 'partial' >&3
    kill -KILL "$fuse"
    wait "$fuse" || true
    fuse=
    exec 3>&-
    is /kept closed
    is /open partial
    wait_for "mount point left after the kill" test ! -e "$mnt"
    mount_it
    test "$(cat "$mnt/kept")" = closed
    test "$(cat "$mnt/open")" = partial
    test "$(cat "$mnt/n2/k")" = k
    echo "winfsp mount test passed"
fi

test -n "${BENCH:-}" || exit 0
mkdir "$mnt/bench" "$tmp/ntfs"
./bench_mount "$mnt/bench" > "$tmp/b.mount"
./bench_mount "$tmp/ntfs" > "$tmp/b.ntfs"
./bench_mount --p9 "$sock" > "$tmp/b.p9"
echo "one run on one CI runner, noisy; ms:"
printf '%-34s %10s %10s %10s\n' operation NTFS 9P "$method${CACHE:+ cache $CACHE}"
paste "$tmp/b.ntfs" "$tmp/b.p9" "$tmp/b.mount" |
    awk -F '\t' '{ printf "%-34s %10s %10s %10s\n", $1, $2, $4, $6 }'
