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

"$fixture" "$tmp/native-tag-on-stock.img" native-tag-on-stock
if "$check" --replay "$tmp/rejected.img" "$tmp/native-tag-on-stock.img" >"$tmp/out" 2>"$tmp/err"; then
        echo "stock replay accepted a native journal" >&2
        exit 1
fi
grep -F 'Belka native journal tag on a stock V4 volume' "$tmp/err"
test ! -e "$tmp/rejected.img"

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

for kind in free-root-split free-root-refill free-tree-singleton free-tree-grow \
    free-tree-merge free-tree-prune free-root-round-trip; do
        "$fixture" "$tmp/$kind.img" "$kind"
        outimg="$tmp/$kind-replayed.img"
        "$check" --apply-intents --replay "$outimg" "$tmp/$kind.img" > "$tmp/out"
        case $kind in
        free-root-split) roots='17 19'; depth=2; freelist='2 1 0'; blocks=4 ;;
        free-root-refill) roots='1051 1053'; depth=2; freelist='2 1 0'; blocks=4 ;;
        free-tree-singleton) roots='5 6'; depth=2; freelist='126 126 1'; blocks=4 ;;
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
test "$(read_be32 "$tmp/free-root-refill-replayed.img" 148)" = 582
test "$(read_be32 "$tmp/free-root-refill-replayed.img" 564)" = 578
test "$(read_be32 "$tmp/free-root-refill-replayed.img" 568)" = 64
test "$(read_be32 "$tmp/free-root-refill-replayed.img" $((1052 * 4096 + 16 + 254 * 8)))" = 1200
test "$(read_be32 "$tmp/free-tree-singleton-replayed.img" 564)" = 1020
test "$(read_be32 "$tmp/free-tree-singleton-replayed.img" $((1536 + 126 * 4)))" = 32
test "$(read_be32 "$tmp/free-tree-grow-replayed.img" $((5 * 4096 + 4)))" = 65539
test "$(read_be32 "$tmp/free-tree-merge-replayed.img" $((8 * 4096 + 4)))" = 509
test "$(read_be32 "$tmp/free-tree-merge-replayed.img" $((1536 + 126 * 4)))" = 9
test "$(read_be32 "$tmp/free-tree-merge-replayed.img" $((1536 + 127 * 4)))" = 5
test "$(read_be32 "$tmp/free-tree-prune-replayed.img" $((9 * 4096 + 12)))" = 4294967295
test "$(read_be32 "$tmp/free-root-round-trip-replayed.img" $((5 * 4096 + 4)))" = 509
test "$(read_be32 "$tmp/free-root-round-trip-replayed.img" $((5 * 4096 + 16)))" = 30
test "$(read_be32 "$tmp/free-root-round-trip-replayed.img" $((5 * 4096 + 20)))" = 5

# Keep the sparse AGs on the build filesystem. Some tmpfs mounts
# allocate pages even when replay reads holes.
(
        tmp=$(mktemp -d "$(dirname "$fixture")/xfs-deep.XXXXXX")
        trap 'rm -rf "$tmp"' EXIT HUP INT TERM
        for kind in free-deep-grow free-deep-shrink; do
                "$fixture" "$tmp/$kind.img" "$kind"
                outimg="$tmp/$kind-replayed.img"
                "$check" --apply-intents --replay "$outimg" "$tmp/$kind.img" > "$tmp/out"
                grep -Fx 'extent-free replay: intents=1 extents=2 blocks=2' "$tmp/out"
                case $kind in
                free-deep-grow)
                        roots='350899 350902'; depth=3; freelist='4 3 0'
                        free_blocks=173406; tree_blocks=686; total=174092
                        test "$(read_be32 "$outimg" $((350899 * 4096 + 4)))" = 131074
                        test "$(read_be32 "$outimg" $((350899 * 4096 + 2736)))" = 5
                        test "$(read_be32 "$outimg" $((350899 * 4096 + 2740)))" = 17
                        test "$(read_be32 "$outimg" $((5 * 4096 + 12)))" = 17
                        ;;
                free-deep-shrink)
                        roots='8 10'; depth=2; freelist='126 3 6'
                        free_blocks=86702; tree_blocks=678; total=87386
                        test "$(read_be32 "$outimg" $((8 * 4096 + 4)))" = 65875
                        test "$(read_be32 "$outimg" $((1536 + 126 * 4)))" = 371
                        test "$(read_be32 "$outimg" $((1536 + 127 * 4)))" = 9
                        test "$(read_be32 "$outimg" 1536)" = 5
                        ;;
                esac
                test "$(read_be32 "$outimg" 528) $(read_be32 "$outimg" 532)" = "$roots"
                test "$(read_be32 "$outimg" 540) $(read_be32 "$outimg" 544)" = "$depth $depth"
                test "$(read_be32 "$outimg" 552) $(read_be32 "$outimg" 556) $(read_be32 "$outimg" 560)" = "$freelist"
                test "$(read_be32 "$outimg" 564)" = "$free_blocks"
                test "$(read_be32 "$outimg" 572)" = "$tree_blocks"
                test "$(read_be32 "$outimg" 148)" = "$total"
                rm "$outimg" "$tmp/$kind.img"
        done
)

