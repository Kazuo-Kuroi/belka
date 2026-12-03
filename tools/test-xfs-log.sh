#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-03
# SPDX-License-Identifier: MIT
set -eu

check=$1
fixture=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

for kind in clean dirty wrap crc sequence; do
        "$fixture" "$tmp/$kind.img" "$kind"
done

for kind in efi-matched efi-done-only efi-pending efi-reuse; do
        "$fixture" "$tmp/$kind.img" "$kind"
        "$check" --check-intents "$tmp/$kind.img" > "$tmp/out"
        case $kind in
        efi-matched) counts='matched=1 unmatched-completions=0 pending=0' ;;
        efi-done-only) counts='matched=0 unmatched-completions=1 pending=0' ;;
        efi-pending) counts='matched=0 unmatched-completions=0 pending=1' ;;
        efi-reuse) counts='matched=1 unmatched-completions=0 pending=1' ;;
        esac
        grep -Fx "extent-free: $counts" "$tmp/out"
        case $kind in
        efi-pending|efi-reuse)
                grep -Fx 'pending EFI 0x12345678deadbeef fsb=5 blocks=1' "$tmp/out"
                grep -Fx 'pending EFI 0x12345678deadbeef fsb=6 blocks=2' "$tmp/out"
                if "$check" --replay "$tmp/rejected.img" "$tmp/$kind.img" > "$tmp/out" 2> "$tmp/err"; then
                        echo "replay accepted $kind" >&2
                        exit 1
                fi
                grep -F 'pending extent-free intent(s) require recovery' "$tmp/err"
                test ! -e "$tmp/rejected.img"
                ;;
        *)
                "$check" --replay "$tmp/$kind-replayed.img" "$tmp/$kind.img" > "$tmp/out"
                cp "$tmp/$kind.img" "$tmp/expected.img"
                if [ "$kind" = efi-matched ]; then
                        printf 'EFD' | dd of="$tmp/expected.img" bs=1 seek=$((56 * 512)) \
                            conv=notrunc status=none
                fi
                cmp "$tmp/expected.img" "$tmp/$kind-replayed.img"
                ;;
        esac
done

for kind in efi-duplicate efi-range efi-size; do
        case $kind in
        efi-duplicate) pattern='duplicate active extent-free intent' ;;
        efi-range) pattern='invalid extent in EFI' ;;
        efi-size) pattern='invalid extent-free item length' ;;
        esac
        "$fixture" "$tmp/$kind.img" "$kind"
        if "$check" --check-intents "$tmp/$kind.img" > "$tmp/out" 2> "$tmp/err"; then
                echo "intent check accepted $kind" >&2
                exit 1
        fi
        grep -F "$pattern" "$tmp/err"
done

for kind in free-eager free-lazy; do
        "$fixture" "$tmp/$kind.img" "$kind"
        "$check" --apply-intents --replay "$tmp/$kind-replayed.img" "$tmp/$kind.img" > "$tmp/out"
        grep -Fx 'extent-free replay: intents=1 extents=2 blocks=4' "$tmp/out"
        cp "$tmp/$kind.img" "$tmp/expected.img"
        if [ "$kind" = free-eager ]; then
                printf '\012' |
                    dd of="$tmp/expected.img" bs=1 seek=151 conv=notrunc status=none
        fi
        printf '\000\000\000\010\000\000\000\007' |
            dd of="$tmp/expected.img" bs=1 seek=$((512 + 52)) conv=notrunc status=none
        printf '\000\000\000\011\000\000\000\007\000\000\000\024\000\000\000\001' |
            dd of="$tmp/expected.img" bs=1 seek=$((5 * 4096 + 16)) conv=notrunc status=none
        printf '\000\000\000\024\000\000\000\001\000\000\000\011\000\000\000\007' |
            dd of="$tmp/expected.img" bs=1 seek=$((6 * 4096 + 16)) conv=notrunc status=none
        cmp "$tmp/expected.img" "$tmp/$kind-replayed.img"
done

