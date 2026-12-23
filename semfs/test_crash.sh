#!/bin/sh
# Crash test on a real mount. A writer works through a Linux v9fs mount or a
# semfs_fuse mount of semfsd's socket while semfsd is SIGKILLed at random
# moments. After each restart the tree must match a reference built on a
# local disk from the operations that returned success. Only the operation in
# flight at the kill may be missing or done. A write committed at close/fsync
# is the old or the new whole version, never a prefix; a new file may be left
# empty because its create is a committed namespace record. A rename is
# atomic: either the old or the new names, never both. The NFS client can
# commit part of a write, so that mount still allows a prefix.
# v9fs needs sudo for mount(8); the FUSE mount stays up across restarts and
# reconnects. winfsp is semfs_fuse on native Windows (MSYS2 shell, WinFsp).
# Not part of `make test`.
# Usage: [MOUNT=v9fs|fuse|nfs|winfsp] sh test_crash.sh [CYCLES] [SEED]
# MOUNT defaults to v9fs on Linux, winfsp on Windows, fuse elsewhere.
# Every acknowledged close logs the SHA-256 of its target in $tmp/hashes.
# CACHE=SECONDS passes --cache-timeout to semfs_fuse (fuse, winfsp).
set -eu
cd "$(dirname "$0")"
cycles=${1:-30}
seed=${2:-1}
case $(uname -s) in
Linux) method=${MOUNT:-v9fs} ;;
MINGW* | MSYS*) method=${MOUNT:-winfsp} ;;
*) method=${MOUNT:-fuse} ;;
esac
case $method in
v9fs | nfs) make semfsd >/dev/null ;;
fuse | winfsp) make semfsd semfs_fuse >/dev/null ;;
*) echo "MOUNT must be v9fs, fuse, nfs or winfsp" >&2; exit 2 ;;
esac
tmp=$(mktemp -d "${TMPDIR:-/tmp}/semfs-crash.XXXXXX")
mnt=$tmp/mnt ref=$tmp/ref
mkdir "$ref"
mnt_arg=$mnt
if test "$method" = winfsp; then
    mnt_arg=$(cygpath -w "$mnt") # WinFsp creates the folder
else
    mkdir "$mnt"
fi
nfs_port=$((20000 + $$ % 20000))
nfs_mount_port=$nfs_port
case $(uname -s) in
OpenBSD | NetBSD) # their mount_nfs asks port 111 for MOUNT: serve both there
    nfs_port=111
    nfs_mount_port=111 ;;
esac
# NetBSD stores the NFS port in host byte order; the kernel reads network order.
test "$(uname -s)" != NetBSD || nfs_mount_port=$(((111 & 255) << 8 | 111 >> 8))
pid= writer= keep= fuse= late=
# OpenBSD's NFS client retries a dead TCP server for ever, even in umount -f:
# the killed writer and the mount only go once semfsd answers again.
test "$method$(uname -s)" != nfsOpenBSD || late=1
unmount_nfs() {
    case $(uname -s) in
    Darwin | FreeBSD | OpenBSD | NetBSD)
        umount -f "$mnt" 2>/dev/null || sudo umount -f "$mnt" 2>/dev/null || true ;;
    *) sudo umount -l "$mnt" 2>/dev/null || umount -l "$mnt" 2>/dev/null || true ;;
    esac
}
cleanup() {
    set +e
    test "$method" = nfs && unmount_nfs
    test -n "$writer" && kill "$writer" 2>/dev/null
    if test -n "$fuse" && test "$method" = winfsp; then
        kill "$fuse" 2>/dev/null
        wait "$fuse"
    elif test -n "$fuse"; then
        fusermount3 -u "$mnt" 2>/dev/null || umount "$mnt" 2>/dev/null
        wait "$fuse"
    fi
    test "$method" = v9fs && sudo umount -l "$mnt" 2>/dev/null
    test -n "$pid" && kill "$pid" 2>/dev/null && wait "$pid"
    if test -n "$keep"; then echo "kept $tmp" >&2; else rm -rf "$tmp"; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM

do_mount_nfs() {
    tries=0
    until
        case $(uname -s) in
        Darwin) mount_nfs -o vers=3,tcp,soft,timeo=2,retrans=1,port="$nfs_port",mountport="$nfs_port",locallocks,actimeo=0 127.0.0.1:/ "$mnt" ;;
        Linux) mount -t nfs -o vers=3,proto=tcp,soft,timeo=2,retrans=1,port="$nfs_port",mountport="$nfs_port",mountproto=tcp,mountvers=3,nolock,actimeo=0 127.0.0.1:/ "$mnt" ;;
        FreeBSD) mount_nfs -o nfsv3,tcp,soft,timeo=2,retrans=1,port="$nfs_port",mountport="$nfs_port",nolockd,actimeo=0 127.0.0.1:/ "$mnt" ;;
        OpenBSD) mount_nfs -3 -T -s -t 200 -x 1 -o port="$nfs_port",noac 127.0.0.1:/ "$mnt" ;;
        NetBSD) mount_nfs -3 -T -s -t 2 -x 1 -o port="$nfs_mount_port",noac 127.0.0.1:/ "$mnt" ;;
        esac
    do
        tries=$((tries + 1))
        test "$tries" -lt 50 || { echo "nfs mount failed" >&2; exit 1; }
        sleep 0.1
    done
}

