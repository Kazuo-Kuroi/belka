#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-21
# SPDX-License-Identifier: MIT
#
# Divide a root tree into filesets (tools/filesets), and give the tree
# their manifests as /var/adm/sysinstall/NAME, by which sysinstall knows
# what is installed. With -R, also write them as a release, for
# sysinstall to install from (usr/sbin/sysinstall/release.c): all but
# release.sig, which signify makes with the release key:
#
#   signify -S -s SECRET-KEY -m release -x release.sig
#
# tools/mkroot.sh runs it, under fakeroot(1), as the last thing it does
# to the tree, so owners and modes are the image's.
#
# Each file of tools/filesets is a fileset:
#
#   title TEXT, license TEXT    what it is
#   essential                   it cannot be deleted
#   requires NAME               a fileset it needs
#   config GLOB, state GLOB     of its files: those the administrator
#                               changes, and those that are only ever
#                               made if missing; the first GLOB counts
#   files                       the rest is the files, a path or a GLOB
#                               on each line
#
# In a GLOB, "*" is any part of a name and "**" any part of a path. A
# file is the fileset's that names it; else the one's whose GLOB says
# the most before its first "*". It is an error for a file to be no
# fileset's, or two's. "none" lists what is in no fileset. A directory
# comes with the files in it; only an empty one needs a fileset.
# A fileset with no file in the tree is left out.
#
# usage: mkfilesets.sh [-R dir] lists tree release build
#

set -eu
LC_ALL=C
export LC_ALL

out=
if [ "${1-}" = -R ]; then
        out=$2
        shift 2
