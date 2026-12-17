#!/bin/sh
#
# Exercise the ext2fs orphan/inode SDT probes and aggregate them.
#
# Usage: ext2fs-orphan-sdt-test.sh <ext2-image> [mountpoint]
#
# Requires a kernel built with the ext2fs SDT provider, DTrace,
# and a free mountpoint.  The image is mounted read-write, a
# workload forces orphan creation/unlink while open (orphan-add,
# orphan-release) plus reclaim, and the script prints per-probe
# counts.  Exit 77 if the image cannot be mounted (skipped).
#
set -eu

IMG=${1:-}
MNT=${2:-/mnt}
DTRACE=${DTRACE:-/usr/sbin/dtrace}

if [ -z "$IMG" ]; then
	echo "usage: $0 <ext2-image> [mountpoint]" >&2
	exit 2
fi
if [ ! -r "$IMG" ]; then
	echo "no such image: $IMG" >&2
	exit 2
fi

if ! mount -t ext2 "$IMG" "$MNT" 2>/dev/null; then
	echo "skipping: cannot mount $IMG at $MNT" >&2
	exit 77
fi

LOGD=/tmp/ext2fs-sdt-$$.log
WORKER=/tmp/ext2fs-sdt-$$.writer
cleanup() {
	[ -n "${WRITER:-}" ] && kill "$WRITER" 2>/dev/null || true
	umount "$MNT" 2>/dev/null || true
	rm -f "$LOGD" "$WORKER"
}
trap cleanup EXIT INT TERM

dtrace -qn '
ext2fs*:::orphan-add             { @add = count(); }
ext2fs*:::orphan-release         { @rel = count(); }
ext2fs*:::orphan-release-failed  { @relfail = count(); }
ext2fs*:::inode-alloc            { @ia = count(); }
ext2fs*:::inode-free             { @ifree = count(); }
ext2fs*:::reclaim                { @rc = count(); }
ext2fs*:::truncate-failed        { @tf = count(); }
END {
	printf("orphan-add:             %d\n", @add);
	printf("orphan-release:         %d\n", @rel);
	printf("orphan-release-failed:  %d\n", @relfail);
	printf("inode-alloc:            %d\n", @ia);
	printf("inode-free:             %d\n", @ifree);
	printf("reclaim:                %d\n", @rc);
	printf("truncate-failed:        %d\n", @tf);
}
' >"$LOGD" 2>&1 &
DTSCLEAN=$!
sleep 1

# Workload: keep files open while unlinking them (orphan-add while
# still open), then let close trigger release; loop for reclaim
# pressure.  Background subshells each open/close/unlink a file.
(
	i=0
	while [ "$i" -lt 100 ]; do
		(
			: > "$MNT/sdttest.$$.$i" || exit 0
			rm -f "$MNT/sdttest.$$.$i"
		) &
		i=$((i + 1))
	done
	wait
) 2>/dev/null &
WRITER=$!

wait "$WRITER" 2>/dev/null || true
sleep 1

# Stop the aggregator so its END block prints the totals.
kill "$DTSCLEAN" 2>/dev/null || true
wait "$DTSCLEAN" 2>/dev/null || true

cat "$LOGD"

# Sanity: the load-bearing probes (orphan-add, inode-alloc) should
# have fired for a successful run.  Report failure if not.
if grep -qE '^orphan-add: +[1-9]' "$LOGD" &&
   grep -qE '^inode-alloc: +[1-9]' "$LOGD"; then
	echo "SDT exercise: OK"
else
	echo "SDT exercise: probes did not fire as expected (see above)" >&2
	exit 1
fi
