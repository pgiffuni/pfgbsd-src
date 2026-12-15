#!/bin/sh
# Test driver for the portable ext2 growfs backend (../ext2_growfs.c).
# Requires e2fsprogs (mke2fs/e2fsck/debugfs) as a test oracle only; the
# backend itself has no e2fsprogs dependency.  Builds the test driver
# into a temp dir and runs the growth test matrix:
# basic/within-group/GDT-boundary/relocation/flex/legacy/4K/sparse2,
# repeated growth, data preservation, negative rejection (device
# unchanged), and fault injection.
set -u
cd "$(dirname "$0")" || exit 1
SCRIPTDIR=$PWD
SRC=../ext2_growfs.c
HDRDIR=..
WORK=$(mktemp -d /tmp/ext2growfs.XXXXXX) || exit 1
trap 'rm -rf "$WORK"' EXIT
BIN="$WORK/ext2_growfs_test"
# Header shim: canonical ext2 headers + crc16/queue from the tree,
# plus minimal endian/gsb_crc32 wrappers for non-FreeBSD hosts.
mkdir -p "$WORK/shim/sys" "$WORK/shim/fs/ext2fs"
printf '#pragma once\n#include <endian.h>\n' > "$WORK/shim/sys/endian.h"
printf '#pragma once\n#include <stdint.h>\nuint32_t calculate_crc32c(uint32_t, const unsigned char *, unsigned int);\n' \
    > "$WORK/shim/sys/gsb_crc32.h"
cp "$SCRIPTDIR/../../../sys/sys/crc16.h" "$WORK/shim/sys/"
cp "$SCRIPTDIR/../../../sys/sys/queue.h" "$WORK/shim/sys/"
for h in fs.h ext2fs.h ext2_dinode.h ext2_dir.h ext2_csum.h ext2_sb.h; do
	cp "$SCRIPTDIR/../../../sys/fs/ext2fs/$h" "$WORK/shim/fs/ext2fs/"
done
cc -O2 -std=gnu17 -Wall -Wextra -Wno-unused-result \
    '-D__DECONST(type,ptr)=(type)(uintptr_t)(ptr)' \
    -include stddef.h -include stdint.h \
    -I "$WORK/shim" -I "$WORK/shim/fs/ext2fs" -I "$HDRDIR" \
    -o "$BIN" "$SRC" ext2_growfs_test.c ext2_growfs_test_crc32c.c \
    "$SCRIPTDIR/../../../sys/fs/ext2fs/ext2_csum.c" \
    "$SCRIPTDIR/../../../sys/fs/ext2fs/ext2_sb.c" \
    "$SCRIPTDIR/../../../sys/libkern/crc16.c" || exit 1
fail=0
mkimg() { # file size-mib [features]
	truncate -s "$2" "$WORK/$1" || exit 1
	mke2fs -q -t ext4 -b 1024 -I 256 -O "${3:-^has_journal,^flex_bg}" \
	    "$WORK/$1" || exit 1
}
chk() { # name file
	if e2fsck -fn "$2" >/dev/null 2>&1; then echo "PASS $1";
	else echo "FAIL $1"; e2fsck -fn "$2" 2>&1 | head -5; fail=1; fi
}
grow() { # name file target-mib
	truncate -s "$3" "$WORK/$2"
	"$BIN" "$WORK/$2" 0 >/dev/null || { echo "FAIL grow $1"; fail=1; }
	chk "$1" "$WORK/$2"
}
reachk() { # name file -- expect plan reject + unchanged bytes past old size is N/A; compare full hash taken by caller
	:
}
cd "$WORK" || exit 1
head -c 200000 /dev/urandom > payload.bin

# Basic + within-group + GDT boundary (default metadata_csum, 1K)
mkimg base.img 16M "resize_inode,metadata_csum,^64bit,^has_journal,^flex_bg"
debugfs -w -R "write $WORK/payload.bin /payload.bin" base.img >/dev/null 2>&1
cp base.img t2.img; grow T2-basic t2.img 24M
cp base.img t3.img; truncate -s $((16*1024*1024+1024)) t3.img
"$BIN" t3.img 0 >/dev/null || fail=1; chk T3-within t3.img
cp base.img t4.img; grow T4-gdb t4.img 264M
debugfs -R "dump /payload.bin $WORK/payload.out" t4.img >/dev/null 2>&1
cmp payload.bin payload.out && echo "PASS T4-data-hash" || { echo "FAIL T4-data-hash"; fail=1; }

