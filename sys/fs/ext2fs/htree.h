/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2010, 2012 Zheng Liu <lz@freebsd.org>
 * Copyright (c) 2012, Vyacheslav Matyushin
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#ifndef _FS_EXT2FS_HTREE_H_
#define	_FS_EXT2FS_HTREE_H_

/* EXT3 HTree directory indexing */

#define	EXT2_HTREE_LEGACY		0
#define	EXT2_HTREE_HALF_MD4		1
#define	EXT2_HTREE_TEA			2
#define	EXT2_HTREE_LEGACY_UNSIGNED	3
#define	EXT2_HTREE_HALF_MD4_UNSIGNED	4
#define	EXT2_HTREE_TEA_UNSIGNED		5

#define	EXT2_HTREE_EOF 0x7FFFFFFF

struct ext2fs_fake_direct {
	uint32_t e2d_ino;		/* inode number of entry */
	uint16_t e2d_reclen;		/* length of this record */
	uint8_t	e2d_namlen;		/* length of string in d_name */
	uint8_t	e2d_type;		/* file type */
};

struct ext2fs_htree_count {
	uint16_t h_entries_max;
	uint16_t h_entries_num;
};

struct ext2fs_htree_entry {
	uint32_t h_hash;
	uint32_t h_blk;
};

/*
 * This goes at the end of each htree block.
 */
struct ext2fs_htree_tail {
	uint32_t ht_reserved;
	uint32_t ht_checksum;	/* crc32c(uuid+inum+dirblock) */
};

struct ext2fs_htree_root_info {
	uint32_t h_reserved1;
	uint8_t	h_hash_version;
	uint8_t	h_info_len;
	uint8_t	h_ind_levels;
	uint8_t	h_reserved2;
};

struct ext2fs_htree_root {
	struct ext2fs_fake_direct h_dot;
	char	h_dot_name[4];
	struct ext2fs_fake_direct h_dotdot;
	char	h_dotdot_name[4];
	struct ext2fs_htree_root_info h_info;
	struct ext2fs_htree_entry h_entries[0];
};

struct ext2fs_htree_node {
	struct ext2fs_fake_direct h_fake_dirent;
	struct ext2fs_htree_entry h_entries[0];
};

struct ext2fs_htree_lookup_level {
	struct buf *h_bp;
	struct ext2fs_htree_entry *h_entries;
	struct ext2fs_htree_entry *h_entry;
};

/*
 * HTree invariants
 * ================
 *
 * Depth / array layout:
 * - EXT2_HTREE_MAX_LEVELS is 4 index-node slots in h_levels[].
 * - h_levels[0] is the root; h_levels[1..3] are intermediate index nodes.
 * - The leaf directory block is reached through the selected entry of the
 *   final index node and is not another h_levels[] element.
 * - On-disk h_ind_levels values:
 *   - Without INCOMPAT_LARGEDIR: 0..2 (max 2 intermediate levels).
 *   - With INCOMPAT_LARGEDIR: 0..3 (max 3 intermediate levels).
 * - h_levels_num is always in [1, max_ind_levels + 1].
 * - Root growth is rejected when h_ind_levels reaches the feature-dependent max.
 *
 * Lookup path:
 * - Every active h_levels[i] represents exactly one index node.
 * - h_bp identifies the buffer containing that node.
 * - h_entries points inside h_bp->b_data at that node's entries.
 * - h_entry points to one entry inside h_entries.
 * - h_entry must be the child on the path to the target directory leaf.
 * - These three pointers always describe the same node.
 *
 * Entry-0 hash:
 * - The first entry in each index node has an implicit hash.
 * - Its block pointer is stored; its hash is not independently stored
 *   because the count/limit overlay occupies the first entry's hash bytes.
 * - Only entries starting at index 1 have explicit separator hashes.
 * - The implicit hash of a child node is inherited from its parent separator.
 *
 * Separator hashes:
 * - Every explicit separator hash identifies the lower boundary of the
 *   corresponding child.
 * - A sibling's separator is derived from the first entry moved into it.
 * - The original node retains its original lower boundary.
 * - Parent insertion uses the structural split position, not a global hash scan.
 * - Hash collision bits are preserved by the HTree hash/collision convention.
 *
 * Buffer ownership:
 * - h_levels[] is the active traversal path only.
 * - h_dirty[] is the explicit set of modified index buffers awaiting writeback.
 * - A buffer is registered in h_dirty[] exactly once while it needs writeback.
 * - writebuf() sets checksums, writes dirty buffers with bwrite(), clears any
 *   matching h_levels pointers, and clears the dirty set.
 * - release() releases any remaining h_levels buffers not already consumed.
 * - No buffer is written or released twice.
 * - No pointer into bp->b_data is used after bwrite()/brelse()/ownership transfer.
 */
#define	EXT2_HTREE_MAX_LEVELS	4
#define	EXT2_HTREE_MAX_DIRTY	16

struct ext2fs_htree_lookup_info {
	struct ext2fs_htree_lookup_level h_levels[EXT2_HTREE_MAX_LEVELS];
	uint32_t h_levels_num;
	struct buf *h_dirty[EXT2_HTREE_MAX_DIRTY];
	uint32_t h_dirty_num;
};

struct ext2fs_htree_sort_entry {
	uint16_t h_offset;
	uint16_t h_size;
	uint32_t h_hash;
};

#endif	/* !_FS_EXT2FS_HTREE_H_ */
