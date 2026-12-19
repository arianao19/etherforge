#!/bin/sh
set -eu
cd "$(dirname "$0")"
dir=$(mktemp -d)
# rm -f, not unlink(1): OpenBSD has no unlink command.
trap 'rm -f "$dir/rx"; rmdir "$dir"' EXIT

check_pair() {
    ./probe "$@" serve 127.0.0.1 127.0.0.1 $options > "$dir/rx" &
    pid=$!
    tries=0 # wait for the server instead of guessing a delay
    until grep -q '^ready$' "$dir/rx"; do
        tries=$((tries + 1))
        test "$tries" -le 100 || exit 1
        sleep 0.1
    done
    result=$(./probe "$@" ping 127.0.0.1 127.0.0.1 $options)
    wait "$pid"
    printf '%s\n' "$result" | tail -1
    cat "$dir/rx"
}

options=
check_pair
for pattern in clean random burst; do
    case "$pattern" in
        clean) drops=0 ;;
        random) drops=14 ;;
        burst) drops=12 ;;
    esac
    options="$pattern 1 42"
    check_pair v2
    echo "$result" | grep -q "^tx=400 injected=$drops "
    grep -q "^played=400/400 loss_pct=0.000 injected=$drops recovered=$drops .* bad=0$" "$dir/rx"
done
# IPv6 loopback when the host has it (some containers/jails do not).
if ./probe serve ::1 ::1 >/dev/null 2>&1 & sleep 1; ./probe ping ::1 ::1 >/dev/null 2>&1; then
    wait
    echo "ipv6 ok"
else
    wait || true
    echo "ipv6 loopback unavailable (skipped)"
fi
if ./probe ping 127.0.0.1 ::1 2>/dev/null; then exit 1; fi
if ./probe v2 ping 127.0.0.1 127.0.0.1 clean 0 42 2>/dev/null; then
    exit 1
else
    test "$?" -eq 2
fi
# Argument errors exit 2 before any socket is opened.
for args in '' 'bogus 127.0.0.1 127.0.0.1' 'ping 0.0.0.0 127.0.0.1' \
    'ping :: ::1' 'ping localhost 127.0.0.1' 'ping 127.0.0.1 256.0.0.1' \
    'v2 ping 127.0.0.1 127.0.0.1 bogus 1 42' \
    'v2 ping 127.0.0.1 127.0.0.1 clean 121 42' \
    'v2 ping 127.0.0.1 127.0.0.1 clean x 42' \
    'v2 ping 127.0.0.1 127.0.0.1 clean 1 65536' \
    'v2 ping 127.0.0.1 127.0.0.1 clean 1 0' \
    'v2 ping 127.0.0.1 127.0.0.1 clean 1'; do
    set +e
    ./probe $args 2>/dev/null
    code=$?
    set -e
    test "$code" -eq 2
done
