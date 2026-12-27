# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-20
# SPDX-License-Identifier: MIT
#
# xbps, part of utiltest.sh, which defines check, status and $work:
# packages made, indexed, installed under /opt from a local repository,
# checked, updated and removed; and files fetched, over HTTP from
# tcpserver on the loopback, where a repository is used only if it is
# signed by a trusted key.

xd=$work/xbps
repo=$xd/repo
mkdir -p "$repo" "$xd/get"
cd "$xd"

# mkpkg PKGVER TEXT [OPTION...]: the package hello or its library.
mkpkg() {
        pkgver=$1
        text=$2
        shift 2
        name=${pkgver%-*}
        mkdir -p "$xd/$pkgver/opt/bin" "$xd/$pkgver/etc/opt/$name"
        printf '#!/bin/sh\necho "%s"\n' "$text" > "$xd/$pkgver/opt/bin/$name"
        chmod 755 "$xd/$pkgver/opt/bin/$name"
        echo "text=$text" > "$xd/$pkgver/etc/opt/$name/$name.conf"
        [ "$name" = xbhello ] && [ "$pkgver" = xbhello-1.0_1 ] &&
            echo old > "$xd/$pkgver/opt/bin/$name-old"
        # Run in the root directory, with ACTION PKGNAME VERSION.
        printf '#!/bin/sh\n[ "$1" = post ] && echo "$2 $3" > var/opt/xbhello.ran\nexit 0\n' \
            > "$xd/$pkgver/INSTALL"
        (cd "$repo" && xbps-create -q -A noarch -n "$pkgver" -s "A test, $text" \
            -F "/etc/opt/$name/$name.conf" "$@" "$xd/$pkgver")
}

check "xbps: the architecture" "$(uname -m)" xbps-uhelper arch
check "xbps: the system's directory" "/usr/share/xbps.d" xbps-uhelper getsystemdir
status "xbps: versions compared" 255 xbps-uhelper cmpver 1.9_1 1.10_1
printf abc > abc
check "xbps-digest" "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" xbps-digest abc

status "xbps-create" 0 mkpkg xblib-1.0_1 "the library"
status "xbps-create, with a dependency" 0 mkpkg xbhello-1.0_1 "hello, one" -D "xblib>=1.0_1"
status "xbps-rindex -a" 0 xbps-rindex -a "$repo"/xblib-1.0_1.noarch.xbps "$repo"/xbhello-1.0_1.noarch.xbps
check "xbps: a repository searched" "[-] xbhello-1.0_1 A test, hello, one
[-] xblib-1.0_1   A test, the library" sh -c "xbps-query -i --repository '$repo' -s 'A test' | sed 's/ *\$//'"

# Installed, with what it depends on, under /opt.
status "xbps-install" 0 xbps-install -i -R "$repo" -y xbhello
check "xbps: the package's program" "hello, one" /opt/bin/xbhello
check "xbps: its dependency's" "the library" /opt/bin/xblib
check "xbps: its INSTALL script ran" "xbhello 1.0_1" cat /var/opt/xbhello.ran
check "xbps: installed packages" "ii xbhello-1.0_1 A test, hello, one
ii xblib-1.0_1 A test, the library" sh -c "xbps-query -l | grep 'A test' | sed 's/  */ /g; s/ *\$//'"
check "xbps: the one asked for" "xbhello-1.0_1" xbps-query -m
check "xbps: a file's package" "xbhello-1.0_1: /opt/bin/xbhello (regular file)" xbps-query -o /opt/bin/xbhello
check "xbps: dependencies" "xblib>=1.0_1" xbps-query -x xbhello
status "xbps: its database under /var/opt" 0 test -f /var/opt/xbps/pkgdb-0.38.plist
status "xbps: none under /var/db" 1 test -e /var/db/xbps
status "xbps-pkgdb" 0 xbps-pkgdb -a
echo changed >> /opt/bin/xblib
status "xbps-pkgdb: a changed file" 1 xbps-pkgdb xblib
status "xbps-install -f puts it back" 0 xbps-install -i -R "$repo" -f -y xblib
status "xbps-pkgdb: as it was" 0 xbps-pkgdb -a
status "xbps-remove: what another needs" 19 xbps-remove -y xblib