# Legacy GDT_CSUM
mkimg leg.img 16M "resize_inode,uninit_bg,^metadata_csum,^metadata_csum_seed,^64bit,^has_journal,^flex_bg"
grow T7-legacy leg.img 24M

# flex_bg (-G 4)
truncate -s 64M flex.img
mke2fs -q -t ext4 -b 1024 -I 256 -G 4 -O "resize_inode,metadata_csum,^64bit,^has_journal,flex_bg" flex.img || exit 1
grow T6-flex flex.img 88M

# sparse_super2 (also flex, mkfs partial-flex append path)
truncate -s 16M ss2.img
mke2fs -q -t ext4 -b 1024 -I 256 -O "sparse_super2,^64bit,^has_journal" ss2.img || exit 1
grow T9-ss2 ss2.img 80M

# 4K blocks
truncate -s 16M k4.img
mke2fs -q -t ext4 -b 4096 -I 256 -O "^64bit,^has_journal" k4.img || exit 1
grow T8-4k k4.img 256M

# Repeated growth on one image (gdb 1->2->3->4), e2fsck + resize
# inode sanity after every step.
mkimg rep.img 16M "resize_inode,metadata_csum,^64bit,^has_journal,^flex_bg"
for tsz in 24M 264M 520M 776M; do
	truncate -s $tsz rep.img
	"$BIN" rep.img 0 >/dev/null || { echo "FAIL REP grow $tsz"; fail=1; }
	chk "REP-$tsz" rep.img
	if debugfs -R "stat <7>" rep.img 2>/dev/null | grep -q "BLOCKS:"; then
		echo "PASS REP-resize-inode $tsz"
	else
		echo "FAIL REP-resize-inode $tsz"; fail=1
	fi
done

# Repeated growth across the beyond-reserved relocation boundary
# (crafted reserved=1 fixture; gdb 1->2 (consume) ->3 ->4 (relocate)).
cp base.img rel.img
python3 "$SCRIPTDIR/craft_small_reserved.py" rel.img >/dev/null || exit 1
chk REL-craft rel.img
for tsz in 264M 520M 776M; do
	truncate -s $tsz rel.img
	"$BIN" rel.img 0 >/dev/null || { echo "FAIL REL grow $tsz"; fail=1; }
	chk "REL-$tsz" rel.img
	if debugfs -R "stat <7>" rel.img 2>/dev/null | grep -q "BLOCKS:"; then
		echo "PASS REL-resize-inode $tsz"
	else
		echo "FAIL REL-resize-inode $tsz"; fail=1
	fi
done

# Negatives must reject without modifying any byte.
neg() { # name file
	sha256sum "$WORK/$2" > "$WORK/$2.sha"
	if "$BIN" "$WORK/$2" 0 >/dev/null 2>&1; then
		echo "FAIL neg-accept $1"; fail=1; return
	fi
	if sha256sum -c "$WORK/$2.sha" >/dev/null 2>&1; then
		echo "PASS neg-reject $1"
	else
		echo "FAIL neg-modified $1"; fail=1
	fi
}
truncate -s 16M meta.img
mke2fs -q -t ext4 -b 1024 -I 256 -O "meta_bg,^resize_inode,^64bit,^has_journal" meta.img 2>/dev/null
truncate -s 24M meta.img; neg meta_bg meta.img
truncate -s 16M bit64.img
mke2fs -q -t ext4 -b 1024 -I 256 -O "64bit,^has_journal" bit64.img 2>/dev/null
truncate -s 24M bit64.img; neg 64bit bit64.img
cp base.img shrink.img
if "$BIN" shrink.img 8388608 >/dev/null 2>&1; then
	echo "FAIL neg-shrink"; fail=1; else echo "PASS neg-shrink"; fi

# Fault: fail mid-execute; SB must remain at old geometry, e2fsck -fy recovers.
cp base.img fault.img; truncate -s 24M fault.img
"$BIN" fault.img 0 --fail-after 10 >/dev/null 2>&1
if dumpe2fs -h fault.img 2>/dev/null | grep -q "^Block count: *16384"; then
	echo "PASS fault-old-geometry"
else
	echo "FAIL fault-old-geometry"; fail=1
fi

echo "SUITE fail=$fail"
exit $fail