"$fixture" "$tmp/free-multilevel.img" free-multilevel
"$check" --apply-intents --replay "$tmp/free-multilevel-replayed.img" "$tmp/free-multilevel.img" > "$tmp/out"
grep -Fx 'extent-free replay: intents=1 extents=1 blocks=1' "$tmp/out"
# Both root keys follow their first leaf records after redistribution.
for block in 5 6; do
        printf '\000\000\000\036\000\000\000\001\000\000\002\034\000\000\000\001' > "$tmp/keys"
        dd if="$tmp/free-multilevel-replayed.img" bs=1 skip=$((block * 4096 + 16)) count=16 status=none |
            cmp "$tmp/keys" -
done
for block in 9 11; do
        printf '\001\000' > "$tmp/count"
        dd if="$tmp/free-multilevel-replayed.img" bs=1 skip=$((block * 4096 + 6)) count=2 status=none |
            cmp "$tmp/count" -
done

read_be32()
{
        set -- $(od -An -j "$2" -N 4 -tu1 "$1")
        echo "$(($1 * 16777216 + $2 * 65536 + $3 * 256 + $4))"
}

for kind in free-root-split free-tree-grow free-tree-merge free-tree-prune free-root-round-trip; do
        "$fixture" "$tmp/$kind.img" "$kind"
        outimg="$tmp/$kind-replayed.img"
        "$check" --apply-intents --replay "$outimg" "$tmp/$kind.img" > "$tmp/out"
        case $kind in
        free-root-split) roots='17 19'; depth=2; freelist='2 1 0'; blocks=4 ;;
        free-tree-grow) roots='5 6'; depth=2; freelist='0 1 2'; blocks=6 ;;
        free-tree-merge) roots='8 10'; depth=1; freelist='126 1 4'; blocks=0 ;;
        free-tree-prune) roots='5 6'; depth=2; freelist='126 127 2'; blocks=4 ;;
        free-root-round-trip) roots='5 6'; depth=1; freelist='2 5 4'; blocks=0 ;;
        esac
        test "$(read_be32 "$outimg" 528) $(read_be32 "$outimg" 532)" = "$roots"
        test "$(read_be32 "$outimg" 540) $(read_be32 "$outimg" 544)" = "$depth $depth"
        test "$(read_be32 "$outimg" 552) $(read_be32 "$outimg" 556) $(read_be32 "$outimg" 560)" = "$freelist"
        test "$(read_be32 "$outimg" 572)" = "$blocks"
done

test "$(read_be32 "$tmp/free-root-split-replayed.img" $((17 * 4096 + 4)))" = 65538
test "$(read_be32 "$tmp/free-root-split-replayed.img" $((17 * 4096 + 2736)))" = 5
test "$(read_be32 "$tmp/free-root-split-replayed.img" $((17 * 4096 + 2740)))" = 16
test "$(read_be32 "$tmp/free-root-split-replayed.img" $((16 * 4096 + 8)))" = 5
test "$(read_be32 "$tmp/free-tree-grow-replayed.img" $((5 * 4096 + 4)))" = 65539
test "$(read_be32 "$tmp/free-tree-merge-replayed.img" $((8 * 4096 + 4)))" = 509
test "$(read_be32 "$tmp/free-tree-merge-replayed.img" $((1536 + 126 * 4)))" = 9
test "$(read_be32 "$tmp/free-tree-merge-replayed.img" $((1536 + 127 * 4)))" = 5
test "$(read_be32 "$tmp/free-tree-prune-replayed.img" $((9 * 4096 + 12)))" = 4294967295
test "$(read_be32 "$tmp/free-root-round-trip-replayed.img" $((5 * 4096 + 4)))" = 509
test "$(read_be32 "$tmp/free-root-round-trip-replayed.img" $((5 * 4096 + 16)))" = 30
test "$(read_be32 "$tmp/free-root-round-trip-replayed.img" $((5 * 4096 + 20)))" = 5