# Updated: a changed configuration file is kept, a file gone from the
# package goes.
echo "text=mine" > /etc/opt/xbhello/xbhello.conf
status "xbps: a new version" 0 sh -c "test -f /opt/bin/xbhello-old"
status "xbps-create, the new version" 0 mkpkg xbhello-1.1_1 "hello, two" -D "xblib>=1.0_1"
status "xbps-rindex, the new version" 0 xbps-rindex -a "$repo"/xbhello-1.1_1.noarch.xbps
status "xbps-install -u" 0 xbps-install -i -R "$repo" -u -y
check "xbps: the new program" "hello, two" /opt/bin/xbhello
status "xbps: the old file gone" 1 test -e /opt/bin/xbhello-old
check "xbps: a changed configuration kept" "text=mine" cat /etc/opt/xbhello/xbhello.conf

# A package that isn't the one indexed is refused.
cp "$repo"/xblib-1.0_1.noarch.xbps kept.xbps
cp "$repo"/xbhello-1.1_1.noarch.xbps "$repo"/xblib-1.0_1.noarch.xbps
status "xbps-remove -R" 0 xbps-remove -R -y xbhello
status "xbps: another package's file refused" 0 sh -c "! xbps-install -i -R '$repo' -y xblib && ! test -e /opt/bin/xblib"
cp kept.xbps "$repo"/xblib-1.0_1.noarch.xbps
status "xbps: both removed" 1 sh -c "test -e /opt/bin/xbhello || test -e /opt/bin/xblib"

# The base's parts are packages that are always installed as they are:
# they satisfy what a package needs, and nothing changes them. base_same
# checks that after what came before, none is in the database's file.
rel=$(uname -r)
mainrepo=$repo
repo=$xd/baserepo
mkdir "$repo"
world=world-${rel}_1
base_same() {
        check "xbps: the base after $1" "$world" xbps-query -p pkgver world
        status "xbps: not in the file after $1" 1 grep -q '<key>world</key>' /var/opt/xbps/pkgdb-0.38.plist
}
check "xbps: the base is shown" "ii $world Belka: libc, shells, utilities and services" \
    sh -c "xbps-query -l | grep ' world-' | sed 's/  */ /g; s/ *\$//'"
check "xbps: its libraries are all named" "$(cd /usr/lib64 && ls -d *.so.[0-9] | grep -v '^ld\.so')" \
    sh -c "xbps-query -p shlib-provides world | tr ' ' '\n' | sort"
[ ! -e /usr/share/xbps.d/base/compiler.plist ] ||
    check "xbps: the compiler's libraries are all named" \
    "$(cd /usr/lib64 && for l in *.so; do
        set -- $l.[0-9]; [ -e "$1" ] || echo $l; done)" \
    sh -c "xbps-query -p shlib-provides compiler | tr ' ' '\n' | sort"
check "xbps: the base is nobody's request" "" sh -c "xbps-query -m | sed -n '/world/p'"
status "xbps-create, needing the base" 0 mkpkg xbbase-1.0_1 "on the base" \
    -D "world>=$rel pkg-config>=2 make>=4" --shlib-requires "libc.so.1 libmagic.so.1"
status "xbps-create, needing a newer base" 0 mkpkg xbnewer-1.0_1 "too new" -D "world>=999"
status "xbps-create, needing a newer tool" 0 mkpkg xbtool-1.0_1 "too new" -D "make>=999"
status "xbps-create, needing an unknown library" 0 mkpkg xbshlib-1.0_1 "no library" \
    --shlib-requires "libnone.so.1"
