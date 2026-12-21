#!/bin/sh
#
# ext2fs6c resource-accounting helper (corrected measurement).
#
# Usage: resource-accounting.sh <device> <mountpoint|""> <label-tag>
#
# Captures a resource-accounting record for an ext2 filesystem so that
# pristine-HEAD vs ext2-softupdates can be reconciled per completed
# workload incarnation.  It does NOT unmount or modify anything; the
# caller decides the state (mounted, synced/quiesced, or after unmount)
# and passes the matching label/tag.  Records:
#   - df -ik WITH header, at the current state
#   - superblock free-blocks/free-inodes and geometry (dumpe2fs -h)
#   - per-group free-block/free-inode counts (for bitmap vs superblock
#     reconciliation) and their sums
#   - e2fsck -fn (read-only) consistency
# Output: a key=value / comment record on stdout and a temp file.
#
# No production code change; test-harness only.  Requires e2fsprogs
# (dumpe2fs, e2fsck) and root for some operations (not for reads here).
#
set -u
dev=${1:-}
mp=${2:-}
tag=${3:-run}
if [ -z "$dev" ]; then
	echo "usage: $0 <device> [mountpoint] <label>" >&2
	exit 2
fi

rec=/tmp/ext2fs6c-acct-$tag-$$.txt
: > "$rec"
say() { echo "$*" >> "$rec"; }
hdr() { say ""; say "== $* =="; }

hdr "tag=$tag device=$dev mountpoint=${mp:-<none>} date=$(date -u +%FT%TZ)"
say "source_commit=${SRC_COMMIT:-unknown}"
say "script_sha256=$(sha256sum "$0" | awk '{print $1}')"

hdr "df -ik (with header), current state"
df -ik >> "$rec" 2>&1
[ -n "$mp" ] && df -ik "$mp" >> "$rec" 2>&1

hdr "superblock (dumpe2fs -h)"
dumpe2fs -h "$dev" 2>/dev/null | grep -Ei \
	"Block count|Free blocks|Reserved block count|Inode count|Free inodes|First block|Block size|Fragment size|Filesystem state|Filesystem features|Overhead clusters" \
	>> "$rec"

# Superblock free blocks/inodes (for machine reconciliation).
fb=$(dumpe2fs -h "$dev" 2>/dev/null | awk '/^Free blocks/{print $3}')
fi=$(dumpe2fs -h "$dev" 2>/dev/null | awk '/^Free inodes/{print $3}')
say "superblock_free_blocks=${fb:-?}"
say "superblock_free_inodes=${fi:-?}"

hdr "per-group free blocks/inodes (dumpe2fs) for bitmap reconciliation"
dumpe2fs "$dev" 2>/dev/null | grep -E "free blocks, .* free inodes" >> "$rec"

# Sum per-group free blocks/inodes ("N free blocks, M free inodes"); the
# bitmap range lines ("Free blocks: X-Y") are not counts and are excluded.
# Sum per-group free blocks/inodes from lines like:
#   "  31991 free blocks, 8181 free inodes, 2 directories"
# (fields: $1=free blocks, $4=free inodes; the "Free blocks: X-Y"
# bitmap-range lines are not counts and excluded).
sumfb=$(dumpe2fs "$dev" 2>/dev/null \
	| awk '/free blocks,/ {print $1}' | awk '{s+=$1} END{print s+0}')
sumfi=$(dumpe2fs "$dev" 2>/dev/null \
	| awk '/free blocks,/ {print $4}' | awk '{s+=$1} END{print s+0}')
say "sum_group_free_blocks=${sumfb:-?}"
say "sum_group_free_inodes=${sumfi:-?}"
say "reconcile_blocks(superblock - sum)=$(( ${fb:-0} - ${sumfb:-0} ))"
say "reconcile_inodes(superblock - sum)=$(( ${fi:-0} - ${sumfi:-0} ))"

hdr "e2fsck -fn (read-only)"
e2fsck -fn "$dev" 2>&1 >> "$rec"

echo "wrote $rec"
cat "$rec"
