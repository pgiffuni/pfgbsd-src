#!/bin/sh
#
# Regression test for the HTree directory-block split phantom entry.
#
# ext2_htree_split_dirblock() compacted block 1 leaving its cursor one
# past the last retained entry, but the code that extends block 1 (new
# entry goes to block 2) or appends to it (new entry stays in block 1)
# wrote through that past-end cursor.  The result was a phantom header
# in the slack past the last real entry: a plausible reclen over remnant
# ino/namlen bytes.  The next split of that leaf rejected it with
# EINVAL (namlen == 0), surfacing as a failed create(2) during an
# ordinary recursive copy into an indexed directory.
#
# This test forces htree conversion and repeated leaf splits in two
# directories.  Each split sends the new entry to block 1 or block 2 by
# hash, and with this many splits (random per-filesystem hash seed) both
# branches are exercised many times over; a split may also be the split
# that exposes a phantom written by the previous one.  Every create
# must succeed, every name must still resolve afterwards, and fsck on
# the unmounted image must be clean -- the on-disk check is independent
# of the running kernel's lookup behaviour.
#
# Usage:  ./ext2fs-htree-split-test.sh [-i image] [-m mountpoint] [-n files-per-dir]
#
set -u

IMG=/tmp/ext2htree.img
MNT=/tmp/ext2htreemnt
FILES=${FILES:-2500}

while getopts "i:m:n:" opt; do
	case $opt in
	i) IMG=$OPTARG ;;
	m) MNT=$OPTARG ;;
	n) FILES=$OPTARG ;;
	*) echo "usage: $0 [-i image] [-m mountpoint] [-n files-per-dir]" >&2
	   exit 2 ;;
	esac
done

pass=0; fail=0
ok()  { pass=$((pass+1)); printf 'PASS  %s\n' "$*"; }
bad() { fail=$((fail+1)); printf 'FAIL  %s\n' "$*"; }

if [ ! -b /dev/loop0 ]; then
	echo "no loop device; this test needs one (kldload loop)" >&2
	exit 1
fi

# Advisory diagnostics: count split markers via dmesg when the
# kernel still carries any such message; the test must pass with
# them absent.  The temporary debug sysctl is gone (D62042), so
# this stays purely dmesg-based and advisory.
split_start_count() {
	dmesg 2>/dev/null | grep -c "split_dirblock: START" || true
}
before_splits=$(split_start_count)

rm -f "$IMG"
truncate -s 1G "$IMG" || exit 1
newfs -t ext2 "$IMG" >/dev/null || { echo "newfs failed" >&2; exit 1; }
mkdir -p "$MNT"
mount -t ext2 "$IMG" "$MNT" || { echo "mount failed" >&2; exit 1; }

# Directory 1: short .sh names of every length residue class.
mkdir "$MNT/d1" || exit 1
i=0; created=0
while [ $i -lt "$FILES" ]; do
	if : > "$MNT/d1/kevent$i.sh" 2>/dev/null; then
		created=$((created+1))
	else
		bad "create d1/kevent$i.sh failed (EINVAL from htree split?)"
		break
	fi
	i=$((i+1))
done
n=$(ls "$MNT/d1" | wc -l)
[ "$n" -eq "$created" ] && ok "d1: $created creates, all present" ||
    bad "d1: created $created but $n present"

# Directory 2: longer names, again enough entries for several splits.
mkdir "$MNT/d2" || exit 1
i=0; created=0
while [ $i -lt "$FILES" ]; do
	pad=$(printf 'x%.0s' $(seq 1 $((i % 29))))
	if : > "$MNT/d2/jexec${i}${pad}.sh" 2>/dev/null; then
		created=$((created+1))
	else
		bad "create d2/jexec${i}${pad}.sh failed (EINVAL from htree split?)"
		break
	fi
	i=$((i+1))
done
n=$(ls "$MNT/d2" | wc -l)
[ "$n" -eq "$created" ] && ok "d2: $created creates, all present" ||
    bad "d2: created $created but $n present"

# Every Nth name must still resolve by lookup after the splits.
missing=0; i=0
while [ $i -lt "$FILES" ]; do
	[ -f "$MNT/d1/kevent$i.sh" ] || missing=$((missing+1))
	i=$((i+100))
done
[ "$missing" = 0 ] && ok "d1: sampled lookups resolve" ||
    bad "d1: $missing sampled names missing"

after_splits=$(split_start_count)
splits=$((after_splits - before_splits))
if [ "$splits" -gt 0 ]; then
	printf 'INFO  htree splits observed via dmesg: %s\n' "$splits"
	# Two directories forced through conversion plus repeated leaf
	# splits must split far more than once; each split takes one of
	# the two new-entry branches.
	[ "$splits" -ge 4 ] && ok "multiple htree splits exercised" ||
	    bad "only $splits htree splits observed (want >= 4)"
fi

# Unmount, preserve the image, then check the on-disk result with fsck
# before any remount.  The preserved copy lets a failure be inspected
# offline without fsck having repaired the evidence in place.
umount "$MNT" || { bad "umount"; }
cp "$IMG" "$IMG.preserved"
if fsck -n "$IMG" > /tmp/ext2htree-fsck.txt 2>&1; then
	ok "fsck -n clean on unmounted image"
else
	bad "fsck -n failed on unmounted image (see /tmp/ext2htree-fsck.txt; preserved at $IMG.preserved)"
fi

# Remount and confirm the names survived the round trip.
mount -t ext2 "$IMG" "$MNT" || { bad "remount"; }
n=$(ls "$MNT/d1" | wc -l); m=$(ls "$MNT/d2" | wc -l)
[ "$n" -eq "$FILES" ] && [ "$m" -eq "$FILES" ] &&
    ok "remount: d1=$n d2=$m entries intact" ||
    bad "remount: d1=$n d2=$m (want $FILES each)"
umount "$MNT" 2>/dev/null

printf '\npass %s   fail %s\n' "$pass" "$fail"
[ "$fail" = 0 ] || exit 1
exit 0