for kind in free-overlap free-reserved free-bad-tree free-tree-full-agfl \
    free-tree-split free-tree-reserved free-tree-key free-tree-sibling; do
        case $kind in
        free-overlap) pattern='pending extent overlaps existing free space' ;;
        free-reserved) pattern='pending extent touches reserved space' ;;
        free-bad-tree) pattern='free-space trees disagree' ;;
        free-tree-full-agfl) pattern='AGFL has no room for a released free-space tree block' ;;
        free-tree-split) pattern='AGFL has too few blocks for a free-space tree split' ;;
        free-tree-reserved) pattern='pending extent overlaps free-space tree blocks' ;;
        free-tree-key) pattern='incorrect free-space tree key' ;;
        free-tree-sibling) pattern='invalid free-space sibling chain' ;;
        esac
        "$fixture" "$tmp/$kind.img" "$kind"
        if "$check" --apply-intents --replay "$tmp/rejected.img" "$tmp/$kind.img" > "$tmp/out" 2> "$tmp/err"; then
                echo "extent free accepted $kind" >&2
                exit 1
        fi
        grep -F "$pattern" "$tmp/err"
        test ! -e "$tmp/rejected.img"
done

test "$("$check" "$tmp/clean.img")" = "clean: head=1:2"
"$check" "$tmp/dirty.img" > "$tmp/out"
grep -Fx 'dirty: tail=1:0 head=1:4' "$tmp/out"
grep -Fx 'committed=1 incomplete=1 buffers=1 inodes=0' "$tmp/out"
"$check" "$tmp/wrap.img" > "$tmp/out"
grep -Fx 'dirty: tail=1:31 head=2:3' "$tmp/out"
grep -Fx 'committed=1 incomplete=1 buffers=1 inodes=0' "$tmp/out"
if "$check" "$tmp/crc.img" > "$tmp/out" 2> "$tmp/err"; then
        echo 'bad CRC accepted' >&2
        exit 1
fi
grep -F 'invalid cycle stamp or checksum at log block 2' "$tmp/err"
if "$check" "$tmp/sequence.img" > "$tmp/out" 2> "$tmp/err"; then
        echo 'bad sequence accepted' >&2
        exit 1
fi
grep -F 'missing continuation' "$tmp/err"

# Replaying the split buffer replaces exactly one 128-byte chunk.
cp "$tmp/dirty.img" "$tmp/expected.img"
printf 'redo' | dd of="$tmp/expected.img" bs=1 seek=$((48 * 512)) conv=notrunc status=none
printf 'redo' | dd of="$tmp/expected.img" bs=1 seek=$((48 * 512 + 64)) conv=notrunc status=none
"$check" --replay "$tmp/replayed.img" "$tmp/dirty.img" > "$tmp/out"
grep -Fx 'replay: applied=1 suppressed=0' "$tmp/out"
cmp "$tmp/expected.img" "$tmp/replayed.img"

cp "$tmp/wrap.img" "$tmp/expected.img"
printf 'redo' | dd of="$tmp/expected.img" bs=1 seek=$((48 * 512)) conv=notrunc status=none
printf 'redo' | dd of="$tmp/expected.img" bs=1 seek=$((48 * 512 + 64)) conv=notrunc status=none
"$check" --replay "$tmp/wrapped.img" "$tmp/wrap.img" > "$tmp/out"
cmp "$tmp/expected.img" "$tmp/wrapped.img"

"$fixture" "$tmp/scatter.img" scatter
cp "$tmp/scatter.img" "$tmp/expected.img"
printf '%0128d' 0 | tr '0' A |
        dd of="$tmp/expected.img" bs=1 seek=$((48 * 512)) conv=notrunc status=none
printf '%0128d' 0 | tr '0' B |
        dd of="$tmp/expected.img" bs=1 seek=$((48 * 512 + 256)) conv=notrunc status=none
"$check" --replay "$tmp/scatter-replayed.img" "$tmp/scatter.img" > "$tmp/out"
cmp "$tmp/expected.img" "$tmp/scatter-replayed.img"

"$fixture" "$tmp/cancel.img" cancel
cp "$tmp/cancel.img" "$tmp/expected.img"
printf '%0128d' 0 | tr '0' R |
        dd of="$tmp/expected.img" bs=1 seek=$((48 * 512 + 128)) conv=notrunc status=none
