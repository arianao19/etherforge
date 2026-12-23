# Shared by the mount tests, which source it and set $tmp.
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