fi
if [ $# -ne 4 ]; then
        echo "usage: $0 [-R dir] lists tree release build" >&2
        exit 1
fi
lists=$1
tree=$2
release=$3
build=$4

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
tab=$(printf '\t')

(cd "$tree" && find . -mindepth 1 \
    -printf '%P\t%y\t%m\t%U\t%G\t%s\t%i\t%l\n') |
    sort -t "$tab" -k 1,1 > "$work/tree"
(cd "$tree" && find . -type f -print0 | xargs -0 sha256sum) |
    sed 's,^\\*\([0-9a-f]*\) [ *]\./,\1 ,' > "$work/hashes"
if grep -q '[ \\]' "$work/tree"; then
        echo "$0: names with blanks or backslashes:" >&2
        grep '[ \\]' "$work/tree" >&2
        exit 1
fi

mkdir "$work/out"
awk -F '\t' -v out="$work/out" -v release="$release" -v build="$build" '
function fail(what) {
        print "mkfilesets: " what > "/dev/stderr"
        bad = 1
}
# A GLOB as a regular expression.
function regex(glob,    i, c, re) {
        re = "^"
        for (i = 1; i <= length(glob); i++) {
                c = substr(glob, i, 1)
                if (c == "*" && substr(glob, i + 1, 1) == "*") {
                        re = re ".*"
                        i++
                } else if (c == "*")
                        re = re "[^/]*"
                else if (c ~ /[A-Za-z0-9_\/-]/)
                        re = re c
                else
                        re = re "[" c "]"
        }
        return re "$"
}
function owner(path,    i, best, len) {
        if (path in exact)
                return exact[path]
        best = ""
        len = -1
        for (i = 1; i <= nglobs; i++) {
                if (globlen[i] < len || path !~ globre[i])
                        continue
                if (globlen[i] == len && best != globset[i])
                        fail(path ": both " best " and " globset[i])
                best = globset[i]
                len = globlen[i]
        }
        return best
}
function kind(set, path,    i) {
        for (i = 1; i <= nkinds; i++)
                if (kindset[i] == set && path ~ kindre[i])
                        return kindis[i]
        return "f"
}
FILENAME != file {
        file = FILENAME
        nfile++
        if (nfile > 2) {
                set = file
                sub(/.*\//, "", set)
                sets[++nsets] = set
                body = 0
        }
}
nfile == 1 {                    # the hashes
        hash[substr($0, 66)] = substr($0, 1, 64)
        next
}
nfile == 2 {                    # the tree
        path[++n] = $1
        type[$1] = $2
        mode[$1] = $3
        uid[$1] = $4
        gid[$1] = $5
        size[$1] = $6
        inode[$1] = $7
        target[$1] = $8
        next
}
/^#/ || /^$/ { next }
!body && $0 == "files" { body = 1; next }
!body {
        word = $0
        sub(/ .*/, "", word)
        rest = substr($0, length(word) + 2)
        if (word == "config" || word == "state") {
                kindset[++nkinds] = set
                kindre[nkinds] = regex(rest)
                kindis[nkinds] = word == "config" ? "c" : "s"
        } else
                head[set] = head[set] $0 "\n"
        next
}
/\*/ {
        globset[++nglobs] = set
        globre[nglobs] = regex($0)
        globlen[nglobs] = index($0, "*") - 1
        next
}
{
        if ($0 in exact)
                fail($0 ": both " exact[$0] " and " set)
        exact[$0] = set
}
END {
        # Whose each file is, and the directories that come with it.
        for (i = 1; i <= n; i++) {
                p = path[i]
                if (type[p] == "d")
                        continue
                if ((set = own[p] = owner(p)) == "") {
                        fail(p ": in no fileset")
                        continue
                }
                # Tests are links to programs, which own the file.
                if (set == "none")
                        continue
                has[set] = 1
                if (type[p] == "f") {
                        if (!(inode[p] in first))
                                first[inode[p]] = p
                        else if (own[first[inode[p]]] != set)
                                fail(p ": a link into " own[first[inode[p]]])
                } else if (type[p] != "l")
                        fail(p ": not a file, a link or a directory")
                for (d = p; sub(/\/[^\/]*$/, "", d);) {
                        need[set, d] = 1
                        full[d] = 1
                }
        }
        for (i = n; i > 0; i--) {
                p = path[i]
                if (type[p] != "d" || p in full)
                        continue
                if ((set = owner(p)) == "") {
                        fail(p ": in no fileset")
                        continue
                }
                for (d = p; d != "";) {
                        need[set, d] = 1
                        full[d] = 1
                        if (!sub(/\/[^\/]*$/, "", d))
                                d = ""
                }
        }
        if (bad)
                exit 1
        for (s = 1; s <= nsets; s++) {
                set = sets[s]
                if (set == "none" || !has[set])
                        continue
                f = out "/" set ".manifest"
                l = out "/" set ".files"
                printf "belka-fileset 1\nname %s\nrelease %s\nbuild %s\n" \
                    "arch amd64\n%sentries\n", set, release, build, \
                    head[set] > f
                for (i = 1; i <= n; i++) {
                        p = path[i]
                        if (type[p] == "d") {
                                if (!((set, p) in need))
                                        continue
                                printf "d %04d %s %s %s\n", mode[p], uid[p], \
                                    gid[p], p > f
                        } else if (own[p] != set)
                                continue
                        else if (type[p] == "l")
                                printf "l %s %s\n", target[p], p > f
                        else if (first[inode[p]] != p)
                                printf "h %s %s\n", first[inode[p]], p > f
                        else {
                                if (!(p in hash)) {
                                        fail(p ": no hash")
                                        exit 1
                                }
                                printf "%s %04d %s %s %s %s %s\n", \
                                    kind(set, p), mode[p], uid[p], gid[p], \
                                    size[p], hash[p], p > f
                        }
                        print p > l
                }
                close(f)
                close(l)
                print set > (out "/sets")
        }
}' "$work/hashes" "$work/tree" $(ls "$lists"/* | grep -v '\.md$')

mkdir -p "$tree/var/adm/sysinstall"
while read -r set; do
        cp "$work/out/$set.manifest" "$tree/var/adm/sysinstall/$set"
done < "$work/out/sets"
chmod 0755 "$tree/var/adm/sysinstall"
chmod 0644 "$tree/var/adm/sysinstall/"*
chown -R 0:0 "$tree/var/adm/sysinstall"

[ -n "$out" ] || exit 0
mkdir -p "$out"
printf 'belka-release 1\nrelease %s\nbuild %s\n' "$release" "$build" \
    > "$work/release"
while read -r set; do
        cp "$work/out/$set.manifest" "$out/$set.manifest"
        (cd "$tree" && tar --format=gnu --no-recursion --numeric-owner \
            -cf - -T "$work/out/$set.files") |
            zstd -q -f -T0 "-${ZSTD_LEVEL:-19}" -o "$out/$set.tar.zst"
        printf 'fileset %s %s %s %s\n' "$set" \
            "$(sha256sum < "$out/$set.manifest" | cut -d ' ' -f 1)" \
            "$(wc -c < "$out/$set.tar.zst")" \
            "$(sha256sum < "$out/$set.tar.zst" | cut -d ' ' -f 1)" \
            >> "$work/release"
done < "$work/out/sets"
mv "$work/release" "$out/release"
rm -f "$out/release.sig"