"$check" --replay "$tmp/cancel-replayed.img" "$tmp/cancel.img" > "$tmp/out"
grep -Fx 'replay: applied=1 suppressed=2' "$tmp/out"
cmp "$tmp/expected.img" "$tmp/cancel-replayed.img"

for kind in bitmap target unsupported crc sequence inode-target inode-btree-order \
    inode-btree-target inode-links-home inode-links-zero; do
        case $kind in
        bitmap) pattern='buffer data spans a bitmap gap' ;;
        target) pattern='invalid buffer destination' ;;
        inode-target) pattern='invalid inode destination' ;;
        inode-btree-*) pattern='invalid inode B+tree root' ;;
        inode-links-home) pattern='unsupported or uninitialized inode buffer target' ;;
        inode-links-zero) pattern='invalid next unlinked inode' ;;
        unsupported) pattern='unsupported replay item' ;;
        crc) pattern='invalid cycle stamp or checksum' ;;
        sequence) pattern='missing continuation' ;;
        esac
        "$fixture" "$tmp/$kind.img" "$kind"
        if "$check" --replay "$tmp/rejected.img" "$tmp/$kind.img" > "$tmp/out" 2> "$tmp/err"; then
                echo "replay accepted $kind" >&2
                exit 1
        fi
        grep -F "$pattern" "$tmp/err"
        test ! -e "$tmp/rejected.img"
done

# A caller cannot use the original image as the output.
"$fixture" "$tmp/original.img" dirty
if "$check" --replay "$tmp/dirty.img" "$tmp/dirty.img" > "$tmp/out" 2> "$tmp/err"; then
        echo 'replay overwrote the source image' >&2
        exit 1
fi
cmp "$tmp/original.img" "$tmp/dirty.img"

for kind in inode-mixed inode-stale inode-wrap inode-cancel inode-extents \
    inode-btree inode-allocated; do
        "$fixture" "$tmp/$kind.img" "$kind"
        "$check" --replay "$tmp/$kind-replayed.img" "$tmp/$kind.img" > "$tmp/out"
        case $kind in
        inode-stale)
                grep -Fx 'replay inodes: applied=0 newer-home=1' "$tmp/out"
                cmp "$tmp/$kind.img" "$tmp/$kind-replayed.img"
                continue ;;
        inode-cancel)
                grep -Fx 'replay: applied=0 suppressed=1' "$tmp/out"
                cmp "$tmp/$kind.img" "$tmp/$kind-replayed.img"
                continue ;;
        esac
        grep -Fx 'replay inodes: applied=1 newer-home=0' "$tmp/out"
        cp "$tmp/$kind.img" "$tmp/expected.img"
        off=$((97 * 256))
        # Serialize the expected big-endian V2 core and the padded local fork.
        dd if=/dev/zero of="$tmp/expected.img" bs=1 seek="$off" count=96 \
            conv=notrunc status=none
        printf 'IN\101\355\002\001' |
            dd of="$tmp/expected.img" bs=1 seek="$off" conv=notrunc status=none
        printf '\022\064\126\170' |
            dd of="$tmp/expected.img" bs=1 seek=$((off + 8)) conv=notrunc status=none
        printf '\002' |
            dd of="$tmp/expected.img" bs=1 seek=$((off + 19)) conv=notrunc status=none
        printf '\022\064\126\170\007\133\315\025' |
            dd of="$tmp/expected.img" bs=1 seek=$((off + 32)) conv=notrunc status=none
        printf '\006' |
            dd of="$tmp/expected.img" bs=1 seek=$((off + 63)) conv=notrunc status=none
        printf '\000\000\000\000\000a\000\000' |
            dd of="$tmp/expected.img" bs=1 seek=$((off + 100)) conv=notrunc status=none
        case $kind in
        inode-allocated)
                printf '\377\377\377\377' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 96)) conv=notrunc status=none
                ;;
        inode-extents)
                printf '\201\244\002\002' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 2)) conv=notrunc status=none
                printf '\020\000\000\000\000\000\000\000\000\001' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 62)) conv=notrunc status=none
                printf '\001\000\000\010\001' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 79)) conv=notrunc status=none
                printf '\000\000\000\000\000\000\000\000\000\000\000\000\000\340\000\001' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 100)) conv=notrunc status=none
                printf '\000\010\001\000\001\000\000x' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 164)) conv=notrunc status=none
                ;;
        inode-btree)
                printf '\201\244\002\003' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 2)) conv=notrunc status=none
                printf '\300\000\000\000\000\000\000\000\000\007' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 62)) conv=notrunc status=none
                printf '\004\000\001\010\003' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 79)) conv=notrunc status=none
                printf '\000\001\000\002\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\011' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 100)) conv=notrunc status=none
                printf '\000\000\000\000\000\000\000\005\000\000\000\000\000\000\000\007' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 128)) conv=notrunc status=none
                printf '\000\001\000\001\000\000\000\000\000\000\000\000' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 164)) conv=notrunc status=none
                printf '\000\000\000\000\000\000\000\007' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 208)) conv=notrunc status=none
                ;;
        esac
        if [ "$kind" = inode-mixed ]; then
                printf '\336\255\276\357' |
                    dd of="$tmp/expected.img" bs=1 seek=$((off + 96)) conv=notrunc status=none
        fi
        cmp "$tmp/expected.img" "$tmp/$kind-replayed.img"