status "xbps-create, named as the base" 0 mkpkg world-999_1 "not the base"
status "xbps-create, in place of the base" 0 mkpkg xbtake-1.0_1 "takes the base" \
    --replaces "world>=0" --provides "world-999_1"
status "xbps-rindex, for the base" 0 xbps-rindex -a "$repo"/xbbase-1.0_1.noarch.xbps \
    "$repo"/xbnewer-1.0_1.noarch.xbps "$repo"/xbtool-1.0_1.noarch.xbps \
    "$repo"/xbshlib-1.0_1.noarch.xbps "$repo"/world-999_1.noarch.xbps "$repo"/xbtake-1.0_1.noarch.xbps
status "xbps: the base satisfies a package" 0 xbps-install -i -R "$repo" -y xbbase
check "xbps: a package on the base" "on the base" /opt/bin/xbbase
base_same install
status "xbps: a newer base is not to be had" 19 xbps-install -i -R "$repo" -y xbnewer
status "xbps: nor a newer tool" 19 xbps-install -i -R "$repo" -y xbtool
status "xbps: nor an unknown library" 0 sh -c "! xbps-install -i -R '$repo' -y xbshlib && ! test -e /opt/bin/xbshlib"
status "xbps: the base is not updated" 0 xbps-install -i -R "$repo" -u -y
status "xbps: nor by its name" 0 xbps-install -i -R "$repo" -u -y world
base_same "an update"
status "xbps: nor by force" 1 xbps-install -i -R "$repo" -f -y world
status "xbps: the base is not removed" 1 xbps-remove -y world
status "xbps: nor with what needs it" 1 xbps-remove -R -y world
status "xbps: nor by force" 1 xbps-remove -F -y world
status "xbps: nor held" 1 xbps-pkgdb -m hold world
status "xbps: nor replaced" 0 sh -c "xbps-install -i -R '$repo' -y xbtake; ! test -e /opt/bin/world"
base_same "a replacement"
status "xbps: orphans" 0 xbps-remove -o -y
status "xbps: all is well" 0 xbps-pkgdb -a
status "xbps: what the base satisfied goes" 0 xbps-remove -y xbbase
[ ! -e /opt/bin/xbtake ] || xbps-remove -y xbtake > /dev/null
base_same remove
repo=$mainrepo
# A file that is not a part is passed over, and nothing else.
echo rubbish > /usr/share/xbps.d/base/xbbad.plist
sed 's/world-/other-/' /usr/share/xbps.d/base/world.plist > /usr/share/xbps.d/base/xbname.plist
check "xbps: bad parts reported" "2" sh -c "xbps-query -l 2>&1 >/dev/null | grep -c 'not a part of the base'"
rm -f /usr/share/xbps.d/base/xbbad.plist /usr/share/xbps.d/base/xbname.plist
check "xbps: nothing installed" "" sh -c "xbps-query -l | sed '/ Belka: /d'"
status "xbps: /opt itself stays" 0 test -d /opt/people

# HTTP, from the repository's directory, one request a connection.
cat > httpd.sh <<'EOF'
IFS=' ' read -r method path version
while read -r line; do
        [ "$line" = "$(printf '\r')" ] && break
done
if [ -f "./$path" ]; then
        printf 'HTTP/1.0 200 OK\r\nContent-Length: %d\r\n\r\n' $(wc -c < "./$path")
        [ "$method" = HEAD ] || cat "./$path"
else
        printf 'HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n\r\n'
fi
EOF
(cd "$repo" && exec tcpserver -q -H -R -l 0 127.0.0.1 8099 sh "$xd/httpd.sh") &
httpd=$!
sleep 1
url=http://127.0.0.1:8099
cd get
status "xbps-fetch: HTTP" 0 sh -c "xbps-fetch $url/xblib-1.0_1.noarch.xbps && cmp xblib-1.0_1.noarch.xbps ../kept.xbps"
status "xbps-fetch: no such file" 1 xbps-fetch $url/none
status "xbps-fetch: file" 0 sh -c "xbps-fetch -o f file://$xd/kept.xbps && cmp f ../kept.xbps"
check "xbps-fetch: https refused" "refused" sh -c "xbps-fetch https://127.0.0.1:8099/none 2>&1 | grep 'https is not supported' > /dev/null && echo refused"

