#!/bin/sh
#
# Regression test for ext2fs-orphan-drain-trace.py, independent of
# FreeBSD.  Uses the committed sample artifact and a small modified
# copy with one successor deliberately changed.
#
#   1. parser on the good sample expects exit 0 and the key summary
#      (2456 entries, 0 duplicates, 0 discontinuities, terminates at 0,
#      0 vget errors, 2456 drain releases).
#   2. parser on a modified copy (one successor changed) expects
#      INCONSISTENT and a nonzero exit.
#
# Does not touch kernel code or diagnostic semantics.

set -e

here=$(dirname "$0")
parser="$here/ext2fs-orphan-drain-trace.py"
sample="$here/artifacts/orphan-drain-trace6c.sample.txt"
modified=$(mktemp)
trap 'rm -f "$modified"' EXIT

fail=0
ok()   { echo "PASS: $*"; }
bad()  { echo "FAIL: $*" >&2; fail=1; }

# --- 1. good sample: exit 0 and expected summary -------------------
out=$("$parser" "$sample") || bad "parser exited nonzero on good sample"
echo "$out"

check() { # label, pattern
    echo "$out" | grep -qE "$2" && ok "$1" || bad "$1 (missing: $2)"
}
check "2456 entries"        'drain entries \(after-vget\): 2456'
check "zero duplicates"     'OK no duplicate inodes across entries'
check "zero discontinuities" 'OK successor continuity'
check "terminates at zero"  'OK terminates at successor 0'
check "zero vget errors"    'OK no vget errors in trace'
check "2456 drain releases" 'drain=2456'
check "RESULT CONSISTENT"   'RESULT: CONSISTENT'

# --- 2. negative: change one successor, expect INCONSISTENT/nonzero ---
# Change entry=1's next from 101346 to a value that does not match
# entry=2's ino (101346), breaking successor continuity.
sed 's/entry=1 ino=100916 next=101346/entry=1 ino=100916 next=999999/' \
    "$sample" > "$modified"

if out=$("$parser" "$modified" 2>&1); then
    bad "parser returned 0 on modified sample (should be inconsistent)"
else
    ok "parser returned nonzero on modified sample"
fi
echo "$out" | grep -qE 'INCONSISTENT|successor discontinuities' \
    && ok "parser reported discontinuity/inconsistency" \
    || bad "parser did not report the deliberate discontinuity"

exit "$fail"
