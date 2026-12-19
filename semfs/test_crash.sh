#!/bin/sh
# Crash test on a real mount. A writer works through a Linux v9fs mount or a
# semfs_fuse mount of semfsd's socket while semfsd is SIGKILLed at random
# moments. After each restart the tree must match a reference built on a
# local disk from the operations that returned success. Only the operation in
# flight at the kill may be missing, done, or cut short (a prefix of its new
# content; for a rename, both names).
# v9fs needs sudo for mount(8); the FUSE mount stays up across restarts and
# reconnects. winfsp is semfs_fuse on native Windows (MSYS2 shell, WinFsp).
# Not part of `make test`.
# Usage: [MOUNT=v9fs|fuse|winfsp] sh test_crash.sh [CYCLES] [SEED]
# MOUNT defaults to v9fs on Linux, winfsp on Windows, fuse elsewhere.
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
v9fs) make semfsd >/dev/null ;;
fuse | winfsp) make semfsd semfs_fuse >/dev/null ;;
*) echo "MOUNT must be v9fs, fuse or winfsp" >&2; exit 2 ;;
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
pid= writer= keep= fuse=
cleanup() {
    set +e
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
trap cleanup EXIT INT TERM

start() {
    rm -f "$tmp/sock" # left by the kill; semfsd would replace it anyway
    ./semfsd --wal "$tmp/wal" --socket "$tmp/sock" 2>>"$tmp/semfsd.log" &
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

writer() {
    w=$1
    while :; do
        echo "B $w" >> "$tmp/ops"
        # stdout too: bash's printf builtin keeps output a failed write could
        # not deliver and prints it once the redirection is undone.
        if (op "$w" "$mnt") >/dev/null 2>&1; then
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
next=1 cycle=0 acked=0 pre=0 post=0 partial=0 both=0 compacted=0 cut=0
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
    while kill -0 "$writer" 2>/dev/null; do
        n=$((n + 1))
        test "$n" -lt 100 || { echo "writer hung on the dead mount" >&2; exit 1; }
        sleep 0.1
    done
    wait "$writer" || true
    writer=
    test "$method" = v9fs && sudo umount -l "$mnt"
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
        if wait "$c"; then compacted=$((compacted + 1)); else cut=$((cut + 1)); fi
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
        post=$((post + 1))
    elif diff -r "$mnt" "$ref" >/dev/null 2>&1; then
        pre=$((pre + 1))
    elif diff -r "$mnt" "$tmp/post" >/dev/null 2>&1; then
        post=$((post + 1))
    else
        t=$(target "$last")
        d=$(diff -rq "$mnt" "$tmp/post" 2>&1 || true)
        test "$(printf '%s\n' "$d" | wc -l)" -eq 1 || fail "more than one path differs"
        case $(($last % 10)),$d in
        8,"Only in $mnt/"*)
            s=d$((($last - 8) % 7))/f$(($last - 8))
            test "$d" = "Only in $mnt/${s%/*}: ${s#*/}" &&
                cmp -s "$mnt/$s" "$ref/$s" || fail "rename left a wrong file"
            both=$((both + 1)) ;;
        *)
            test -f "$mnt/$t" || fail "target missing"
            c=$(cmp "$mnt/$t" "$tmp/post/$t" 2>&1 || true)
            case $c in
            *"EOF on "*"$mnt/$t"*) ;; # newer cmp quotes the name
            *) fail "target is not a prefix of its new content: $c" ;;
            esac
            partial=$((partial + 1)) ;;
        esac
    fi
    rm -rf "$ref"
    cp -R "$mnt" "$ref"
    next=$((last + 1))
done
echo "crash test passed ($method): $cycles kills (seed $seed), $acked acknowledged operations;" \
    "in flight at the kill: $pre not done, $post done, $partial cut short, $both renames with both names;" \
    "compactions: $compacted done, $cut killed or refused"