# Signatures. refused NAME WORDS COMMAND...: the command fails, saying
# WORDS, and the package xblib is not installed after it.
refused() {
        name=$1
        words=$2
        shift 2
        got=$("$@" 2>&1)
        st=$?
        if [ "$st" -ne 0 ] && [ ! -e /opt/bin/xblib ] &&
            echo "$got" | grep -F "$words" > /dev/null; then
                pass=$((pass + 1))
        else
                fail=$((fail + 1))
                echo "utiltest: FAIL $name: status $st, want [$words], got [$got]"
        fi
}
# sync WORDS [ANSWER]: xbps-install -S says WORDS.
sync_says() {
        echo "${2:-}" | xbps-install -i -R "$url" -S 2>&1 | grep -F "$1" > /dev/null
}
cd "$xd"
index=$repo/$(uname -m)-repodata
xblib=$repo/xblib-1.0_1.noarch.xbps
hello=$repo/xbhello-1.1_1.noarch.xbps
cache=/var/opt/xbps/cache
kept=/var/opt/xbps/http___127_0_0_1_8099_
signify -G -n -p one.pub -s one.sec
signify -G -n -p two.pub -s two.sec

refused "xbps: an unsigned repository" "repodata.sig': Not Found" xbps-install -i -R $url -S -y xblib
echo forged > "$index.sig"
refused "xbps: a forged signature" "signature is not valid" xbps-install -i -R $url -S -y xblib
: > "$index.sig"
refused "xbps: an empty signature" "signature is not valid" xbps-install -i -R $url -S -y xblib
status "xbps-rindex: no key" 1 xbps-rindex -s "$repo"
status "xbps-rindex --sign-pkg" 0 xbps-rindex -S --privkey one.sec "$xblib" "$hello"
status "xbps-rindex --sign" 0 xbps-rindex -s --privkey one.sec --signedby test "$repo"
status "signify: xbps's signatures" 0 sh -c "signify -V -q -p one.pub -m $index && signify -V -q -p one.pub -m $xblib && signify -V -q -p $index.pub -m $hello"

# First use: the key is shown, and only a yes will do, -y or not.
refused "xbps: a new key, no answer" "its key is not trusted" sh -c "xbps-install -i -R $url -S -y xblib < /dev/null"
refused "xbps: a new key, refused" "its key is not trusted" sh -c "echo n | xbps-install -i -R $url -S -y xblib"
refused "xbps: a new key, with -M" "not trusted: see xbps-install -S" xbps-install -i -R $url -M -y xblib
status "xbps: the key itself is shown" 0 sync_says "Public key: $(tail -n 1 one.pub)" n
status "xbps: a new key, trusted" 0 sh -c "echo y | xbps-install -i -R $url -S -y xblib"
check "xbps: from a signed repository" "the library" /opt/bin/xblib
status "xbps: not asked again" 0 sh -c "xbps-install -i -R $url -S < /dev/null"
check "xbps: a repository's listing" "    2 $url (signed)" xbps-query -i --repository $url -L
status "xbps: with -M" 0 sh -c "xbps-query -i -M --repository $url -s xblib | grep xblib-1.0_1 > /dev/null"
xbps-remove -y xblib > /dev/null

# What is in the cache is checked again; so are packages as they come.
echo more >> $cache/xblib-1.0_1.noarch.xbps
refused "xbps: a changed package in the cache" "signature is not valid" xbps-install -i -R $url -y xblib
status "xbps: fetched again" 0 xbps-install -i -R $url -y xblib
xbps-remove -y xblib > /dev/null
xbps-remove -OO -y > /dev/null
cp "$xblib" kept.xbps
cp "$xblib.sig" kept.xbps.sig
echo more >> "$xblib"
refused "xbps: a changed package" "signature is not valid" xbps-install -i -R $url -y xblib
cp "$hello" "$xblib"
cp "$hello.sig" "$xblib.sig"
refused "xbps: another signed package in its place" "checksum does not match" xbps-install -i -R $url -y xblib
cp kept.xbps "$xblib"
cp kept.xbps.sig "$xblib.sig"