drop_mount() { # after the kill: the writer ends, the next start mounts anew
    test -z "$writer" || wait "$writer" 2>/dev/null || true
    writer=
    test "$method" = v9fs && sudo umount -l "$mnt"
    test "$method" != nfs || unmount_nfs
}

kill_tree() { # pid: terminate it and all descendants
    for c in $(ps -axo pid=,ppid= 2>/dev/null | awk -v p="$1" '$2 == p { print $1 }'); do
        kill_tree "$c"
    done
    kill -KILL "$1" 2>/dev/null || true
}

start() {
    rm -f "$tmp/sock" # left by the kill; semfsd would replace it anyway
    if test "$method" = nfs; then
        ./semfsd --wal "$tmp/wal" --socket "$tmp/sock" --nfs-port "$nfs_port" 2>>"$tmp/semfsd.log" &
    else
        ./semfsd --wal "$tmp/wal" --socket "$tmp/sock" 2>>"$tmp/semfsd.log" &
    fi
    pid=$!
    n=0
    # MSYS2 does not see a Windows AF_UNIX socket as one.
    until test -S "$tmp/sock" || { test "$method" = winfsp && test -e "$tmp/sock"; }; do
        n=$((n + 1))
        test "$n" -lt 200 || { cat "$tmp/semfsd.log" >&2; exit 1; }
        sleep 0.05
    done
    if test "$method" = v9fs; then
        sudo mount -t 9p -o "trans=unix,version=9p2000,dfltuid=$(id -u),dfltgid=$(id -g)" \
            "$tmp/sock" "$mnt"
    elif test "$method" = nfs; then
        test -z "$late" || drop_mount
        do_mount_nfs
    elif test -z "$fuse"; then
        ./semfs_fuse --socket "$tmp/sock" ${CACHE:+--cache-timeout "$CACHE"} \
            "$mnt_arg" -f 2>>"$tmp/fuse.log" &
        fuse=$!
        n=0
        until if test "$method" = winfsp; then test -d "$mnt"
              else mount | grep -F "${tmp##*/}/mnt" | grep -q fuse; fi; do
            n=$((n + 1))
            test "$n" -lt 200 || { cat "$tmp/fuse.log" >&2; exit 1; }
            sleep 0.05
        done
    fi
}

# Deterministic file content of 0 to 12 KB for operation $1.
content() {
    awk -v i="$1" 'BEGIN { n = (i * 7919) % 12000
        for (k = 0; k + 10 <= n; k += 10) printf "%09d\n", i * 100000 + k }'
}

# The path operation $1 changes.
target() {
    case $(($1 % 10)) in
    0) echo "d$(($1 % 7))/f$1" ;;
    6) echo journal ;;
    7) echo "d$((($1 - 7) % 7))/f$(($1 - 7))" ;;
    8 | 9) k=$(($1 - $1 % 10)); echo "d$((k % 7))/g$k" ;;
    *) echo "d$(($1 % 7))/s$(($1 % 50))" ;;
    esac
}