for kind in free-overlap free-reserved free-bad-tree free-tree-full-agfl \
    free-tree-reserved free-tree-key free-tree-sibling; do
        case $kind in
        free-overlap) pattern='pending extent overlaps existing free space' ;;
        free-reserved) pattern='pending extent touches reserved space' ;;
        free-bad-tree) pattern='free-space trees disagree' ;;
        free-tree-full-agfl) pattern='AGFL has no room for another block' ;;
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

# Compare every byte of an eager-counter two-inode reclaim.
cp "$tmp/unlinked-replayed.img" "$tmp/expected.img"
write_bytes() {
        printf '%b' "$2" | dd of="$tmp/expected.img" bs=1 seek="$1" conv=notrunc status=none
}
for ino in 112 176; do
        write_bytes $((ino * 256 + 2)) '\000\000'
        write_bytes $((ino * 256 + 31)) '\001'
        write_bytes $((ino * 256 + 95)) '\001'
        write_bytes $((ino * 256 + 96)) '\377\377\377\377'
done
for rec in 16 32; do
        write_bytes $((6 * 4096 + rec + 7)) '\001'
        write_bytes $((6 * 4096 + rec + 9)) '\001'
done
write_bytes 143 '\002'
write_bytes $((1024 + 31)) '\002'
write_bytes $((1024 + 40 + 48 * 4)) '\377\377\377\377'
"$check" --reclaim-unlinked --check-unlinked --replay "$tmp/reclaimed.img" "$tmp/unlinked.img" > "$tmp/out"
grep -Fx 'reclaimed: chains=1 inodes=2' "$tmp/out"
grep -Fx 'unlinked: chains=0 inodes=0' "$tmp/out"
cmp "$tmp/expected.img" "$tmp/reclaimed.img"

# Remove the first of two chunks, then the final record in the root leaf.
"$fixture" "$tmp/chunks.img" unlinked-chunks
"$check" --reclaim-unlinked --check-unlinked --replay "$tmp/chunks-out.img" "$tmp/chunks.img" > "$tmp/out"
grep -Fx 'reclaimed: chains=1 inodes=2' "$tmp/out"
grep -Fx 'unlinked: chains=0 inodes=0' "$tmp/out"
check_word() {
        actual=$(od -An -v -tx1 -j "$1" -N 4 "$tmp/chunks-out.img" | tr -d ' ')
        test "$actual" = "$2"
}
for offset in 132 140 $((1024 + 16)) $((1024 + 28)) $((5 * 4096 + 4)); do
        check_word "$offset" 00000000
done
check_word $((1024 + 32)) 000000d0
check_word 148 0000000f
for tree in 6 7; do
        check_word $((tree * 4096 + 4)) 00000001
        check_word $((tree * 4096 + 16)) 00000009
        check_word $((tree * 4096 + 20)) 0000000f
done
# The bitmap in a corrupt chunk could mark an internal inode free.
printf '\000\000\000\321' | dd of="$tmp/chunks.img" bs=1 seek=60 conv=notrunc status=none
if "$check" --reclaim-unlinked --replay "$tmp/rejected.img" "$tmp/chunks.img" > "$tmp/out" 2> "$tmp/err"; then
        exit 1
fi
grep -F 'internal inode in reclaimable chunk' "$tmp/err"
test ! -e "$tmp/rejected.img"

"$fixture" "$tmp/bmap-orphan.img" unlinked-bmap
"$check" --reclaim-unlinked --check-unlinked --replay "$tmp/bmap-orphan-out.img" "$tmp/bmap-orphan.img" > "$tmp/out"
grep -Fx 'reclaimed: chains=1 inodes=2' "$tmp/out"
grep -Fx 'unlinked: chains=0 inodes=0' "$tmp/out"
for tree in 6 7; do
        actual=$(od -An -v -tx1 -j $((tree * 4096 + 16)) -N 8 "$tmp/bmap-orphan-out.img" | tr -d ' ')
        test "$actual" = 0000000800000010