# The index: changed, an old one put back, and one by another key.
cp "$index" old
cp "$index.sig" old.sig
cp "$index.pub" old.pub
status "xbps-rindex -c signs again" 0 xbps-rindex -c --privkey one.sec "$repo"
cp "$index" good
echo more >> "$index"
status "xbps: a changed index" 0 sync_says "index's signature is not valid"
cp good "$index"
status "xbps-rindex --sign, again" 0 xbps-rindex -s --privkey one.sec "$repo"
status "xbps: a new index" 0 sh -c "xbps-install -i -R $url -S < /dev/null && cmp $index $kept/${index##*/}"
cp "$index" newest
cp old "$index"
cp old.sig "$index.sig"
status "xbps: an old index put back" 0 sync_says "older than the one already seen"
# A signing is later than the index it signs says, so start from the newest.
cp newest "$index"
status "xbps-rindex, another key" 0 xbps-rindex -s --privkey two.sec "$repo"
status "xbps: another key" 0 sync_says "signed by another key than before" y
status "xbps: what it had is kept" 0 sh -c "xbps-query -i --repository $url -s xblib | grep xblib-1.0_1 > /dev/null"
mkdir -p /etc/opt/xbps.d/keys
cp two.pub /etc/opt/xbps.d/keys/two.pub
status "xbps: the administrator's key" 0 sh -c "xbps-install -i -R $url -S < /dev/null; cmp $index $kept/${index##*/}"
cp "$index" "$repo/other-repodata"
cp "$index.sig" "$repo/other-repodata.sig"
status "xbps: another architecture's index" 0 sh -c "XBPS_ARCH=other xbps-install -i -R $url -S 2>&1 | grep 'was not signed for other' > /dev/null"
refused "xbps: a package by a key gone" "signature is not valid" sh -c "xbps-rindex -s --privkey two.sec $repo && xbps-rindex -S -f --privkey one.sec $xblib && cp $xblib.sig x.sig && echo x >> x.sig && cp x.sig $xblib.sig && xbps-install -i -R $url -S -y xblib"

# The same by file://, whose index is signed where a path's is not
# asked to be; and a secret key behind a passphrase.
XBPS_PASSPHRASE="a phrase"
export XBPS_PASSPHRASE
/usr/tests/pksigtest -G three.pub three.sec "$XBPS_PASSPHRASE" > /dev/null
status "xbps-rindex: a locked key" 0 sh -c "xbps-rindex -S --privkey three.sec $xblib && xbps-rindex -s --privkey three.sec $repo"
XBPS_PASSPHRASE=wrong
status "xbps-rindex: a wrong passphrase" 1 xbps-rindex -s --privkey three.sec "$repo"
unset XBPS_PASSPHRASE
refused "xbps: file://, not trusted" "its key is not trusted" sh -c "xbps-install -i -R file://$repo -S -y xblib < /dev/null"
status "xbps: file://" 0 sh -c "echo y | xbps-install -i -R file://$repo -S -y xblib && test -f /opt/bin/xblib"
xbps-remove -y xblib > /dev/null

# The kept index is checked each time it is read.
echo more >> $kept/${index##*/}
status "xbps: a kept index, changed" 0 sh -c "xbps-query -i --repository $url -s xblib 2>&1 | grep 'signature is not valid' > /dev/null"
kill $httpd
wait $httpd 2>/dev/null
status "xbps manual page" 0 sh -c 'MANPAGER=cat man xbps-install | sed "s/.$(printf "\\b")//g" | grep /etc/opt/xbps.d > /dev/null'
cd /