done

"$fixture" "$tmp/inode-links.img" inode-links
cp "$tmp/inode-links.img" "$tmp/expected.img"
printf '\377\377\377\377' |
    dd of="$tmp/expected.img" bs=1 seek=$((48 * 512 + 96)) conv=notrunc status=none
printf '\000\000\000\140' |
    dd of="$tmp/expected.img" bs=1 seek=$((48 * 512 + 256 + 96)) conv=notrunc status=none
"$check" --replay "$tmp/links-replayed.img" "$tmp/inode-links.img" > "$tmp/out"
grep -Fx 'replay: applied=1 suppressed=0' "$tmp/out"
cmp "$tmp/expected.img" "$tmp/links-replayed.img"

"$fixture" "$tmp/links-cancel.img" inode-links-cancel
"$check" --replay "$tmp/links-cancel-replayed.img" "$tmp/links-cancel.img" > "$tmp/out"
grep -Fx 'replay: applied=0 suppressed=1' "$tmp/out"
cmp "$tmp/links-cancel.img" "$tmp/links-cancel-replayed.img"

"$fixture" "$tmp/unlinked.img" unlinked
"$check" --check-unlinked "$tmp/unlinked.img" > "$tmp/out"
grep -Fx 'unlinked: chains=0 inodes=0' "$tmp/out"
"$check" --check-unlinked --replay "$tmp/unlinked-replayed.img" "$tmp/unlinked.img" > "$tmp/out"
grep -Fx 'unlinked: chains=1 inodes=2' "$tmp/out"
"$check" --check-unlinked "$tmp/unlinked-replayed.img" > "$tmp/out"
grep -Fx 'unlinked: chains=1 inodes=2' "$tmp/out"

for kind in unlinked-cycle unlinked-bucket unlinked-free unlinked-linked unlinked-short-ag; do
        case $kind in
        unlinked-cycle) pattern='cycle in unlinked chain in AG 0 bucket 48' ;;
        unlinked-bucket) pattern='invalid unlinked inode 177 in AG 0 bucket 48' ;;
        unlinked-free) pattern='inode B+tree does not allocate unlinked inode 176 in AG 0' ;;
        unlinked-linked) pattern='invalid unlinked inode core for inode 176 in AG 0' ;;
        unlinked-short-ag) pattern='invalid unlinked inode 128 in AG 1 bucket 0' ;;
        esac
        "$fixture" "$tmp/$kind.img" "$kind"
        if "$check" --check-unlinked --replay "$tmp/rejected.img" "$tmp/$kind.img" > "$tmp/out" 2> "$tmp/err"; then
                echo "unlinked check accepted $kind" >&2
                exit 1
        fi
        grep -F "$pattern" "$tmp/err"
        test ! -e "$tmp/rejected.img"
done