done
for kind in sibling overlap; do
        cp "$tmp/bmap-orphan.img" "$tmp/bmap-bad.img"
        if [ "$kind" = sibling ]; then
                printf '\000' | dd of="$tmp/bmap-bad.img" bs=1 seek=$((8 * 4096 + 23)) conv=notrunc status=none
                pattern='unterminated unlinked inode B+tree sibling chain'
        else
                printf '\001\000\000\001' | dd of="$tmp/bmap-bad.img" bs=1 seek=$((8 * 4096 + 36)) conv=notrunc status=none
                pattern='overlapping unlinked inode blocks'
        fi
        if "$check" --reclaim-unlinked --replay "$tmp/rejected.img" "$tmp/bmap-bad.img" > "$tmp/out" 2> "$tmp/err"; then
                exit 1
        fi
        grep -F "$pattern" "$tmp/err"
        test ! -e "$tmp/rejected.img"
done

for kind in extents btree; do
        "$fixture" "$tmp/attr-$kind.img" "unlinked-attr-$kind"
        "$check" --reclaim-unlinked --check-unlinked --replay "$tmp/attr-$kind-out.img" "$tmp/attr-$kind.img" > "$tmp/out"
        grep -Fx 'reclaimed: chains=1 inodes=2' "$tmp/out"
        grep -Fx 'unlinked: chains=0 inodes=0' "$tmp/out"
        for tree in 6 7; do
                actual=$(od -An -v -tx1 -j $((tree * 4096 + 16)) -N 8 "$tmp/attr-$kind-out.img" | tr -d ' ')
                test "$actual" = 0000000800000010
        done
done
# An attribute pointing to a data block cannot be reclaimed twice.
printf '\002\040\000\001' | dd of="$tmp/attr-extents.img" bs=1 seek=$((144 * 256 + 100 + 120 + 12)) conv=notrunc status=none
if "$check" --reclaim-unlinked --replay "$tmp/rejected.img" "$tmp/attr-extents.img" > "$tmp/out" 2> "$tmp/err"; then
        exit 1
fi
grep -F 'overlapping unlinked inode blocks' "$tmp/err"
test ! -e "$tmp/rejected.img"

# Reclaim a local attribute fork, then reject a truncated entry in the same fork.
cp "$tmp/unlinked.img" "$tmp/local-attr.img"
attr_inode=$((176 * 256))
attr_fork=$((attr_inode + 100 + 15 * 8))
printf '\017\001' | dd of="$tmp/local-attr.img" bs=1 seek=$((attr_inode + 82)) conv=notrunc status=none
printf '\000\011\001\000\001\001\000nv' | dd of="$tmp/local-attr.img" bs=1 seek="$attr_fork" conv=notrunc status=none
"$check" --reclaim-unlinked --check-unlinked --replay "$tmp/local-attr-out.img" "$tmp/local-attr.img" > "$tmp/out"
grep -Fx 'reclaimed: chains=1 inodes=2' "$tmp/out"
grep -Fx 'unlinked: chains=0 inodes=0' "$tmp/out"
cp "$tmp/reclaimed.img" "$tmp/expected.img"
write_bytes $((attr_inode + 83)) '\002'
write_bytes "$attr_fork" '\000\011\001\000\001\001\000nv'
cmp "$tmp/expected.img" "$tmp/local-attr-out.img"
printf '\002' | dd of="$tmp/local-attr.img" bs=1 seek=$((attr_fork + 5)) conv=notrunc status=none
if "$check" --reclaim-unlinked --replay "$tmp/rejected.img" "$tmp/local-attr.img" > "$tmp/out" 2> "$tmp/err"; then
        exit 1
fi
grep -F 'invalid unlinked inode short-form attribute entry' "$tmp/err"
test ! -e "$tmp/rejected.img"

# Inline symlink reclaim preserves target bytes and the old size in the free inode.
cp "$tmp/unlinked.img" "$tmp/local-link.img"
link_inode=$((176 * 256))
printf '\241\377\002\001' | dd of="$tmp/local-link.img" bs=1 seek=$((link_inode + 2)) conv=notrunc status=none
printf '\006' | dd of="$tmp/local-link.img" bs=1 seek=$((link_inode + 63)) conv=notrunc status=none
printf target | dd of="$tmp/local-link.img" bs=1 seek=$((link_inode + 100)) conv=notrunc status=none
"$check" --reclaim-unlinked --check-unlinked --replay "$tmp/local-link-out.img" "$tmp/local-link.img" > "$tmp/out"
grep -Fx 'unlinked: chains=0 inodes=0' "$tmp/out"
cp "$tmp/reclaimed.img" "$tmp/expected.img"
write_bytes $((link_inode + 63)) '\006'
write_bytes $((link_inode + 100)) target
cmp "$tmp/expected.img" "$tmp/local-link-out.img"
printf '\001\000' | dd of="$tmp/local-link.img" bs=1 seek=$((link_inode + 62)) conv=notrunc status=none
if "$check" --reclaim-unlinked --replay "$tmp/rejected.img" "$tmp/local-link.img" > "$tmp/out" 2> "$tmp/err"; then
        exit 1
