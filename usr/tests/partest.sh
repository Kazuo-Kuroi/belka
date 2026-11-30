#!/bin/sh
#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-11-29
# SPDX-License-Identifier: MIT
#
# par's reports of small traces made by parfix (usr/tests/parfix.c),
# which say what each case holds. Run as "partest.sh [par [parfix]]";
# prints "partest: N failures" and exits with N.

PAR=${1:-par}
FIX=${2:-/usr/tests/parfix}
fail=0

# has CASE OPTIONS PATTERN: the report of CASE under OPTIONS has a line
# matching PATTERN (a basic regular expression).
has() {
        c=$1 o=$2 p=$3
        if ! "$FIX" "$c" | $PAR $o 2>&1 | grep -q -- "$p"; then
                echo "partest: FAIL $c ($o): no line like [$p]"
                fail=$((fail + 1))
        fi
}

hasnot() {
        c=$1 o=$2 p=$3
        if "$FIX" "$c" | $PAR $o 2>&1 | grep -q -- "$p"; then
                echo "partest: FAIL $c ($o): a line like [$p]"
                fail=$((fail + 1))
        fi
}

# A return on another CPU, read first, still meets its entry.
has interleave -SS '1mS\[ 0\] *alpha(100) read(3, 4096, 5) = 5$'
has interleave -SS '^read  *1  *2\.00  *2\.00$'
has interleave -SS 'beta(200) getpid(0, 0, 0)$'
has interleave '-SS -c' '^ *1mS *alpha(100) read'
has interleave '-SS -P 200' 'beta(200) getpid'
hasnot interleave '-SS -P 200' 'alpha(100) read'

# 2,000 us stays on one line, 2,001 splits, a lone return is END-.
has threshold -SS '1mS\[ 0\] *alpha(100) getpid(0, 0, 0) = 100$'
has threshold -SS '4mS\[ 0\] *alpha(100) getpid(0, 0, 0)$'
has threshold -SS '6mS\[ 0\] *alpha(100) END-getpid() = 100$'
has threshold -SS 'beta(200) END-getpid() = 200$'
has threshold -SS '^getpid  *2  *4\.00  *2\.00$'
has threshold '-SS -d' 'alpha(100) END-getpid() = 100$'

# Data: what a read returned, what a write gave, and no data on error.
has data -SS 'read(0, "hi\\n", 5) = 3$'
has data -SS 'write(1, "out", 3) = 3$'
has data -SS 'open("/nonexistent", .*) errno = 2 '
has data '-SS -B' 'write(1, <6f 75 74>, 3)'
has data '-SS -a 2' 'write(1, "ou"\.\.\., 3)'
has data '-SS -e write' 'read(0,'
hasnot data '-SS -e write' 'write(1'
has data '-S -z' '^open '
has data '-S' '^System call summary$'

# Scheduling: 4 ms asleep, 2 ms queued, 6 ms running in 2 slices.
has sched -Q '^alpha(100\.1) *2 *0 *6\.00 *2\.00 *4\.00 *1 *1 *0$'
has sched -Q '^ *0 *6\.00 *6\.00 *50\.0 *2$'
has sched -QQ 'switch out (sleep)'
has sched -QQ 'runnable on cpu 0'

# Loss is shown, and never taken for a call.
has loss -SS 'events lost on cpu 0: 7 in all'
has loss -SS 'events were lost'
has loss -SS '^getpid  *2 '

# Malformed and cut traces end cleanly, saying so.
has bad -SS 'a malformed record'
has short -SS 'ends in a short record'
if "$FIX" bad | $PAR -SS >/dev/null 2>&1; then
        echo "partest: FAIL bad: status 0"
        fail=$((fail + 1))
fi

echo "partest: $fail failures"
exit $fail
