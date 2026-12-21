# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-20
# SPDX-License-Identifier: MIT
#
# libsig and signify, part of utiltest.sh, which defines check, status
# and $work. OB holds a key pair, messages and signatures made on
# OpenBSD. pksigtest's exit status is libsig's error: 2 not such a file,
# 3 another key, 4 a bad signature, 5 a locked key, 6 a wrong passphrase.

OB=/usr/tests/signify
sd=$work/sig
mkdir -p "$sd"
cp $OB/orders.txt $OB/orders.txt.sig $OB/forgery.txt $OB/forgery.txt.sig "$sd"
cd "$sd"

check "libsig" "pksigtest: 0 failures" /usr/tests/pksigtest "$sd"

# OpenBSD's own: signing is deterministic, so the signature is the same.
# The key comes on standard input, for the comment theirs has.
status "signify: OpenBSD's signature made" 0 sh -c "signify -S -s - -x t.sig -m orders.txt < $OB/regresskey.sec && cmp t.sig orders.txt.sig"
check "signify: OpenBSD's verified" "Signature Verified" signify -V -p $OB/regresskey.pub -m orders.txt
check "signify: a forgery refused" "signify: signature verification failed
1" sh -c "signify -V -p $OB/regresskey.pub -m forgery.txt 2>&1; echo \$?"
status "libsig: OpenBSD's verified" 0 /usr/tests/pksigtest -V $OB/regresskey.pub orders.txt orders.txt.sig
status "libsig: a forgery refused" 4 /usr/tests/pksigtest -V $OB/regresskey.pub forgery.txt forgery.txt.sig
status "libsig: OpenBSD's key signs" 0 sh -c "/usr/tests/pksigtest -S $OB/regresskey.sec orders.txt u.sig && tail -n 1 u.sig > u1 && tail -n 1 orders.txt.sig > u2 && cmp u1 u2"

# Keys of our own, each program reading the other's, open and locked.
status "signify: keys made" 0 signify -G -n -p one.pub -s one.sec
check "signify: the secret key private" "-rw-------" sh -c "ls -l one.sec | cut -c1-10"
status "signify: keys not replaced" 1 signify -G -n -p one.pub -s one.sec
status "libsig signs with signify's key" 0 sh -c "/usr/tests/pksigtest -S one.sec orders.txt a.sig && signify -V -q -p one.pub -x a.sig -m orders.txt"
status "signify signs with it" 0 sh -c "signify -S -s one.sec -x b.sig -m orders.txt && /usr/tests/pksigtest -V one.pub orders.txt b.sig"
status "libsig: another key refused" 3 /usr/tests/pksigtest -V $OB/regresskey.pub orders.txt b.sig
status "signify: another key refused" 1 signify -V -q -p $OB/regresskey.pub -x b.sig -m orders.txt
status "libsig: a key as a signature" 2 /usr/tests/pksigtest -V one.pub orders.txt one.pub
status "libsig: keys made, locked" 0 /usr/tests/pksigtest -G two.pub two.sec "a phrase"
status "libsig: no passphrase" 5 /usr/tests/pksigtest -S two.sec orders.txt c.sig
status "libsig: a wrong passphrase" 6 /usr/tests/pksigtest -S two.sec orders.txt c.sig "A phrase"
status "signify: libsig's locked key" 0 sh -c "echo 'a phrase' | signify -S -s two.sec -x c.sig -m orders.txt && /usr/tests/pksigtest -V two.pub orders.txt c.sig"
status "signify: a wrong passphrase" 1 sh -c "echo 'A phrase' | signify -S -s two.sec -x d.sig -m orders.txt"

# A message inside its signature, a list of checksums, and a gzip.
status "signify -e" 0 sh -c "signify -S -e -s one.sec -x e.sig -m orders.txt && signify -V -q -e -p one.pub -x e.sig -m e.txt && cmp e.txt orders.txt"
{
        echo "SHA256 (orders.txt) = 7897d3c589c20b1dcef48f2a3e4b84c4682deea0c0304ef21371a12457761958"
        echo "SHA512 (orders.txt) = zXbFKWemVQ06EQccQTe3O3+oboMkxaqUCo4dXmAiTGQrh+jiCRijiGMaJdO0Acl1poGWkYu9et+9BFt4qcAWsA=="
} > HASH
status "signify: a list signed" 0 signify -S -e -s one.sec -m HASH
check "signify -C" "Signature Verified
orders.txt: OK" signify -C -p one.pub -x HASH.sig orders.txt
cp orders.txt kept.txt
cp forgery.txt orders.txt
status "signify -C, a changed file" 1 signify -C -q -p one.pub -x HASH.sig
cp kept.txt orders.txt
status "signify -z" 0 sh -c "gzip -c orders.txt > o.gz && signify -S -z -s one.sec -m o.gz -x s.gz && gzip -t s.gz && signify -V -z -q -p one.pub < s.gz | gzip -dc | cmp - orders.txt"
status "signify -z, damaged" 4 sh -c "{ dd if=s.gz bs=1 count=\$((\$(wc -c < s.gz) - 9)) 2>/dev/null; echo 123456789; } > x.gz; signify -V -z -q -p one.pub < x.gz > /dev/null"
status "signify manual page" 0 sh -c 'MANPAGER=cat man signify | grep "cryptographically sign and verify files" > /dev/null'
cd /
