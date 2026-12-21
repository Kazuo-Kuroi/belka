# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-20
# SPDX-License-Identifier: MIT
#
# xbps, part of utiltest.sh, which defines check, status and $work:
# packages made, indexed, installed under /opt from a local repository,
# checked, updated and removed; and files fetched, over HTTP from
# tcpserver on the loopback, where a repository without a signature is
# refused.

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
ii xblib-1.0_1   A test, the library" sh -c "xbps-query -l | sed 's/ *\$//'"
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
check "xbps: nothing installed" "" xbps-query -l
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
cd ..
status "xbps: an unsigned remote repository" 0 sh -c "! xbps-install -i -R $url -S -y xblib && ! test -e /opt/bin/xblib"
echo forged > "$repo"/xblib-1.0_1.noarch.xbps.sig2
status "xbps: a forged signature" 0 sh -c "xbps-install -i -R $url -S -y xblib 2>&1 | grep -i 'signature is not valid' > /dev/null && ! test -e /opt/bin/xblib"
kill $httpd
wait $httpd 2>/dev/null
status "xbps-rindex: signing refused" 1 xbps-rindex -s --signedby test "$repo"
status "xbps manual page" 0 sh -c 'MANPAGER=cat man xbps-install | sed "s/.$(printf "\\b")//g" | grep /etc/opt/xbps.d > /dev/null'
cd /