fi
grep -F 'invalid unlinked inline symlink' "$tmp/err"
test ! -e "$tmp/rejected.img"

# An empty short-form directory contains only its encoded parent.
cp "$tmp/unlinked.img" "$tmp/local-dir.img"
dir_inode=$((176 * 256))
printf '\101\355\002\001' | dd of="$tmp/local-dir.img" bs=1 seek=$((dir_inode + 2)) conv=notrunc status=none
printf '\006' | dd of="$tmp/local-dir.img" bs=1 seek=$((dir_inode + 63)) conv=notrunc status=none
printf '\000\000\000\000\000\200' | dd of="$tmp/local-dir.img" bs=1 seek=$((dir_inode + 100)) conv=notrunc status=none
"$check" --reclaim-unlinked --check-unlinked --replay "$tmp/local-dir-out.img" "$tmp/local-dir.img" > "$tmp/out"
grep -Fx 'reclaimed: chains=1 inodes=2' "$tmp/out"
grep -Fx 'unlinked: chains=0 inodes=0' "$tmp/out"
cp "$tmp/reclaimed.img" "$tmp/expected.img"
write_bytes $((dir_inode + 63)) '\006'
write_bytes $((dir_inode + 100)) '\000\000\000\000\000\200'
cmp "$tmp/expected.img" "$tmp/local-dir-out.img"
for kind in nonempty parent; do
        cp "$tmp/local-dir.img" "$tmp/bad-dir.img"
        if [ "$kind" = nonempty ]; then
                printf '\001' | dd of="$tmp/bad-dir.img" bs=1 seek=$((dir_inode + 100)) conv=notrunc status=none
                pattern='unlinked directory is not empty short form'
        else
                printf '\000' | dd of="$tmp/bad-dir.img" bs=1 seek=$((dir_inode + 105)) conv=notrunc status=none
                pattern='invalid unlinked directory parent'
        fi
        if "$check" --reclaim-unlinked --replay "$tmp/rejected.img" "$tmp/bad-dir.img" > "$tmp/out" 2> "$tmp/err"; then
                exit 1
        fi
        grep -F "$pattern" "$tmp/err"
        test ! -e "$tmp/rejected.img"
done

# Reclaim a block directory with a stale index slot and an external attribute fork.
"$fixture" "$tmp/block-dir.img" unlinked-block-dir
"$check" --reclaim-unlinked --check-unlinked --replay "$tmp/block-dir-out.img" "$tmp/block-dir.img" > "$tmp/out"
grep -Fx 'reclaimed: chains=1 inodes=2' "$tmp/out"
grep -Fx 'unlinked: chains=0 inodes=0' "$tmp/out"
for tree in 6 7; do
        actual=$(od -An -v -tx1 -j $((tree * 4096 + 16)) -N 8 "$tmp/block-dir-out.img" | tr -d ' ')
        test "$actual" = 0000000800000010
done
for kind in name index; do
        cp "$tmp/block-dir.img" "$tmp/bad-block-dir.img"
        if [ "$kind" = name ]; then
                offset=$((17 * 4096 + 25))
                pattern='unexpected entry in unlinked block directory'
        else
                offset=$((18 * 4096 - 9))
                pattern='invalid index in unlinked block directory'
        fi
        printf 'x' | dd of="$tmp/bad-block-dir.img" bs=1 seek="$offset" conv=notrunc status=none
        if "$check" --reclaim-unlinked --replay "$tmp/rejected.img" "$tmp/bad-block-dir.img" > "$tmp/out" 2> "$tmp/err"; then
                exit 1
        fi
        grep -F "$pattern" "$tmp/err"
        test ! -e "$tmp/rejected.img"
done

# An unsupported second orphan must prevent publication of the first reclaim.
cp "$tmp/unlinked.img" "$tmp/bad-fork.img"
printf '\004' | dd of="$tmp/bad-fork.img" bs=1 seek=$((176 * 256 + 5)) conv=notrunc status=none
if "$check" --reclaim-unlinked --replay "$tmp/rejected.img" "$tmp/bad-fork.img" > "$tmp/out" 2> "$tmp/err"; then
        exit 1
