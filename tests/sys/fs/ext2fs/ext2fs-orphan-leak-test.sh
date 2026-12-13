#!/bin/sh
#
# Regression test for the H1 orphan-release leak.
#
# ext2_orphan_release() zeroes i_mode and writes the emptied inode
# before detaching the inode from the orphan chain.  If the detach
# then fails (typically EBUSY acquiring a busy predecessor vnode with
# LK_NOWAIT during parallel rm), ext2_vfree() was never reached, but
# ext2_inactive() recycled the zero-mode vnode anyway.  Reclaim made
# the on-disk inode unreachable through ext2_vget (ESTALE), stranding
# its allocated inode number on the chain forever (image ext2fs5:
# 509 -> 723 -> 583 -> 726, all allocated, mode 0, links 0).
#
# The fix retains the vnode on release failure and retries the
# release at inactive / in the unmount drain, which now runs before
# vflush can reclaim the retained vnode.  This test drives the
# inducing workload (serial control, then parallel touch/rm loops
# mirroring ext2fs5.sh), then verifies on the unmounted image --
# independently of the running kernel -- that the chain is empty
# and the free-inode counters agree with the bitmap:
#
#   s_last_orphan == 0, chain length 0, no counter inconsistency,
#   no allocated zero-mode inodes beyond the reserved range (this
#   catches reachability-loss leaks that an empty chain walk and
#   agreeing counters would otherwise hide), e2fsck -fn clean.
#
# The "could not release inode" kernel diagnostic count is advisory:
# a run that happens to serialize all releases exercises nothing, and
# the test says so instead of silently passing.
#
# A parallel mkdir/rmdir phase exercises the saved-mode recovery in
# release retries (a directory released after a part-way failure must
# still decrement bg_ndirs; verified by the forensics directory
# count), and a quiescent snapshot taken before unmount records the
# orphan chain -- retained failures at the head (pos 0) and at
# interior positions -- before the unmount drain erases it.  The
# snapshot copies the live image file while mounted, so it is
# advisory evidence only; all assertions after unmount use the
# unmounted image.
#
# Usage:  ./ext2fs-orphan-leak-test.sh [-i image] [-m mountpoint] [-n files]
#
set -u

IMG=/tmp/ext2orphan.img
MNT=/tmp/ext2orphanmnt
FILES=${FILES:-1000}
LOOPS=${LOOPS:-10}

while getopts "i:m:n:l:" opt; do
	case $opt in
	i) IMG=$OPTARG ;;
	m) MNT=$OPTARG ;;
	n) FILES=$OPTARG ;;
	l) LOOPS=$OPTARG ;;
	*) echo "usage: $0 [-i image] [-m mountpoint] [-n files] [-l loops]" >&2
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

# The forensic verifier lives next to this script.
FORENSICS="$(dirname "$0")/ext2fs-orphan-forensics.py"
[ -f "$FORENSICS" ] || { echo "missing $FORENSICS" >&2; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "python3 required" >&2; exit 1; }

release_fail_count() {
	dmesg 2>/dev/null | grep -c "could not release inode" || true
}
before_fails=$(release_fail_count)

rm -f "$IMG"
truncate -s 1G "$IMG" || exit 1
newfs -t ext2 "$IMG" >/dev/null || { echo "newfs failed" >&2; exit 1; }
mkdir -p "$MNT"
mount -t ext2 "$IMG" "$MNT" || { echo "mount failed" >&2; exit 1; }

touch_rm_failures=0

# Serial control: same create/delete pattern, one worker.  Any leak
# class that still fires serially is not contention-driven.
i=0
while [ $i -lt "$FILES" ]; do
	: > "$MNT/a$i" 2>/dev/null || touch_rm_failures=$((touch_rm_failures+1))
	i=$((i+1))
done
i=0
while [ $i -lt "$FILES" ]; do
	rm -f "$MNT/a$i" 2>/dev/null || touch_rm_failures=$((touch_rm_failures+1))
	i=$((i+1))
done
[ "$touch_rm_failures" = 0 ] && ok "serial phase: $FILES create+delete clean" ||
    bad "serial phase: $touch_rm_failures failures"

# Parallel phase: the inducing workload from ext2fs5.sh.
loop=0
while [ $loop -lt "$LOOPS" ]; do
	jot "$FILES" | xargs -P0 -I% touch "$MNT/a%" 2>/tmp/ext2orphan-touch.err
	[ -s /tmp/ext2orphan-touch.err ] &&
	    touch_rm_failures=$((touch_rm_failures + $(wc -l < /tmp/ext2orphan-touch.err)))
	jot "$FILES" | xargs -P0 -I% rm "$MNT/a%" 2>/tmp/ext2orphan-rm.err
	[ -s /tmp/ext2orphan-rm.err ] &&
	    touch_rm_failures=$((touch_rm_failures + $(wc -l < /tmp/ext2orphan-rm.err)))
	loop=$((loop+1))
done
[ "$touch_rm_failures" = 0 ] && ok "parallel phase: $LOOPS x $FILES touch/rm clean" ||
    bad "parallel phase: $touch_rm_failures touch/rm failures (see /tmp/ext2orphan-*.err)"

