# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-21
# SPDX-License-Identifier: MIT
#
# sysinstall, part of utiltest.sh, which defines check, status and $work:
# small filesets of its own, under /usr/tests/si and /etc/sitest*, put
# in releases, installed, damaged, upgraded, taken back and deleted;
# releases that were tampered with; and changes cut short. The real
# filesets, and a change across a restart, are tools/sysinstall-test.sh's.

sd=$work/sysinstall
mkdir -p "$sd"
cd "$sd"
rel=$sd/rel
db=/var/adm/sysinstall
have=$(sed -n 's/^build //p' $db/world)

sha() { xbps-digest "$1"; }

# entry TREE PATH: its line of a manifest. Links are made by hand.
entry() {
        set -- "$1" "$2" "$(stat -f '%Mp%Lp' "$1/$2")" "$(stat -f '%z' "$1/$2")"
        if [ -d "$1/$2" ]; then
                printf 'd %s 0 0 %s\n' "$3" "$2"
        else
                case $2 in
                etc/*)  k=c ;;
                *)      k=f ;;
                esac
                printf '%s %s 0 0 %s %s %s\n' $k "$3" "$4" "$(sha "$1/$2")" "$2"
        fi
}

# mkset NAME [REQUIRES]: the fileset NAME of the tree NAME.d, with the
# lines of NAME.links, in the release being made.
mkset() {
        need=${2:-}
        {
                printf 'belka-fileset 1\nname %s\nrelease test\nbuild %s\n' "$1" "$build"
                printf 'arch %s\ntitle A test\nlicense MIT\n%sentries\n' "$(uname -m)" \
                    "${need:+requires $need
}"
                {
                        (cd "$1.d" && find . -mindepth 1 | sed 's,^\./,,') |
                            while read -r p; do entry "$1.d" "$p"; done
                        [ ! -f "$1.links" ] || cat "$1.links"
                } | awk '{ print $NF "\t" $0 }' | LC_ALL=C sort -t "$(printf '\t')" -k 1,1 | cut -f 2-
        } > "$rel/$1.manifest"
        (cd "$1.d" && find . -mindepth 1 -type f | sed 's,^\./,,' | bsdtar -cf - -T -) |
            zstd -q -f -o "$rel/$1.tar.zst"
        printf 'fileset %s %s %s %s\n' "$1" "$(sha "$rel/$1.manifest")" \
            "$(stat -f %z "$rel/$1.tar.zst")" "$(sha "$rel/$1.tar.zst")" >> "$rel/release"
}
# mkrel BUILD: start a release; signrel ends it.
mkrel() {
        build=$1
        rm -rf "$rel"
        mkdir "$rel"
        printf 'belka-release 1\nrelease test\nbuild %s\n' "$build" > "$rel/release"
}
signrel() { signify -S -s si.sec -m "$rel/release" -x "$rel/release.sig"; }
both() { mkset sitest world; mkset sitest2 sitest; signrel; }
si_none() { [ ! -e /usr/tests/si ] && [ ! -e $db/sitest ] && [ ! -e /var/adm/staging ]; }
# si_refused NAME WORDS COMMAND...: it fails, saying WORDS.
si_refused() {
        name=$1
        words=$2
        shift 2
        got=$("$@" 2>&1)
        st=$?
        if [ "$st" -eq 1 ] && echo "$got" | grep -F "$words" > /dev/null; then
                pass=$((pass + 1))
        else
                fail=$((fail + 1))
                echo "utiltest: FAIL $name: status $st, want [$words], got [$got]"
        fi
}

mkdir -p sitest.d/usr/tests/si/dir sitest.d/usr/tests/si/many sitest.d/etc sitest2.d/usr/tests/si/two
echo one > sitest.d/usr/tests/si/file
echo set-user-ID > sitest.d/usr/tests/si/suid
echo deep > sitest.d/usr/tests/si/dir/deep
echo gone > sitest.d/usr/tests/si/dir/gone
echo default > sitest.d/etc/sitest.conf
echo default > sitest.d/etc/sitest.kept
echo theirs > sitest.d/etc/sitest.theirs
echo two > sitest2.d/usr/tests/si/two/file
i=0
while [ $i -lt 150 ]; do
        echo "file $i" > sitest.d/usr/tests/si/many/$i
        i=$((i + 1))
done
find sitest.d sitest2.d -type d -exec chmod 755 {} +
find sitest.d sitest2.d -type f -exec chmod 644 {} +
chmod 4555 sitest.d/usr/tests/si/suid
chmod 750 sitest.d/usr/tests/si/dir
# The parents are world's, with its modes; these must be the same.
cat > sitest.links <<'EOT'
h usr/tests/si/file usr/tests/si/hard
l dir/deep usr/tests/si/soft
EOT

signify -G -n -p si.pub -s si.sec
mkrel "$have"
both

check "sysinstall: what is installed" "world" sh -c "sysinstall -l | awk '\$2 == \"world\" { print \$2 }'"
check "sysinstall -v, a fileset" "" sysinstall -v world
si_refused "sysinstall: an unknown key" "sysinstall/keys" sysinstall -i -r "$rel" sitest
cp si.pub /usr/share/sysinstall/keys/si.pub
echo "# x" >> "$rel/release"
si_refused "sysinstall: a changed release" "not signed by a key" sysinstall -i -r "$rel" sitest
mkrel "$have"; both
echo "f 0644 0 0 1 $(sha si.pub) usr/tests/si/zzz" >> "$rel/sitest.manifest"
si_refused "sysinstall: a changed manifest" "its hash is wrong" sysinstall -i -r "$rel" sitest
mkrel "$have"; both
echo x >> "$rel/sitest.tar.zst"
si_refused "sysinstall: a changed archive" "its hash is wrong" sysinstall -i -r "$rel" sitest
rm "$rel/release.sig"
si_refused "sysinstall: no signature" "release.sig" sysinstall -i -r "$rel" sitest
si_refused "sysinstall: https" "needs no https" sysinstall -i -r https://127.0.0.1/ sitest
si_refused "sysinstall: no release" "give one with -r" sysinstall -i sitest
# A signed manifest that lies about its archive, and one that climbs out.
mkrel "$have"
echo other > other
mkset sitest world
sed "s/$(sha sitest.d/usr/tests/si/dir/deep)/$(sha other)/" "$rel/sitest.manifest" > m
mv m "$rel/sitest.manifest"
sed "s/^\(fileset sitest\) [0-9a-f]*/\1 $(sha "$rel/sitest.manifest")/" "$rel/release" > r
mv r "$rel/release"; signrel
si_refused "sysinstall: a wrong file" "is not the manifest's" sysinstall -i -r "$rel" sitest
for bad in ../out /abs usr/./x usr//x; do
        mkrel "$have"
        mkset sitest world
        printf 'l x %s\n' "$bad" >> "$rel/sitest.manifest"
        sed "s/^\(fileset sitest\) [0-9a-f]*/\1 $(sha "$rel/sitest.manifest")/" "$rel/release" > r
        mv r "$rel/release"; signrel
        si_refused "sysinstall: the path $bad" "a bad entry" sysinstall -i -r "$rel" sitest
done
status "sysinstall: nothing came of those" 0 si_none

# Installing.
mkrel "$have"; both
si_refused "sysinstall: no such fileset" "no fileset nosuch" sysinstall -i -r "$rel" nosuch
mkdir -p /usr/tests/si
echo mine > /usr/tests/si/file
si_refused "sysinstall: a file in the way" "/usr/tests/si/file is there already" sysinstall -i -r "$rel" sitest
rm -r /usr/tests/si
echo mine > /etc/sitest.theirs
status "sysinstall -i, with what it needs" 0 sysinstall -i -r "$rel" sitest2
check "sysinstall: its files" "one two deep" sh -c 'echo $(cat /usr/tests/si/file /usr/tests/si/two/file /usr/tests/si/soft)'
check "sysinstall: modes" "4555 0750 0644" sh -c 'echo $(stat -f %Mp%Lp /usr/tests/si/suid /usr/tests/si/dir /usr/tests/si/file)'
status "sysinstall: a hard link" 0 test /usr/tests/si/hard -ef /usr/tests/si/file
check "sysinstall: a file of theirs in /etc" "mine theirs" sh -c 'echo $(cat /etc/sitest.theirs /etc/sitest.theirs.new)'
check "sysinstall -v" "" sysinstall -v sitest sitest2
check "sysinstall -l -r" "i sitest i sitest2" sh -c "echo \$(sysinstall -l -r '$rel' | awk '\$2 ~ /^sitest/ { print \$1, \$2 }')"
si_refused "sysinstall: installed twice" "installed already" sysinstall -i -r "$rel" sitest
check "sysinstall -u, the same" "nothing to change" sysinstall -u -r "$rel" sitest
si_refused "sysinstall: a needed one stays" "sitest2 needs sitest" sysinstall -d sitest
si_refused "sysinstall: world stays" "essential" sysinstall -d world
si_refused "sysinstall: not installed" "not installed" sysinstall -d nosuch
status "sysinstall: usage" 2 sysinstall -i -d sitest

# Damage, found and put right.
echo damage >> /usr/tests/si/dir/deep
chmod 600 /usr/tests/si/file
rm /usr/tests/si/many/7
status "sysinstall -v, damage" 1 sysinstall -v sitest
check "sysinstall -v, what" "/usr/tests/si/dir/deep: changed /usr/tests/si/file: another mode /usr/tests/si/many/7: missing" \
    sh -c 'echo $(sysinstall -v sitest)'
status "sysinstall -u repairs" 0 sysinstall -u -r "$rel" sitest
status "sysinstall -a" 0 sysinstall -a
check "sysinstall: repaired" "" sysinstall -v sitest
status "sysinstall: links kept" 0 test /usr/tests/si/hard -ef /usr/tests/si/file

# An upgrade: changed, new and gone; configuration three ways.
echo edited > /etc/sitest.conf
rm /etc/sitest.kept
echo one-b > sitest.d/usr/tests/si/file
rm sitest.d/usr/tests/si/dir/gone
mkdir sitest.d/usr/tests/si/newdir
echo new > sitest.d/usr/tests/si/newdir/new
chmod 755 sitest.d/usr/tests/si/newdir sitest.d/usr/tests/si/dir
echo default-b | tee sitest.d/etc/sitest.conf > sitest.d/etc/sitest.kept
echo theirs-b > sitest.d/etc/sitest.theirs
for i in 1 2 3 4 5 6 7 8 9; do echo "file $i b" > sitest.d/usr/tests/si/many/$i; done
mkdir old
cp "$rel"/* old/
# Too large for the shell's own arithmetic.
mkrel "$(echo "$have + 1" | bc)"
both
si_refused "sysinstall: a release without what it needs" "no fileset world" sysinstall -u -r "$rel" sitest2
mkrel "$(echo "$have + 1" | bc)"
mkset sitest
mkset sitest2 sitest
signrel
status "sysinstall -u" 0 sysinstall -u -r "$rel" sitest2
check "sysinstall: only staged" "one" cat /usr/tests/si/file
si_refused "sysinstall: one change at a time" "staged already" sysinstall -d sitest2
status "sysinstall -c" 0 sysinstall -c
si_refused "sysinstall -c, nothing" "nothing is staged" sysinstall -c
status "sysinstall -u again" 0 sysinstall -u -r "$rel" sitest2
status "sysinstall: made" 0 sysinstall -a
si_after() {
        [ -z "$(sysinstall -v sitest sitest2 | grep -v sitest.kept)" ] &&
            [ "$(cat /usr/tests/si/hard)" = one-b ] &&
            [ ! -e /usr/tests/si/dir/gone ] && [ -f /usr/tests/si/newdir/new ] &&
            [ "$(stat -f %Mp%Lp /usr/tests/si/dir)" = 0755 ] &&
            [ "$(cat /etc/sitest.conf)" = edited ] &&
            [ "$(cat /etc/sitest.conf.new)" = default-b ] && [ ! -e /etc/sitest.kept ]
}
si_before() {
        [ -z "$(sysinstall -v sitest sitest2 | grep -v sitest.kept)" ] &&
            [ "$(cat /usr/tests/si/hard)" = one ] &&
            [ -f /usr/tests/si/dir/gone ] && [ ! -e /usr/tests/si/newdir ] &&
            [ "$(stat -f %Mp%Lp /usr/tests/si/dir)" = 0750 ] &&
            [ "$(cat /etc/sitest.conf)" = edited ] && [ ! -e /etc/sitest.conf.new ]
}
status "sysinstall: upgraded" 0 si_after
status "sysinstall: the older is not newer" 1 sysinstall -u -r old sitest
status "sysinstall -b" 0 sysinstall -b
status "sysinstall: back" 0 sh -c "sysinstall -c && sysinstall -b && sysinstall -a"
status "sysinstall: as it was" 0 si_before
status "sysinstall -b, forward" 0 sh -c "sysinstall -b && sysinstall -a"
status "sysinstall: upgraded again" 0 si_after

# Cut short at any place, a change is finished by the next run, and can be
# undone: both ways, at each place until there is none left to cut at.
cut=0
places=1
while [ $places -le 400 ]; do
        sysinstall -b > /dev/null
        SYSINSTALL_CUT=$places sysinstall -a > /dev/null 2>&1
        st=$?
        if [ $st -eq 9 ]; then
                cut=$((cut + 1))
                [ ! -e /var/adm/staging/state ] || sysinstall -a > /dev/null 2>&1 || break
        elif [ $st -ne 0 ]; then
                break
        fi
        if [ $((places % 2)) -eq 1 ]; then si_before; else si_after; fi || break
        [ $st -ne 0 ] || [ $((places % 2)) -eq 1 ] || break
        places=$((places + 1))
done
status "sysinstall: cut short at place $places" 0 test "$st" -eq 0 -a $cut -gt 40
status "sysinstall: as after no cut" 0 si_after
echo "utiltest: sysinstall: cut short at $cut places"

# By HTTP, from the server xbps.sh has.
if [ -f "$xd/httpd.sh" ]; then
        (cd "$rel" && exec tcpserver -q -H -R -l 0 127.0.0.1 8098 sh "$xd/httpd.sh") &
        httpd=$!
        sleep 1
        status "sysinstall: deleted, for HTTP" 0 sysinstall -d sitest2
        si_refused "sysinstall: back past a deletion" "was installed, deleted or changed since" sysinstall -b
        status "sysinstall: HTTP" 0 sysinstall -i -r http://127.0.0.1:8098 sitest2
        check "sysinstall: by HTTP" "" sysinstall -v sitest2
        si_refused "sysinstall: HTTP, not there" "http://127.0.0.1:8098/none/release" \
            sysinstall -i -r http://127.0.0.1:8098/none nosuch
        kill $httpd
        wait $httpd 2>/dev/null
fi

# Deleting: what was changed in /etc stays, and nothing else.
echo stray > /usr/tests/si/dir/stray
status "sysinstall -d" 0 sysinstall -d sitest2 sitest
check "sysinstall: what stays" "/etc/sitest.conf /etc/sitest.conf.new /etc/sitest.theirs /etc/sitest.theirs.new /usr/tests/si /usr/tests/si/dir /usr/tests/si/dir/stray" \
    sh -c 'echo $(ls -d /etc/sitest* && find /usr/tests/si)'
check "sysinstall: world is untouched" "" sysinstall -v
rm -rf /usr/tests/si /etc/sitest.conf /etc/sitest.conf.new /etc/sitest.theirs /etc/sitest.theirs.new
rm -rf /var/adm/previous
rm -f /usr/share/sysinstall/keys/si.pub
