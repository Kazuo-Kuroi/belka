#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-17
# SPDX-License-Identifier: MIT

set -eu
out=$1
test_prog=$2
xorriso=${XORRISO:-xorriso}
fixture=$(mktemp -d)
trap 'rm -rf "$fixture"' EXIT
mkdir -p "$out" "$fixture/rr/a/b/c/d/e/f/g/h/i/j" "$fixture/rr/many" "$fixture/plain"
rr=$fixture/rr

# Pad and patch a Level 3 image so the last section is physically separate.
# The primary volume descriptor is the first descriptor in this fixture.
u8()
{
        od -An -tu1 -j "$1" -N 1 "$image"
}

le32()
(
        set -- $(od -An -tu1 -j "$1" -N 4 "$image")
        test "$#" -eq 4
        printf '%s\n' "$(($1 | $2 << 8 | $3 << 16 | $4 << 24))"
)

dual32()
(
        set -- "$(($1 & 255))" "$(($1 >> 8 & 255))" \
            "$(($1 >> 16 & 255))" "$(($1 >> 24 & 255))"
        for byte in "$1" "$2" "$3" "$4" "$4" "$3" "$2" "$1"; do
                printf "\\$(printf '%03o' "$byte")"
        done
)

move_last_section()
{
        image=$1
        layout=$(LC_ALL=C "$xorriso" -indev "$image" \
            -find / -name 'Large File.bin' -exec report_lba --)
        set -- $(printf '%s\n' "$layout" | awk -F, '
            /^File data lba:/ { start = $2; blocks = $3; count++ }
            END { if (count != 2) exit 1; print start + 0, blocks + 0 }')
        test "$#" -eq 2
        old=$1
        blocks=$2
        pvd=$((16 * 2048))
        pos=$(($(le32 "$((pvd + 158))") * 2048))
        end=$((pos + $(le32 "$((pvd + 166))")))
        new=$(($(wc -c < "$image") / 2048 + 1))
        volume=$((new + blocks))

        dd if="$image" of="$fixture/section" bs=2048 skip="$old" \
            count="$blocks" status=none
        dd if="$fixture/section" of="$image" bs=2048 seek="$new" \
            conv=notrunc status=none
        dual32 "$volume" | dd of="$image" bs=1 seek="$((pvd + 80))" \
            conv=notrunc status=none
        fixed=0
        while [ "$pos" -lt "$end" ]; do
                len=$(u8 "$pos")
                if [ "$len" -eq 0 ]; then
                        pos=$(((pos / 2048 + 1) * 2048))
                        continue
                fi
                if [ "$(le32 "$((pos + 2))")" -eq "$old" ]; then
                        dual32 "$new" | dd of="$image" bs=1 seek="$((pos + 2))" \
                            conv=notrunc status=none
                        fixed=$((fixed + 1))
                fi
                pos=$((pos + len))
        done
        # Both hard-link names must refer to the moved section.
        test "$fixed" -eq 2
        truncate -s "$(((volume + 1) / 2 * 4096))" "$image"
}

dd if=/dev/zero of="$rr/Mixed Case.txt" bs=4096 count=2 status=none
printf X >> "$rr/Mixed Case.txt"
TZ=UTC touch -t 202311142213.20 "$rr/Mixed Case.txt"
chmod 4640 "$rr/Mixed Case.txt"
ln "$rr/Mixed Case.txt" "$rr/Hard Link.txt"
ln -s "Mixed Case.txt" "$rr/relative"
ln -s /absolute/path "$rr/absolute"
longdir=$(printf '%0245d' 0 | tr 0 n)
longfile=$(printf '%0245d' 0 | tr 0 m)
mkdir "$rr/$longdir"
printf 'long name\n' > "$rr/$longdir/$longfile"
ln -s "$longdir/$longfile" "$rr/longlink"
printf 'deep leaf\n' > "$rr/a/b/c/d/e/f/g/h/i/j/leaf"
for i in $(seq 1 96); do
        : > "$rr/many/entry-$i-with-a-long-name"
done
cp "$test_prog" "$rr/isotest"

large="$rr/Large File.bin"
truncate -s 4294975489 "$large"
printf 'HEAD' | dd of="$large" conv=notrunc status=none
printf 'ABCDEFGH' | dd of="$large" bs=1 seek=4294965244 conv=notrunc status=none
printf 'HIGH' | dd of="$large" bs=1 seek=4294967296 conv=notrunc status=none
printf 'END' | dd of="$large" bs=1 seek=4294975486 conv=notrunc status=none
ln "$large" "$rr/Large Hard Link.bin"

printf 'plain ISO\n' > "$fixture/plain/PLAIN.TXT"
"$xorriso" -as mkisofs --norock -o "$out/plain.iso" "$fixture/plain"
# Preserve holes in the output image as xorriso streams the 4 GiB file.
mkfifo "$fixture/stream"
TZ=UTC "$xorriso" -as mkisofs -iso-level 3 -R --hardlinks -uid 123 -gid 234 \
    -rr_reloc_dir RR_MOVED -o - "$rr" > "$fixture/stream" &
writer=$!
dd if="$fixture/stream" of="$out/rock.iso" bs=1M iflag=fullblock \
    conv=sparse status=none
wait "$writer"
cp --sparse=always "$out/rock.iso" "$out/rock-4k.iso"
move_last_section "$out/rock-4k.iso"
cp "$out/plain.iso" "$out/bad.iso"
# Flip one byte of the PVD volume size's big-endian half.
printf '\377' | dd of="$out/bad.iso" bs=1 seek=$((16 * 2048 + 84)) \
    conv=notrunc status=none