# test -e is also false on a dead mount (EIO): read the directory to tell.
exists() { test -e "$1" || { ls "${1%/*}" >/dev/null && return 1; } || return 2; }

# What programs do to their files: create, rewrite a config file in place,
# append to a journal, overwrite, rename, delete. Operation $1 on tree $2.
op() {
    t=$2/$(target "$1")
    case $(($1 % 10)) in
    6) printf 'entry %d\n' "$1" >> "$t" ;;
    7) exists "$t"; e=$?
       if test $e -eq 0; then content $(($1 + 1)) > "$t"; else test $e -eq 1; fi ;;
    8) s=$2/d$((($1 - 8) % 7))/f$(($1 - 8))
       exists "$s"; e=$?
       if test $e -eq 0; then mv "$s" "$t"; else test $e -eq 1; fi ;;
    9) rm -f "$t" ;;
    *) content "$1" > "$t" ;;
    esac
}

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    elif command -v sha256 >/dev/null 2>&1; then
        sha256 -q "$1"
    else
        openssl dgst -sha256 "$1" | awk '{print $NF}'
    fi
}

# OpenBSD's NFS client commits on fsync, not on close, and can miss a write
# to send again after a server restart: there an operation counts once synced.
settle() {
    test -n "$late" || return 0
    s=$mnt/$(target "$1")
    test ! -f "$s" ||
        perl -MIO::Handle -e 'open(F, "+<", $ARGV[0]) && F->sync or exit 1' "$s"
}

writer() {
    w=$1
    while :; do
        echo "B $w" >> "$tmp/ops"
        # stdout too: bash's printf builtin keeps output a failed write could
        # not deliver and prints it once the redirection is undone.
        if (op "$w" "$mnt" && settle "$w") >/dev/null 2>&1; then
            t=$(target "$w")
            # A read after the acknowledged close can hang on a dead NFS
            # mount; bound it so the writer still exits after a kill. A dead
            # mount has no answer to give, so it is not an absent file.
            ( e=0; exists "$mnt/$t" || e=$?
              case $e in
              0) sha256_file "$mnt/$t" ;;
              1) echo absent ;;
              *) echo deadmount ;;
              esac ) > "$tmp/hsh.$$" 2>/dev/null &
            hp=$!
            n=0
            while kill -0 "$hp" 2>/dev/null && test "$n" -lt 100; do
                sleep 0.05
                n=$((n + 1))
            done
            if kill -0 "$hp" 2>/dev/null; then
                kill -KILL "$hp" 2>/dev/null || true
                wait "$hp" 2>/dev/null || true
                echo unreadable > "$tmp/hsh.$$"
            else
                wait "$hp" 2>/dev/null || true
            fi
            h=$(cat "$tmp/hsh.$$" 2>/dev/null || echo unreadable)
            rm -f "$tmp/hsh.$$"
            # A shell ignores a close(2) error on a redirected command, so a
            # close cut by the kill can look like success; the dead mount
            # tells us the operation was still in flight.
            if test -z "$h" || test "$h" = deadmount; then
                echo "F $w" >> "$tmp/ops"
                return 0
            fi
            echo "H $w $t $h" >> "$tmp/hashes"
            echo "A $w" >> "$tmp/ops"
        else
            echo "F $w" >> "$tmp/ops"
            return 0
        fi
        w=$((w + 1))
    done
}

fail() {
    echo "FAIL cycle $cycle, operation $last ($(target "$last")): $1" >&2
    diff -r "$mnt" "$tmp/post" >&2 || true
    keep=1
    exit 1
}

