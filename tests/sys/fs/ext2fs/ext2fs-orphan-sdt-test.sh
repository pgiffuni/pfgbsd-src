#!/bin/sh
#
# Exercise the ext2fs orphan/inode SDT probes and aggregate them.
#
# Usage: ext2fs-orphan-sdt-test.sh <ext2-image> [mountpoint]
#
# Requires a kernel built with the ext2fs SDT provider, DTrace,
# and a free mountpoint.  The image is mounted read-write, a
# workload forces orphan creation/unlink while open (orphan_add,
# orphan_release) plus reclaim, and the script prints per-probe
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

# Verify SDT probes are available
if ! dtrace -l -P ext2fs >/dev/null 2>&1; then
	echo "skipping: ext2fs SDT probes not available in kernel" >&2
	umount "$MNT" 2>/dev/null || true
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

$DTRACE -qn '
 ext2fs*:::orphan_add             { @add = count(); }
 ext2fs*:::orphan_unlink          { @unlink = count(); }
 ext2fs*:::orphan_release         { @rel = count(); }
 ext2fs*:::orphan_release_failed  { @relfail = count(); }
 ext2fs*:::orphan_drain_stop      { @drainstop = count(); }
 ext2fs*:::inode_alloc            { @ia = count(); }
 ext2fs*:::inode_free             { @ifree = count(); }
 ext2fs*:::reclaim                { @rc = count(); }
 ext2fs*:::truncate_failed        { @tf = count(); }
 END {
	printf("orphan_add:             %d\n", @add);
	printf("orphan_unlink:          %d\n", @unlink);
	printf("orphan_release:         %d\n", @rel);
	printf("orphan_release_failed:  %d\n", @relfail);
	printf("orphan_drain_stop:      %d\n", @drainstop);
	printf("inode_alloc:            %d\n", @ia);
	printf("inode_free:             %d\n", @ifree);
	printf("reclaim:                %d\n", @rc);
	printf("truncate_failed:        %d\n", @tf);
 }
' >"$LOGD" 2>&1 &
DTSCLEAN=$!
sleep 1

# Workload: exercise the orphan lifecycle.
#   Phase 1 (open-unlink-close): process A opens a file and keeps the fd
#   open while process B unlinks the name.  An open-but-unlinked inode is
#   added to the orphan list (orphan_add); when A closes its last reference
#   the inode is released (orphan_release) and its number freed (inode_free).
#   This is the only way to create an orphan: the inode must be open when
#   the name is removed, and closed afterwards.
(
	i=0
	while [ "$i" -lt 100 ]; do
		(
			f="$MNT/sdttest.$$.$i"
			exec 3>"$f" || exit 0
			echo data >&3
			# Another process unlinks the name while we hold fd 3 open.
			rm -f "$f"
			# Closing the last reference triggers orphan release.
			exec 3>&-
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

# Sanity: the full happy path must have fired independently --
#   orphan_add (orphan created), orphan_unlink (detached from chain),
#   orphan_release (number freed), inode_alloc/inode_free (inode
#   lifecycle).  A non-zero orphan_release_failed is a real release
#   failure to report, distinct from a probe that simply never fired.
fail=0
check() { # name, regex
	if ! grep -qE "^$1: +[1-9]" "$LOGD"; then
		echo "MISSING probe (expected >0): $2" >&2
		fail=1
	fi
}
check orphan_add        "orphan_add (orphan created on open-unlink)"
check orphan_unlink     "orphan_unlink (detached from chain)"
check orphan_release    "orphan_release (inode number freed)"
check inode_alloc       "inode_alloc (inode allocated)"
check inode_free        "inode_free (inode freed)"

if grep -qE '^orphan_release_failed: +[1-9]' "$LOGD"; then
	echo "NOTE: orphan_release_failed fired (real release failure; see above)" >&2
fi

if [ "$fail" -ne 0 ]; then
	echo "SDT exercise: lifecycle probes did not all fire (see above)" >&2
	exit 1
fi
echo "SDT exercise: OK (add/unlink/release/inode lifecycle observed)"