# Directory phase: parallel mkdir/rmdir.  rmdir truncates and drops
# the link count without orphan-adding the directory itself, so its
# release goes through inactive like a file's -- retry accounting for
# directories (bg_ndirs) is checked by the forensics tool afterwards.
mkdir "$MNT/dirs" || exit 1
dir_failures=0
loop=0
while [ $loop -lt 3 ]; do
	jot "$FILES" | xargs -P0 -I% mkdir "$MNT/dirs/d%" 2>/tmp/ext2orphan-mkdir.err
	[ -s /tmp/ext2orphan-mkdir.err ] &&
	    dir_failures=$((dir_failures + $(wc -l < /tmp/ext2orphan-mkdir.err)))
	jot "$FILES" | xargs -P0 -I% rmdir "$MNT/dirs/d%" 2>/tmp/ext2orphan-rmdir.err
	[ -s /tmp/ext2orphan-rmdir.err ] &&
	    dir_failures=$((dir_failures + $(wc -l < /tmp/ext2orphan-rmdir.err)))
	loop=$((loop+1))
done
[ "$dir_failures" = 0 ] && ok "directory phase: mkdir/rmdir x3 clean" ||
    bad "directory phase: $dir_failures mkdir/rmdir failures (see /tmp/ext2orphan-*dir.err)"

n=$(ls "$MNT" | wc -l)
[ "$n" -le 2 ] && ok "directory empty after deletes ($n entries incl. lost+found, dirs)" ||
    bad "directory not empty after deletes: $n entries"

after_fails=$(release_fail_count)
retained=$((after_fails - before_fails))
printf 'INFO  retained-release failures observed: %s (retries must heal these at unmount)\n' "$retained"

# Pre-unmount snapshot (advisory): with the workload quiescent and
# synced, copy the live image and record the orphan chain as it
# stands -- retained failures at the head (pos 0) vs interior
# positions exercise different drain paths at unmount.  A copy of a
# mounted image can tear, so nothing is asserted from it.
sync
cp "$IMG" "$IMG.preunmount" 2>/dev/null
if python3 "$FORENSICS" "$IMG.preunmount" > /tmp/ext2orphan-preunmount.txt 2>&1; then
	printf 'INFO  pre-unmount orphan chain (advisory snapshot):\n'
	grep -E "s_last_orphan=|^\s+\[[0-9]+\] ino=|chain length=" \
	    /tmp/ext2orphan-preunmount.txt | sed 's/^/INFO    /'
fi

# Unmount (the drain retry happens here), preserve evidence, verify.
umount "$MNT" || bad "umount failed"
cp "$IMG" "$IMG.preserved"

python3 "$FORENSICS" "$IMG" > /tmp/ext2orphan-forensics.txt 2>&1 ||
    bad "forensics tool failed (see /tmp/ext2orphan-forensics.txt)"
grep -q "s_last_orphan=0" /tmp/ext2orphan-forensics.txt &&
    ok "s_last_orphan == 0 after unmount" ||
    bad "orphan chain non-empty after unmount (see /tmp/ext2orphan-forensics.txt)"
grep -q "chain length=0" /tmp/ext2orphan-forensics.txt &&
    ok "orphan chain empty" ||
    bad "orphan chain still has entries after unmount"
grep -q "COUNTER INCONSISTENCY" /tmp/ext2orphan-forensics.txt &&
    bad "free-inode counters disagree (see /tmp/ext2orphan-forensics.txt)" ||
    ok "free-inode counters agree (superblock/group/bitmap)"
grep -q "BLOCK COUNTER INCONSISTENCY" /tmp/ext2orphan-forensics.txt &&
    bad "free-block counters disagree (see /tmp/ext2orphan-forensics.txt)" ||
    ok "free-block counters agree (superblock/group/bitmap)"
grep -q "DIRECTORY COUNT INCONSISTENCY" /tmp/ext2orphan-forensics.txt &&
    bad "directory counts disagree (see /tmp/ext2orphan-forensics.txt)" ||
    ok "directory counts agree (group bg_ndirs vs bitmap-derived)"
grep -q "allocated zero-mode inodes beyond reserved: 0" /tmp/ext2orphan-forensics.txt &&
    ok "no leaked allocated zero-mode inodes" ||
    bad "leaked allocated zero-mode inodes remain (see /tmp/ext2orphan-forensics.txt)"
grep -q "allocated live-mode zero-link inodes beyond reserved: 0" /tmp/ext2orphan-forensics.txt &&
    ok "no leaked allocated live-mode zero-link inodes" ||
    bad "leaked allocated live-mode zero-link inodes remain (see /tmp/ext2orphan-forensics.txt)"

if command -v e2fsck >/dev/null 2>&1; then
	if e2fsck -fn "$IMG" > /tmp/ext2orphan-e2fsck.txt 2>&1; then
		ok "e2fsck -fn clean"
	else
		bad "e2fsck -fn failed (see /tmp/ext2orphan-e2fsck.txt; preserved at $IMG.preserved)"
	fi
else
	if fsck -n "$IMG" > /tmp/ext2orphan-fsck.txt 2>&1; then
		ok "fsck -n clean"
	else
		bad "fsck -n failed (see /tmp/ext2orphan-fsck.txt; preserved at $IMG.preserved)"
	fi
fi

mount -t ext2 "$IMG" "$MNT" || bad "remount failed"
n=$(ls "$MNT" | wc -l)
[ "$n" -le 2 ] && ok "remount: directory empty ($n entries incl. lost+found, dirs)" ||
    bad "remount: directory not empty ($n entries)"
umount "$MNT" 2>/dev/null

printf '\npass %s   fail %s\n' "$pass" "$fail"
[ "$fail" = 0 ] || exit 1
exit 0