start
for k in 0 1 2 3 4 5 6; do mkdir "$mnt/d$k" "$ref/d$k"; done
next=1 cycle=0 acked=0 pre=0 post=0 created=0 partial=0 compacted=0 cut=0
for delay in $(awk -v s="$seed" -v n="$cycles" \
        'BEGIN { srand(s); for (c = 0; c < n; c++) printf "%.2f\n", 0.2 + rand() * 2.8 }'); do
    cycle=$((cycle + 1))
    : > "$tmp/ops"
    writer "$next" &
    writer=$!
    sleep "$delay"
    kill -KILL "$pid"
    wait "$pid" 2>/dev/null || true
    pid=
    n=0
    limit=100
    test "$method" = nfs && limit=10
    while kill -0 "$writer" 2>/dev/null; do
        n=$((n + 1))
        if test "$n" -ge "$limit"; then
            if test "$method" = nfs; then
                # The soft NFS client can keep a read or write blocked for
                # seconds on a dead server; its last closed op is in ops.
                kill_tree "$writer"
                break
            fi
            echo "writer hung on the dead mount" >&2
            exit 1
        fi
        sleep 0.1
    done
    test -n "$late" || drop_mount
    cp "$tmp/wal" "$tmp/wal.killed" # as the kill left it, before repair
    # Every third restart compacts the log first; every sixth kills the
    # compaction part way. Either way the checks below must hold.
    if test $((cycle % 3)) -eq 0; then
        ./semfsd --wal "$tmp/wal" --compact >/dev/null 2>>"$tmp/semfsd.log" &
        c=$!
        if test $((cycle % 6)) -eq 0; then
            sleep "0.0$((cycle % 7))"
            kill -KILL "$c" 2>/dev/null || true
        fi
        if wait "$c"; then compacted=$((compacted + 1))
        elif test $((cycle % 6)) -eq 0; then cut=$((cut + 1))
        else fail "compaction refused"; fi
    fi
    start

    last=$(awk '$1 == "B" { b = $2 } END { print b }' "$tmp/ops")
    k=$next
    while test "$k" -lt "$last"; do
        (op "$k" "$ref") || fail "reference op $k failed"
        k=$((k + 1))
    done
    acked=$((acked + last - next))
    rm -rf "$tmp/post"
    cp -R "$ref" "$tmp/post"
    (op "$last" "$tmp/post") || fail "reference op failed"
    if grep -qx "A $last" "$tmp/ops"; then
        acked=$((acked + 1))
        diff -r "$mnt" "$tmp/post" >/dev/null || fail "acknowledged state differs"
        # The logged SHA-256 of the acknowledged close matches the reference.
        want=$(awk -v w="$last" '$1 == "H" && $2 == w { print $3 " " $4 }' "$tmp/hashes" | tail -n 1)
        test -n "$want" || fail "no hash logged for acknowledged close $last"
        wt=${want% *}; wh=${want#* }
        if test -f "$tmp/post/$wt"; then
            have=$(sha256_file "$tmp/post/$wt")
        else
            have=absent
        fi
        test "$wh" = unreadable || test "$have" = "$wh" ||
            fail "acknowledged close hash differs ($wt)"
        post=$((post + 1))
    elif diff -r "$mnt" "$ref" >/dev/null 2>&1; then
        pre=$((pre + 1))
    elif diff -r "$mnt" "$tmp/post" >/dev/null 2>&1; then
        post=$((post + 1))
    else
        t=$(target "$last")
        d=$(diff -rq "$mnt" "$tmp/post" 2>&1 || true)
        # OpenBSD prints the diff command above each differing file.
        test "$(printf '%s\n' "$d" | grep -vc '^diff ')" -eq 1 || fail "more than one path differs"
        case $(($last % 10)) in
        8) fail "rename left a state that is neither old nor new" ;;
        esac
        case $method in
        v9fs | fuse | winfsp)
            test ! -e "$ref/$t" && test -f "$mnt/$t" &&
                test ! -s "$mnt/$t" ||
                fail "target is neither old nor new whole version"
            created=$((created + 1))
            ;;
        *)
            test -f "$mnt/$t" || fail "target missing"
            c=$(cmp "$mnt/$t" "$tmp/post/$t" 2>&1 || true)
            case $c in
            *"EOF on "*"$mnt/$t"*) ;; # newer cmp quotes the name
            *) fail "target is not a prefix of its new content: $c" ;;
            esac
            partial=$((partial + 1))
            ;;
        esac
    fi
    rm -rf "$ref"
    cp -R "$mnt" "$ref"
    next=$((last + 1))
done
echo "crash test passed ($method): $cycles kills (seed $seed), $acked acknowledged operations;" \
    "in flight at the kill: $pre not done, $post done, $created empty create, $partial cut short;" \
    "compactions: $compacted done, $cut killed or refused"