fi
grep -F 'unsupported unlinked inode forks or flags' "$tmp/err"
test ! -e "$tmp/rejected.img"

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


# Finalization completes both recovery passes and makes a clean output copy.
for kind in unlinked-chunks unlinked-chunks-wrap; do
        "$fixture" "$tmp/$kind-finalize.img" "$kind"
        "$check" --finalize --check-unlinked --replay "$tmp/$kind-clean.img" "$tmp/$kind-finalize.img" > "$tmp/out"
        grep -Fx 'reclaimed: chains=1 inodes=2' "$tmp/out"
        grep -Fx 'unlinked: chains=0 inodes=0' "$tmp/out"
        case $kind in
        unlinked-chunks) head=1:4 ;;
        unlinked-chunks-wrap) head=2:1 ;;
        esac
        grep -Fx "finalized: head=$head" "$tmp/out"
        "$check" --check-unlinked "$tmp/$kind-clean.img" > "$tmp/out"
        grep -Fx "clean: head=$head" "$tmp/out"
        grep -Fx 'unlinked: chains=0 inodes=0' "$tmp/out"
        test "$(read_be32 "$tmp/$kind-clean.img" 132)" = 0
        test "$(read_be32 "$tmp/$kind-clean.img" 140)" = 0
        test "$(read_be32 "$tmp/$kind-clean.img" 148)" = 15
        "$check" --finalize --replay "$tmp/$kind-clean-copy.img" "$tmp/$kind-clean.img" > "$tmp/out"
        cmp "$tmp/$kind-clean.img" "$tmp/$kind-clean-copy.img"
done
if "$check" --finalize --replay "$tmp/rejected.img" "$tmp/bad-fork.img" > "$tmp/out" 2> "$tmp/err"; then
        exit 1
fi
grep -F 'unsupported unlinked inode forks or flags' "$tmp/err"
test ! -e "$tmp/rejected.img"


# A pending EFI is completed even when --apply-intents is omitted.
cp "$tmp/free-lazy.img" "$tmp/pending-finalize.img"
printf '\001\000' | dd of="$tmp/pending-finalize.img" bs=1 seek=104 conv=notrunc status=none
printf '\004' | dd of="$tmp/pending-finalize.img" bs=1 seek=123 conv=notrunc status=none
dd if=/dev/zero bs=256 count=1 status=none | tr '\000' '\377' |
    dd of="$tmp/pending-finalize.img" bs=1 seek=$((1024 + 40)) conv=notrunc status=none
"$check" --finalize --replay "$tmp/pending-clean.img" "$tmp/pending-finalize.img" > "$tmp/out"
grep -Fx 'extent-free replay: intents=1 extents=2 blocks=4' "$tmp/out"
"$check" "$tmp/pending-clean.img" > "$tmp/out"
grep -Fx 'clean: head=1:4' "$tmp/out"
test "$(read_be32 "$tmp/pending-clean.img" 148)" = 10

# Encode a completion checkpoint, including a wrap with an extended cycle header.
for kind in encoded-checkpoint encoded-extended encoded-clean; do
        "$fixture" "$tmp/$kind.img" "$kind"
        "$check" --check-intents --replay "$tmp/$kind-out.img" "$tmp/$kind.img" > "$tmp/out"
        case $kind in
        encoded-checkpoint) head='dirty: tail=1:29 head=2:2'; sector=48; blocks=1 ;;
        encoded-extended) head='dirty: tail=1:112 head=2:72'; sector=168; blocks=72 ;;
        encoded-clean) head='clean: head=2:4'; sector=48; blocks=0 ;;
        esac
        grep -Fx "$head" "$tmp/out"
        cp "$tmp/$kind.img" "$tmp/expected.img"
        if [ "$blocks" -ne 0 ]; then
                grep -Fx 'extent-free: matched=1 unmatched-completions=0 pending=0' "$tmp/out"
                dd if=/dev/zero bs=512 count="$blocks" status=none | tr '\000' r |
                    dd of="$tmp/expected.img" bs=512 seek="$sector" conv=notrunc status=none
        fi
        cmp "$tmp/expected.img" "$tmp/$kind-out.img"
done
printf '\377' | dd of="$tmp/encoded-extended.img" bs=1 seek=$((4096 + 121 * 512 + 4)) conv=notrunc status=none
if "$check" --replay "$tmp/rejected.img" "$tmp/encoded-extended.img" > "$tmp/out" 2> "$tmp/err"; then
        exit 1
fi
grep -F 'invalid cycle stamp or checksum' "$tmp/err"
test ! -e "$tmp/rejected.img"
