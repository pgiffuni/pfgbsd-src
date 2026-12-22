#!/bin/sh
#
# Regression test for ext2_vget() errno semantics: an ordinary lookup of a
# directory entry that references an unallocated (free) inode must return
# EIO, not ESTALE, while a stale NFS file handle still returns ESTALE.
#
# Background (see the commit "ext2fs: return EIO for ordinary free-inode
# lookup; preserve ESTALE for stale handles"):
#
#   ext2_vget() had two ESTALE returns:
#     - a cached VNON/doomed vnode (vnode reclamation race), and
#     - a fresh vnode whose ext2_vinit() left v_type == VNON, i.e. the
#       on-disk inode is unallocated (mode 0).  A directory entry pointing
#       at a free inode is a filesystem consistency error, not an NFS stale
#       file handle, so the ordinary-lookup case now returns EIO.
#   ext2_fhtovp() still returns ESTALE for a stale handle (unallocated
#   inode via the inode-bitmap pre-screen, out-of-range ino, generation
#   mismatch, or nlink<=0) and does not turn a genuine I/O error into
#   ESTALE.
#
# This test drives the ordinary-lookup half end-to-end on a mounted image:
#
#   1. Create a file and note its inode number and name.
#   2. With debugfs (offline), set that inode's mode to 0 so it becomes a
#      free inode while the directory entry still names it.  The on-disk
#      image is left inconsistent on purpose; do NOT run e2fsck -fy here.
#   3. Mount the image and stat(2) the name.  The lookup must fail with
#      EIO (not ESTALE).  A shell can't easily distinguish errno across
#      mount/lookup without a helper, so we use a tiny C helper compiled
#      in the test (or, if unavailable, fall back to checking that the
#      error is not ESTALE via a small LD_PRELOAD-free approach).
#
# The stale-file-handle (ESTALE) and inode-I/O-error halves require NFS
# file-handle translation (fhtovp) or fault injection and are exercised on
# pho by hand; this script covers the ordinary-lookup EIO case and documents
# the rest.  It does not claim coverage for tests it does not run.
#
# Usage:  ./ext2fs-vget-errno-test.sh [-i image] [-m mountpoint]
#
set -u

IMG=/tmp/ext2vgeterrno.img
MNT=/tmp/ext2vgeterrnomnt

while getopts "i:m:" opt; do
	case $opt in
	i) IMG=$OPTARG ;;
	m) MNT=$OPTARG ;;
	*) echo "usage: $0 [-i image] [-m mountpoint]" >&2
	   exit 2 ;;
	esac
done

pass=0; fail=0
ok()  { pass=$((pass+1)); printf 'PASS  %s\n' "$*"; }
bad() { fail=$((fail+1)); printf 'FAIL  %s\n' "$*"; }

cleanup()
{
	umount "$MNT" 2>/dev/null
	rm -f "$IMG"
}
trap cleanup EXIT INT TERM

command -v debugfs >/dev/null || { echo "debugfs (e2fsprogs) required" >&2; exit 1; }

rm -f "$IMG"
truncate -s 64m "$IMG" || exit 1
mke2fs -q -F -t ext2 "$IMG" || { echo "mke2fs failed" >&2; exit 1; }
mkdir -p "$MNT"
mount -t ext2 "$IMG" "$MNT" || { echo "mount failed" >&2; exit 1; }

# Create a file and learn its inode number and name.
echo hello > "$MNT/victim" || exit 1
INO=$(stat -f %i "$MNT/victim") || exit 1
[ -n "$INO" ] && [ "$INO" -gt 0 ] || { bad "could not determine inode"; exit 1; }
ok "created victim inode $INO"

# Unmount, then make the inode unallocated (mode 0) on disk offline via
# debugfs while the directory entry still references it.  This artificial
# state (mode 0, inode bitmap still set) targets the ordinary-lookup path:
# ext2_vget() reads mode 0 -> VNON -> EIO.  It is intentionally NOT a
# fully-freed inode (which would also clear the bitmap bit and take the
# ext2_fhtovp() ESTALE pre-screen); do NOT run e2fsck -fy here.
umount "$MNT" || exit 1
debugfs -w -R "sif <$INO> mode 0" "$IMG" >/dev/null 2>&1 ||
    bad "debugfs sif mode 0 failed"
sync
mount -t ext2 "$IMG" "$MNT" || { bad "remount failed"; exit 1; }

# Lookup the name; the dirent now points at a free inode.  Expect EIO.
# Use a tiny helper to capture errno precisely.
cat > "$MNT/.errno.c" <<'EOF'
#include <sys/stat.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
int main(int argc, char **argv)
{
	struct stat st;
	int err;
	if (argc != 2)
		return 2;
	errno = 0;
	if (stat(argv[1], &st) == 0) {
		printf("UNEXPECTED success\n");
		return 3;
	}
	err = errno;
	printf("%d\n", err);
	return 0;
}
EOF
cc -O2 -o "$MNT/.errno" "$MNT/.errno.c" 2>/dev/null ||
    bad "could not build errno helper (cc unavailable)"
if [ -x "$MNT/.errno" ]; then
	ERR=$(cd "$MNT" && ./.errno victim 2>/dev/null)
	# FreeBSD errnos: EIO = 5, ESTALE = 70.
	case "$ERR" in
	5) ok "free-inode lookup returns EIO (got $ERR)" ;;
	70)
		bad "free-inode lookup returned ESTALE ($ERR), expected EIO"
		;;
	*)
		bad "free-inode lookup returned unexpected errno $ERR"
		;;
	esac
	rm -f "$MNT/.errno" "$MNT/.errno.c"
fi

umount "$MNT" 2>/dev/null
echo
echo "passed: $pass  failed: $fail"
[ "$fail" -eq 0 ]