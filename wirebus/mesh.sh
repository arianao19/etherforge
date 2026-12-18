#!/bin/sh
# Three-node probe ring: this host plus two SSH peers ("pi" and "bsd" are
# just node names). Only this host needs SSH access to both peers.
#   MAC_IP=192.0.2.10 PI_IP=192.0.2.5 BSD_IP=192.0.2.3 sh mesh.sh [seconds] [seed]
# PI_SSH / BSD_SSH override the SSH destination (default: the IP).
set -eu
cd "$(dirname "$0")"
seconds=${1:-30}
seed=${2:-42}
for value in "$seconds" "$seed"; do
    case "$value" in ''|*[!0-9]*) exit 2 ;; esac
done
test "$seconds" -ge 1 && test "$seconds" -le 120 || exit 2
test "$seed" -ge 1 && test "$seed" -le 65535 || exit 2

mac=${MAC_IP:?set MAC_IP to this host's LAN address}
pi=${PI_IP:?set PI_IP}
bsd=${BSD_IP:?set BSD_IP}
work=$(mktemp -d /tmp/wb-mesh.XXXXXXXX)
files="Makefile frame.h monotime.h os.h os_win.c probe.c test_frame.c transport.h transport.c test_transport.c"

host_for() {
    case "$1" in
        pi) echo "${PI_SSH:-$pi}" ;;
        bsd) echo "${BSD_SSH:-$bsd}" ;;
        *) exit 2 ;;
    esac
}

# Commands always use our existing master. A lost session fails closed.
run() {
    node=$1
    shift
    ssh -S "$work/$node" -o BatchMode=yes -o ProxyCommand=false "$(host_for "$node")" "$@"
}

cleanup() {
    set +e
    for node in pi bsd; do
        if test -S "$work/$node"; then
            if test -f "$work/$node.dir"; then
                dir=$(cat "$work/$node.dir")
                run "$node" "sh -s" <<CLEAN
cd "$dir" || exit 1
for f in $files probe test_frame test_transport; do
    if test -f "\$f"; then unlink "\$f"; fi
done
cd /
rmdir "$dir"
CLEAN
            fi
            ssh -S "$work/$node" -O exit "$(host_for "$node")"
        fi
    done
    for f in "$work"/*; do if test -f "$f"; then unlink "$f"; fi; done
    rmdir "$work"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

make test
for node in pi bsd; do
    ssh -S "$work/$node" -MNf -o StrictHostKeyChecking=yes -o UpdateHostKeys=no \
        -o ClearAllForwardings=yes -o ForwardAgent=no -o ConnectTimeout=8 \
        -o NumberOfPasswordPrompts=1 "$(host_for "$node")"
    dir=$(run "$node" 'mktemp -d /tmp/wb-mesh.XXXXXXXX')
    case "$dir" in
        /tmp/wb-mesh.????????) ;;
        *) exit 1 ;;
    esac
    case "${dir#/tmp/wb-mesh.}" in *[!A-Za-z0-9]*) exit 1 ;; esac
    echo "$dir" > "$work/$node.dir"
    COPYFILE_DISABLE=1 tar -cf - $files |
        run "$node" "cd '$dir' && tar -xf - && hostname && make test"
done

probe() {
    node=$1
    shift
    if test "$node" = mac; then
        ./probe v2 "$@" "$pattern" "$seconds" "$seed"
    else
        dir=$(cat "$work/$node.dir")
        run "$node" "cd '$dir' && ./probe v2 $* $pattern $seconds $seed"
    fi
}

for pattern in clean random burst; do
    echo "mode=$pattern seconds=$seconds seed=$seed"
    probe pi serve "$pi" "$mac" > "$work/pi.rx" & pr=$!
    probe bsd serve "$bsd" "$pi" > "$work/bsd.rx" & br=$!
    probe mac serve "$mac" "$bsd" > "$work/mac.rx" & mr=$!
    tries=0
    until grep -q '^ready$' "$work/pi.rx" && grep -q '^ready$' "$work/bsd.rx" &&
          grep -q '^ready$' "$work/mac.rx"; do
        tries=$((tries + 1))
        test "$tries" -le 80 || exit 1
        sleep 0.1
    done
    probe mac ping "$mac" "$pi" > "$work/mac.tx" & mt=$!
    probe pi ping "$pi" "$bsd" > "$work/pi.tx" & pt=$!
    probe bsd ping "$bsd" "$mac" > "$work/bsd.tx" & bt=$!
    status=0
    for pid in "$mt" "$pt" "$bt" "$pr" "$br" "$mr"; do
        wait "$pid" || status=1
    done
    for node in mac pi bsd; do
        echo "$node"
        cat "$work/$node.tx" "$work/$node.rx"
    done
    test "$status" -eq 0 || exit 1
done
