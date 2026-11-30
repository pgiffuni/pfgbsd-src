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

#include <sys/param.h>
#include <sys/endian.h>
#include <sys/systm.h>
#include <sys/namei.h>
#include <sys/bio.h>
#include <sys/buf.h>
#include <sys/endian.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/malloc.h>
#include <sys/dirent.h>
#include <sys/sdt.h>
#include <sys/sysctl.h>

#include <ufs/ufs/dir.h>

#include <fs/ext2fs/fs.h>
#include <fs/ext2fs/inode.h>
#include <fs/ext2fs/ext2_mount.h>
#include <fs/ext2fs/ext2fs.h>
#include <fs/ext2fs/fs.h>
#include <fs/ext2fs/ext2_extern.h>
#include <fs/ext2fs/ext2_dinode.h>
#include <fs/ext2fs/ext2_dir.h>
#include <fs/ext2fs/htree.h>

SDT_PROVIDER_DECLARE(ext2fs);
/*
 * ext2fs trace probe:
 * arg0: verbosity. Higher numbers give more verbose messages
 * arg1: Textual message
 */
SDT_PROBE_DEFINE2(ext2fs, , trace, htree, "int", "char*");

static void	ext2_append_entry(char *block, uint32_t blksize,
		    struct ext2fs_direct_2 *last_entry,
		    struct ext2fs_direct_2 *new_entry, int csum_size);
static int	ext2_htree_append_block(struct vnode *vp, char *data,
		    struct componentname *cnp, uint32_t blksize);
static int	ext2_htree_check_next(struct inode *ip, uint32_t hash,
		    const char *name, struct ext2fs_htree_lookup_info *info);
static int	ext2_htree_cmp_sort_entry(const void *e1, const void *e2);
static int	ext2_htree_find_leaf(struct inode *ip, const char *name,
		    int namelen, uint32_t *hash, uint8_t *hash_version,
		    struct ext2fs_htree_lookup_info *info);
static uint32_t ext2_htree_get_block(struct ext2fs_htree_entry *ep);
static uint16_t	ext2_htree_get_count(struct ext2fs_htree_entry *ep);
static uint32_t ext2_htree_get_hash(struct ext2fs_htree_entry *ep);
static uint16_t	ext2_htree_get_limit(struct ext2fs_htree_entry *ep);
static void	ext2_htree_insert_entry_to_level(struct ext2fs_htree_lookup_level *level,
		    uint32_t hash, uint32_t blk);
static void	ext2_htree_insert_entry(struct ext2fs_htree_lookup_info *info,
		    uint32_t hash, uint32_t blk);
static uint32_t	ext2_htree_node_limit(struct inode *ip);
static void	ext2_htree_set_block(struct ext2fs_htree_entry *ep,
		    uint32_t blk);
static void	ext2_htree_set_count(struct ext2fs_htree_entry *ep,
		    uint16_t cnt);
static void	ext2_htree_set_hash(struct ext2fs_htree_entry *ep,
		    uint32_t hash);
static void	ext2_htree_set_limit(struct ext2fs_htree_entry *ep,
		    uint16_t limit);
static int	ext2_htree_split_dirblock(struct inode *ip,
		    char *block1, char *block2, uint32_t blksize,
		    uint32_t *hash_seed, uint8_t hash_version,
		    uint32_t *split_hash, struct  ext2fs_direct_2 *entry);
static void	ext2_htree_release(struct ext2fs_htree_lookup_info *info);
static int	ext2_htree_track_dirty(struct ext2fs_htree_lookup_info *info,
		    struct buf *bp);
static int	ext2_htree_writebuf(struct inode *ip,
		    struct ext2fs_htree_lookup_info *info);
static uint32_t	ext2_htree_root_limit(struct inode *ip, int len);
static int	ext2_htree_split_index_node(struct inode *ip, struct vnode *dvp,
		    struct ext2fs_htree_lookup_info *info, int level,
		    uint32_t *split_hash, uint32_t *new_blknum, int *moved,
		    uint16_t *split_pos, uint32_t ins_hash, uint32_t ins_blk,
		    uint16_t ins_idx, int child_moved,
		    struct componentname *cnp);
static int	ext2_htree_grow_root(struct inode *ip, struct vnode *dvp,
		    struct ext2fs_htree_lookup_info *info, int split_level,
		    uint32_t split_hash, uint32_t new_blknum, int moved,
		    struct componentname *cnp);
static int	ext2_htree_split_index_upward(struct inode *ip, struct vnode *dvp,
		    struct ext2fs_htree_lookup_info *info, uint32_t leaf_hash,
		    uint32_t leaf_blk, int leaf_moved, struct componentname *cnp);

static inline uint8_t
ext2_htree_max_ind_levels(struct inode *ip)
{
	if (EXT2_HAS_INCOMPAT_FEATURE(ip->i_e2fs, EXT2F_INCOMPAT_LARGEDIR))
		return (EXT2_HTREE_MAX_LEVELS - 1);
	return (2);
}

int
ext2_htree_has_idx(struct inode *ip)
{
	if (EXT2_HAS_COMPAT_FEATURE(ip->i_e2fs, EXT2F_COMPAT_DIRHASHINDEX) &&
	    ip->i_flag & IN_E3INDEX)
		return (1);
	else
		return (0);
}

static int
ext2_htree_check_next(struct inode *ip, uint32_t hash, const char *name,
    struct ext2fs_htree_lookup_info *info)
{
	struct vnode *vp = ITOV(ip);
	struct ext2fs_htree_lookup_level *level;
	struct buf *bp;
	uint32_t next_hash;
	int idx = info->h_levels_num - 1;
	int levels = 0;

	do {
		level = &info->h_levels[idx];
		level->h_entry++;
		if (level->h_entry < level->h_entries +
		    ext2_htree_get_count(level->h_entries))
			break;
		if (idx == 0)
			return (0);
		idx--;
		levels++;
	} while (1);

	next_hash = ext2_htree_get_hash(level->h_entry);
	if ((hash & 1) == 0) {
		if (hash != (next_hash & ~1))
			return (0);
	}

	while (levels > 0) {
		levels--;
		if (ext2_blkatoff(vp, ext2_htree_get_block(level->h_entry) *
		    ip->i_e2fs->e2fs_bsize, NULL, &bp) != 0)
			return (0);
		level = &info->h_levels[idx + 1];
		brelse(level->h_bp);
		level->h_bp = bp;
		level->h_entry = level->h_entries =
		    ((struct ext2fs_htree_node *)bp->b_data)->h_entries;
	}

	return (1);
}

static uint32_t
ext2_htree_get_block(struct ext2fs_htree_entry *ep)
{
	return (le32toh(ep->h_blk) & 0x00FFFFFF);
}

static void
ext2_htree_set_block(struct ext2fs_htree_entry *ep, uint32_t blk)
{
	ep->h_blk = htole32(blk);
}

static uint16_t
ext2_htree_get_count(struct ext2fs_htree_entry *ep)
{
	return (le16toh(((struct ext2fs_htree_count *)(ep))->h_entries_num));
}

static void
ext2_htree_set_count(struct ext2fs_htree_entry *ep, uint16_t cnt)
{
	((struct ext2fs_htree_count *)(ep))->h_entries_num = htole16(cnt);
}

static uint32_t
ext2_htree_get_hash(struct ext2fs_htree_entry *ep)
{
	return (le32toh(ep->h_hash));
}

static uint16_t
ext2_htree_get_limit(struct ext2fs_htree_entry *ep)
{
	return (le16toh(((struct ext2fs_htree_count *)(ep))->h_entries_max));
}

static void
ext2_htree_set_hash(struct ext2fs_htree_entry *ep, uint32_t hash)
{
	ep->h_hash = htole32(hash);
}

static void
ext2_htree_set_limit(struct ext2fs_htree_entry *ep, uint16_t limit)
{
	((struct ext2fs_htree_count *)(ep))->h_entries_max = htole16(limit);
}

static void
ext2_htree_release(struct ext2fs_htree_lookup_info *info)
{
	u_int i, j;

	for (i = 0; i < info->h_dirty_num; i++) {
		struct buf *bp = info->h_dirty[i];

		if (bp == NULL)
			continue;
		for (j = 0; j < info->h_levels_num; j++) {
			if (info->h_levels[j].h_bp == bp)
				info->h_levels[j].h_bp = NULL;
		}
		brelse(bp);
		info->h_dirty[i] = NULL;
	}
	info->h_dirty_num = 0;

	for (i = 0; i < info->h_levels_num; i++) {
		if (info->h_levels[i].h_bp != NULL) {
			brelse(info->h_levels[i].h_bp);
			info->h_levels[i].h_bp = NULL;
		}
	}
	info->h_levels_num = 0;
}

static int
ext2_htree_is_dirty(const struct ext2fs_htree_lookup_info *info,
    const struct buf *bp)
{
	u_int i;

	for (i = 0; i < info->h_dirty_num; i++) {
		if (info->h_dirty[i] == bp)
			return (1);
	}
	return (0);
}

static int
ext2_htree_track_dirty(struct ext2fs_htree_lookup_info *info, struct buf *bp)
{
	u_int i;

	if (bp == NULL)
		return (EINVAL);

	for (i = 0; i < info->h_dirty_num; i++) {
		if (info->h_dirty[i] == bp)
			return (0);
	}

	if (info->h_dirty_num >= EXT2_HTREE_MAX_DIRTY)
		return (ENOSPC);

	info->h_dirty[info->h_dirty_num++] = bp;
	return (0);
}

static uint32_t
ext2_htree_root_limit(struct inode *ip, int len)
{
	struct m_ext2fs *fs;
	uint32_t space;

	fs = ip->i_e2fs;
	space = ip->i_e2fs->e2fs_bsize - EXT2_DIR_REC_LEN(1) -
	    EXT2_DIR_REC_LEN(2) - len;

	if (EXT2_HAS_RO_COMPAT_FEATURE(fs, EXT2F_ROCOMPAT_METADATA_CKSUM))
		space -= sizeof(struct ext2fs_htree_tail);

	return (space / sizeof(struct ext2fs_htree_entry));
}

static uint32_t
ext2_htree_node_limit(struct inode *ip)
{
	struct m_ext2fs *fs;
	uint32_t space;

	fs = ip->i_e2fs;
	space = fs->e2fs_bsize - EXT2_DIR_REC_LEN(0);

	if (EXT2_HAS_RO_COMPAT_FEATURE(fs, EXT2F_ROCOMPAT_METADATA_CKSUM))
		space -= sizeof(struct ext2fs_htree_tail);

	return (space / sizeof(struct ext2fs_htree_entry));
}

static void
ext2_get_hash_seed(struct ext2fs* es, uint32_t* seed)
{

	for (int i = 0; i < 4; i++)
		seed[i] = le32toh(es->e3fs_hash_seed[i]);
}

static int
ext2_htree_find_leaf(struct inode *ip, const char *name, int namelen,
    uint32_t *hash, uint8_t *hash_ver,
    struct ext2fs_htree_lookup_info *info)
{
	struct vnode *vp;
	struct ext2fs *fs;
	struct m_ext2fs *m_fs;
	struct buf *bp = NULL;
	struct ext2fs_htree_root *rootp;
	struct ext2fs_htree_entry *entp, *start, *end, *middle, *found;
	struct ext2fs_htree_lookup_level *level_info;
	uint32_t hash_major = 0, hash_minor = 0;
	uint32_t levels, cnt;
	uint32_t hash_seed[4];
	uint8_t hash_version;

	if (name == NULL || info == NULL)
		return (-1);

	vp = ITOV(ip);
	fs = ip->i_e2fs->e2fs;
	m_fs = ip->i_e2fs;

	if (ext2_blkatoff(vp, 0, NULL, &bp) != 0)
		return (-1);

	info->h_levels_num = 1;
	info->h_levels[0].h_bp = bp;
	rootp = (struct ext2fs_htree_root *)bp->b_data;
	if (rootp->h_info.h_hash_version != EXT2_HTREE_LEGACY &&
	    rootp->h_info.h_hash_version != EXT2_HTREE_HALF_MD4 &&
	    rootp->h_info.h_hash_version != EXT2_HTREE_TEA)
		goto error;

	hash_version = rootp->h_info.h_hash_version;
	if (hash_version <= EXT2_HTREE_TEA)
		hash_version += m_fs->e2fs_uhash;
	*hash_ver = hash_version;

	ext2_get_hash_seed(fs, hash_seed);
	ext2_htree_hash(name, namelen, hash_seed,
	    hash_version, &hash_major, &hash_minor);
	*hash = hash_major;

	if ((levels = rootp->h_info.h_ind_levels) > ext2_htree_max_ind_levels(ip))
		goto error;

	entp = (struct ext2fs_htree_entry *)(((char *)&rootp->h_info) +
	    rootp->h_info.h_info_len);

	if (ext2_htree_get_limit(entp) !=
	    ext2_htree_root_limit(ip, rootp->h_info.h_info_len))
		goto error;

	while (1) {
		cnt = ext2_htree_get_count(entp);
		if (cnt == 0 || cnt > ext2_htree_get_limit(entp))
			goto error;

		start = entp + 1;
		end = entp + cnt - 1;
		while (start <= end) {
			middle = start + (end - start) / 2;
			if (ext2_htree_get_hash(middle) > hash_major)
				end = middle - 1;
			else
				start = middle + 1;
		}
		found = start - 1;

		level_info = &(info->h_levels[info->h_levels_num - 1]);
		level_info->h_bp = bp;
		level_info->h_entries = entp;
		level_info->h_entry = found;
		if (levels == 0)
			return (0);
		levels--;
		if (ext2_blkatoff(vp,
		    ext2_htree_get_block(found) * m_fs->e2fs_bsize,
		    NULL, &bp) != 0)
			goto error;
		entp = ((struct ext2fs_htree_node *)bp->b_data)->h_entries;
		info->h_levels_num++;
		info->h_levels[info->h_levels_num - 1].h_bp = bp;
	}

error:
	ext2_htree_release(info);
	return (-1);
}

/*
 * Try to lookup a directory entry in HTree index
 */
int
ext2_htree_lookup(struct inode *ip, const char *name, int namelen,
    struct buf **bpp, int *entryoffp, doff_t *offp,
    doff_t *prevoffp, doff_t *endusefulp,
    struct ext2fs_searchslot *ss)
{
	struct vnode *vp;
	struct ext2fs_htree_lookup_info info;
	struct ext2fs_htree_entry *leaf_node;
	struct m_ext2fs *m_fs;
	struct buf *bp;
	uint32_t blk;
	uint32_t dirhash;
	uint32_t bsize;
	uint8_t hash_version;
	int search_next;
	int found = 0;

	m_fs = ip->i_e2fs;
	bsize = m_fs->e2fs_bsize;
	vp = ITOV(ip);

	/* TODO: print error msg because we don't lookup '.' and '..' */

	memset(&info, 0, sizeof(info));
	if (ext2_htree_find_leaf(ip, name, namelen, &dirhash,
	    &hash_version, &info))
		return (-1);

	do {
		leaf_node = info.h_levels[info.h_levels_num - 1].h_entry;
		blk = ext2_htree_get_block(leaf_node);
		if (ext2_blkatoff(vp, blk * bsize, NULL, &bp) != 0) {
			ext2_htree_release(&info);
			return (-1);
		}

		*offp = blk * bsize;
		*entryoffp = 0;
		*prevoffp = blk * bsize;
		*endusefulp = blk * bsize;

		if (ss->slotstatus == NONE) {
			ss->slotoffset = -1;
			ss->slotfreespace = 0;
		}

		if (ext2_search_dirblock(ip, bp->b_data, &found,
		    name, namelen, entryoffp, offp, prevoffp,
		    endusefulp, ss) != 0) {
			brelse(bp);
			ext2_htree_release(&info);
			return (-1);
		}

		if (found) {
			*bpp = bp;
			ext2_htree_release(&info);
			return (0);
		}

		brelse(bp);
		search_next = ext2_htree_check_next(ip, dirhash, name, &info);
	} while (search_next);

	ext2_htree_release(&info);
	return (ENOENT);
}

static int
ext2_htree_append_block(struct vnode *vp, char *data,
    struct componentname *cnp, uint32_t blksize)
{
	struct iovec aiov;
	struct uio auio;
	struct inode *dp = VTOI(vp);
	uint64_t cursize, newsize;
	int error;

	cursize = roundup(dp->i_size, blksize);
	newsize = cursize + blksize;

	auio.uio_offset = cursize;
	auio.uio_resid = blksize;
	aiov.iov_len = blksize;
	aiov.iov_base = data;
	auio.uio_iov = &aiov;
	auio.uio_iovcnt = 1;
	auio.uio_rw = UIO_WRITE;
	auio.uio_segflg = UIO_SYSSPACE;
	auio.uio_td = NULL;
	error = VOP_WRITE(vp, &auio, IO_SYNC, cnp->cn_cred);
	if (!error)
		dp->i_size = newsize;

	return (error);
}

static int
ext2_htree_writebuf(struct inode *ip, struct ext2fs_htree_lookup_info *info)
{
	u_int i, j;
	int error;

	for (i = 0; i < info->h_dirty_num; i++) {
		struct buf *bp = info->h_dirty[i];

		if (bp == NULL)
			continue;
		ext2_dx_csum_set(ip, (struct ext2fs_direct_2 *)bp->b_data);
		error = bwrite(bp);
		if (error != 0) {
			/*
			 * Write failed. bwrite() releases the buffer on both
			 * success and failure; we must NOT brelse() it again.
			 * Clear tracking pointers for the failed buffer and all
			 * remaining tracked buffers to avoid double-release.
			 */
			for (j = 0; j < info->h_levels_num; j++) {
				if (info->h_levels[j].h_bp == bp)
					info->h_levels[j].h_bp = NULL;
			}
			info->h_dirty[i] = NULL;
			for (j = i + 1; j < info->h_dirty_num; j++) {
				struct buf *rbp = info->h_dirty[j];

				if (rbp == NULL)
					continue;
				for (u_int k = 0; k < info->h_levels_num; k++) {
					if (info->h_levels[k].h_bp == rbp)
						info->h_levels[k].h_bp = NULL;
				}
				brelse(rbp);
				info->h_dirty[j] = NULL;
			}
			info->h_dirty_num = 0;
			return (error);
		}
		/* Write succeeded; bwrite() released the buffer; clear tracking. */
		for (j = 0; j < info->h_levels_num; j++) {
			if (info->h_levels[j].h_bp == bp)
				info->h_levels[j].h_bp = NULL;
		}
		info->h_dirty[i] = NULL;
	}
	info->h_dirty_num = 0;
	return (0);
}

static void
ext2_htree_insert_entry_to_level(struct ext2fs_htree_lookup_level *level,
    uint32_t hash, uint32_t blk)
{
	struct ext2fs_htree_entry *target;
	int entries_num;

	target = level->h_entry + 1;
	entries_num = ext2_htree_get_count(level->h_entries);

	memmove(target + 1, target, (char *)(level->h_entries + entries_num) -
	    (char *)target);
	ext2_htree_set_block(target, blk);
	ext2_htree_set_hash(target, hash);
	ext2_htree_set_count(level->h_entries, entries_num + 1);
}

/*
 * Insert an index entry to the index node.
 */
static void
ext2_htree_insert_entry(struct ext2fs_htree_lookup_info *info,
    uint32_t hash, uint32_t blk)
{
	struct ext2fs_htree_lookup_level *level;

	level = &info->h_levels[info->h_levels_num - 1];
	ext2_htree_insert_entry_to_level(level, hash, blk);
}

/*
 * Compare two entry sort descriptors by name hash value.
 * This is used together with qsort.
 */
static int
ext2_htree_cmp_sort_entry(const void *e1, const void *e2)
{
	const struct ext2fs_htree_sort_entry *entry1, *entry2;

	entry1 = (const struct ext2fs_htree_sort_entry *)e1;
	entry2 = (const struct ext2fs_htree_sort_entry *)e2;

	if (le32toh(entry1->h_hash) < le32toh(entry2->h_hash))
		return (-1);
	if (le32toh(entry1->h_hash) > le32toh(entry2->h_hash))
		return (1);
	return (0);
}

/*
 * Split an index node at the given level and insert a new entry into the
 * appropriate half.
 *
 * ins_idx is the insertion index in the original unsplit node (0-based).
 * The new entry (ins_hash, ins_blk) is inserted at ins_idx after split.
 *
 * On success:
 * - both halves are registered dirty,
 * - split_hash/new_blknum describe the sibling to insert into the parent,
 * - moved is true when the selected h_entry ended up in the sibling,
 * - h_levels[level] points at the node containing the selected entry.
 */
static int
ext2_htree_split_index_node(struct inode *ip, struct vnode *dvp,
    struct ext2fs_htree_lookup_info *info, int level, uint32_t *split_hash,
    uint32_t *new_blknum, int *moved, uint16_t *split_pos,
    uint32_t ins_hash, uint32_t ins_blk, uint16_t ins_idx,
    int child_moved, struct componentname *cnp)
{
	struct ext2fs_htree_entry *entries, *dst_entries;
	struct ext2fs_htree_node *dst_node;
	struct buf *src_bp, *dst_bp;
	struct m_ext2fs *m_fs;
	uint32_t blksize;
	uint64_t cursize;
	uint32_t blknum;
	uint16_t orig_count, src_ent_num, dst_ent_num;
	uint16_t orig_sel, sel_after;
	char *newidxblock;
	int error;

	*moved = 0;
	if (split_pos != NULL)
		*split_pos = 0;
	if (level < 0 || level >= (int)info->h_levels_num)
		return (EINVAL);

	src_bp = info->h_levels[level].h_bp;
	entries = info->h_levels[level].h_entries;
	if (src_bp == NULL || entries == NULL ||
	    info->h_levels[level].h_entry == NULL)
		return (EINVAL);

	m_fs = ip->i_e2fs;
	blksize = m_fs->e2fs_bsize;
	orig_count = ext2_htree_get_count(entries);
	if (orig_count < 2 || ins_idx > orig_count)
		return (EIO);

	orig_sel = (uint16_t)(info->h_levels[level].h_entry - entries);
	if (orig_sel >= orig_count)
		return (EIO);

	/*
	 * Compute split point and the selected traversal path before mutating.
	 * The split occurs at src_ent_num in the original node; insertion may
	 * shift that boundary by 1 when ins_idx <= src_ent_num.
	 */
	src_ent_num = orig_count / 2;
	dst_ent_num = orig_count - src_ent_num;
	if (src_ent_num < 1 || dst_ent_num < 1)
		return (EIO);

	if (child_moved)
		sel_after = ins_idx;
	else {
		sel_after = orig_sel;
		if (orig_sel >= ins_idx)
			sel_after++;
	}

	if (ins_idx <= src_ent_num) {
		uint16_t src_after = src_ent_num + 1;
		uint16_t dst_after = dst_ent_num;

		if (src_after > ext2_htree_get_limit(entries) ||
		    dst_after > ext2_htree_node_limit(ip))
			return (EIO);
		*moved = (sel_after >= src_after);
	} else {
		uint16_t src_after = src_ent_num;
		uint16_t dst_after = dst_ent_num + 1;

		if (src_after > ext2_htree_get_limit(entries) ||
		    dst_after > ext2_htree_node_limit(ip))
			return (EIO);
		*moved = (sel_after >= src_ent_num);
	}

	*split_hash = ext2_htree_get_hash(entries + src_ent_num);
	if (split_pos != NULL)
		*split_pos = src_ent_num;
	*new_blknum = 0;

	newidxblock = malloc(blksize, M_TEMP, M_WAITOK | M_ZERO);
	dst_node = (struct ext2fs_htree_node *)newidxblock;
	dst_node->h_fake_dirent.e2d_reclen = htole16(blksize);

	cursize = roundup(ip->i_size, blksize);
	blknum = (uint32_t)(cursize / blksize);

	ext2_dx_csum_set(ip, (struct ext2fs_direct_2 *)newidxblock);
	error = ext2_htree_append_block(dvp, newidxblock, cnp, blksize);
	free(newidxblock, M_TEMP);
	if (error != 0)
		return (error);

	error = ext2_blkatoff(dvp, cursize, NULL, &dst_bp);
	if (error != 0) {
		/*
		 * Block was appended but blkatoff failed. Truncate to remove
		 * the orphaned block. Capture truncate error but preserve
		 * the original blkatoff error.
		 */
		int trunc_error = ext2_truncate(dvp, (off_t)(cursize - blksize), IO_SYNC,
		    cnp->cn_cred, curthread);
		if (trunc_error && error == 0)
			error = trunc_error;
		return (error);
	}

	dst_node = (struct ext2fs_htree_node *)dst_bp->b_data;
	dst_entries = dst_node->h_entries;

	/*
	 * Track the new sibling (dst_bp) first, then the shortened original
	 * (src_bp). ext2_htree_writebuf() writes in registration order, so this
	 * ensures the sibling is persisted before the original node is shortened.
	 * If a crash occurs after dst_bp is written but before src_bp, both
	 * children are valid on disk (just not yet referenced by parent). If a
	 * crash occurs after src_bp is written, both are valid and referenced.
	 */
	error = ext2_htree_track_dirty(info, dst_bp);
	if (error != 0) {
		/*
		 * Failed to track destination buffer. The block was appended but
		 * is not referenced by any index. Release buffer and truncate.
		 * Capture truncate error but preserve original tracking error.
		 */
		int trunc_error = ext2_truncate(dvp, (off_t)(cursize - blksize), IO_SYNC,
		    cnp->cn_cred, curthread);
		if (trunc_error && error == 0)
			error = trunc_error;
		brelse(dst_bp);
		return (error);
	}
	error = ext2_htree_track_dirty(info, src_bp);
	if (error != 0) {
		/*
		 * Failed to track source buffer. Destination is already tracked.
		 * The appended block will be written by writebuf() but not
		 * referenced. Truncate the orphaned block, leave dst_bp tracked
		 * for caller's release() to handle, and return error.
		 */
		int trunc_error = ext2_truncate(dvp, (off_t)(cursize - blksize), IO_SYNC,
		    cnp->cn_cred, curthread);
		if (trunc_error && error == 0)
			error = trunc_error;
		return (error);
	}

	memcpy(dst_entries, entries + src_ent_num,
	    dst_ent_num * sizeof(struct ext2fs_htree_entry));
	ext2_htree_set_count(dst_entries, dst_ent_num);
	ext2_htree_set_limit(dst_entries, ext2_htree_node_limit(ip));
	ext2_htree_set_count(entries, src_ent_num);

	if (ins_idx <= src_ent_num) {
		struct ext2fs_htree_entry *target = entries + ins_idx;
		uint16_t c = ext2_htree_get_count(entries);

		memmove(target + 1, target,
		    (char *)(entries + c) - (char *)target);
		ext2_htree_set_block(target, ins_blk);
		ext2_htree_set_hash(target, ins_hash);
		ext2_htree_set_count(entries, c + 1);
	} else {
		struct ext2fs_htree_entry *target =
		    dst_entries + (ins_idx - src_ent_num);
		uint16_t c = ext2_htree_get_count(dst_entries);

		memmove(target + 1, target,
		    (char *)(dst_entries + c) - (char *)target);
		ext2_htree_set_block(target, ins_blk);
		ext2_htree_set_hash(target, ins_hash);
		ext2_htree_set_count(dst_entries, c + 1);
	}

	if (ins_idx <= src_ent_num) {
		/* insertion in original half; boundary shifted by 1 */
		if (*moved) {
			info->h_levels[level].h_entry = dst_entries +
			    (sel_after - (src_ent_num + 1));
			info->h_levels[level].h_entries = dst_entries;
			info->h_levels[level].h_bp = dst_bp;
		} else {
			info->h_levels[level].h_entry = entries + sel_after;
			info->h_levels[level].h_entries = entries;
			info->h_levels[level].h_bp = src_bp;
		}
	} else {
		if (*moved) {
			info->h_levels[level].h_entry = dst_entries +
			    (sel_after - src_ent_num);
			info->h_levels[level].h_entries = dst_entries;
			info->h_levels[level].h_bp = dst_bp;
		} else {
			info->h_levels[level].h_entry = entries + sel_after;
			info->h_levels[level].h_entries = entries;
			info->h_levels[level].h_bp = src_bp;
		}
	}

	ip->i_flag |= IN_CHANGE | IN_UPDATE;
	*new_blknum = blknum;
	return (0);
}

/*
 * The root keeps its special layout. Two new intermediate nodes are created
 * and the old root children (plus the new sibling produced by the split below
 * root) are distributed across them. The new sibling is inserted at the
 * structural position root_child_idx + child_moved.
 *
 * split_level is the h_levels index of the node that was split below root:
 * - 1 when root points to index nodes (h_ind_levels >= 1)
 * - -1 when root points directly to leaf blocks (h_ind_levels == 0)
 *
 * On success the active traversal path is reconstructed so that h_levels[0]
 * is root, h_levels[1] is the selected new intermediate, and any previous
 * h_levels[1..old_levels_num-1] are shifted to [2..old_levels_num].
 */
static int
ext2_htree_grow_root(struct inode *ip, struct vnode *dvp,
    struct ext2fs_htree_lookup_info *info, int split_level,
    uint32_t split_hash, uint32_t new_blknum, int child_moved,
    struct componentname *cnp)
{
	struct m_ext2fs *m_fs;
	struct ext2fs_htree_root *root;
	struct ext2fs_htree_node *node_a, *node_b;
	struct ext2fs_htree_lookup_level old_levels[EXT2_HTREE_MAX_LEVELS];
	struct buf *root_bp, *bp_a = NULL, *bp_b = NULL;
	char *idxblock_a = NULL, *idxblock_b = NULL;
	uint32_t blksize;
	uint64_t cursize;
	uint32_t blknum_a, blknum_b;
	uint32_t *child_blocks = NULL, *child_hashes = NULL;
	uint16_t old_count, total, first_half, second_half;
	uint16_t root_child_idx, insert_pos, selected_idx;
	uint32_t old_levels_num;
	int error, i;
	int selected_in_b;
	uint64_t orig_i_size = 0;

	m_fs = ip->i_e2fs;
	blksize = m_fs->e2fs_bsize;
	root_bp = info->h_levels[0].h_bp;
	if (root_bp == NULL)
		return (EINVAL);
	root = (struct ext2fs_htree_root *)root_bp->b_data;

	if (root->h_info.h_ind_levels >= ext2_htree_max_ind_levels(ip))
		return (ENOSPC);
	if (info->h_levels_num >= ext2_htree_max_ind_levels(ip) + 1)
		return (ENOSPC);

	old_count = ext2_htree_get_count(root->h_entries);
	if (old_count == 0 ||
	    old_count > ext2_htree_get_limit(root->h_entries))
		return (EIO);

	if (split_level == 1) {
		if (info->h_levels_num < 2 ||
		    info->h_levels[0].h_entry == NULL ||
		    info->h_levels[0].h_entries == NULL)
			return (EINVAL);
		root_child_idx = (uint16_t)(info->h_levels[0].h_entry -
		    info->h_levels[0].h_entries);
	} else if (split_level == -1) {
		if (info->h_levels_num != 1 ||
		    info->h_levels[0].h_entry == NULL ||
		    info->h_levels[0].h_entries == NULL)
			return (EINVAL);
		root_child_idx = (uint16_t)(info->h_levels[0].h_entry -
		    info->h_levels[0].h_entries);
	} else {
		return (EINVAL);
	}

	if (root_child_idx >= old_count)
		return (EIO);
	/*
	 * The new sibling is always inserted immediately after the original
	 * child in the parent's ordered child list. The selected traversal
	 * path is separate: retain root_child_idx when the selected entry
	 * stayed in the original child, or select root_child_idx + 1 when it
	 * moved to the new sibling.
	 */
	insert_pos = root_child_idx + 1;
	if (insert_pos > old_count)
		return (EIO);

	old_levels_num = info->h_levels_num;
	for (i = 0; i < EXT2_HTREE_MAX_LEVELS; i++)
		old_levels[i] = info->h_levels[i];

	child_blocks = malloc((old_count + 1) * sizeof(uint32_t), M_TEMP,
	    M_WAITOK);
	child_hashes = malloc((old_count + 1) * sizeof(uint32_t), M_TEMP,
	    M_WAITOK);

	child_blocks[0] = ext2_htree_get_block(root->h_entries);
	child_hashes[0] = 0;
	for (i = 1; i < old_count; i++) {
		child_blocks[i] = ext2_htree_get_block(root->h_entries + i);
		child_hashes[i] = ext2_htree_get_hash(root->h_entries + i);
	}

	for (i = old_count; i > insert_pos; i--) {
		child_blocks[i] = child_blocks[i - 1];
		child_hashes[i] = child_hashes[i - 1];
	}
	child_blocks[insert_pos] = new_blknum;
	child_hashes[insert_pos] = split_hash;

	total = old_count + 1;
	first_half = (total + 1) / 2;
	second_half = total - first_half;
	if (first_half < 1 || second_half < 1) {
		error = EIO;
		goto fail;
	}

	orig_i_size = ip->i_size;

	idxblock_a = malloc(blksize, M_TEMP, M_WAITOK | M_ZERO);
	node_a = (struct ext2fs_htree_node *)idxblock_a;
	node_a->h_fake_dirent.e2d_reclen = htole16(blksize);
	cursize = roundup(ip->i_size, blksize);
	blknum_a = (uint32_t)(cursize / blksize);
	ext2_dx_csum_set(ip, (struct ext2fs_direct_2 *)idxblock_a);
	error = ext2_htree_append_block(dvp, idxblock_a, cnp, blksize);
	if (error != 0)
		goto fail;
	error = ext2_blkatoff(dvp, cursize, NULL, &bp_a);
	if (error != 0)
		goto fail;
	node_a = (struct ext2fs_htree_node *)bp_a->b_data;

	idxblock_b = malloc(blksize, M_TEMP, M_WAITOK | M_ZERO);
	node_b = (struct ext2fs_htree_node *)idxblock_b;
	node_b->h_fake_dirent.e2d_reclen = htole16(blksize);
	cursize = roundup(ip->i_size, blksize);
	blknum_b = (uint32_t)(cursize / blksize);
	ext2_dx_csum_set(ip, (struct ext2fs_direct_2 *)idxblock_b);
	error = ext2_htree_append_block(dvp, idxblock_b, cnp, blksize);
	if (error != 0)
		goto fail;
	error = ext2_blkatoff(dvp, cursize, NULL, &bp_b);
	if (error != 0)
		goto fail;
	node_b = (struct ext2fs_htree_node *)bp_b->b_data;

	ext2_htree_set_count(node_a->h_entries, first_half);
	ext2_htree_set_limit(node_a->h_entries, ext2_htree_node_limit(ip));
	ext2_htree_set_block(node_a->h_entries, child_blocks[0]);
	for (i = 1; i < first_half; i++) {
		ext2_htree_set_block(node_a->h_entries + i, child_blocks[i]);
		ext2_htree_set_hash(node_a->h_entries + i, child_hashes[i]);
	}

	ext2_htree_set_count(node_b->h_entries, second_half);
	ext2_htree_set_limit(node_b->h_entries, ext2_htree_node_limit(ip));
	ext2_htree_set_block(node_b->h_entries, child_blocks[first_half]);
	for (i = 1; i < second_half; i++) {
		ext2_htree_set_block(node_b->h_entries + i,
		    child_blocks[first_half + i]);
		ext2_htree_set_hash(node_b->h_entries + i,
		    child_hashes[first_half + i]);
	}

	selected_idx = root_child_idx + (child_moved ? 1 : 0);
	selected_in_b = selected_idx >= first_half;

	if (old_levels_num > ext2_htree_max_ind_levels(ip)) {
		error = ENOSPC;
		goto fail;
	}

	/*
	 * Track buffers before mutating root. A/B are new buffers; root may
	 * already be tracked. If tracking fails, release untracked buffers and
	 * leave root unchanged.
	 */
	error = ext2_htree_track_dirty(info, bp_a);
	if (error != 0)
		goto fail;
	error = ext2_htree_track_dirty(info, bp_b);
	if (error != 0)
		goto fail;
	error = ext2_htree_track_dirty(info, root_bp);
	if (error != 0)
		goto fail;

	ext2_htree_set_count(root->h_entries, 2);
	ext2_htree_set_block(root->h_entries, blknum_a);
	ext2_htree_set_block(root->h_entries + 1, blknum_b);
	ext2_htree_set_hash(root->h_entries + 1, child_hashes[first_half]);
	root->h_info.h_ind_levels++;

	node_a = (struct ext2fs_htree_node *)bp_a->b_data;
	node_b = (struct ext2fs_htree_node *)bp_b->b_data;

	for (i = old_levels_num - 1; i >= 1; i--)
		info->h_levels[i + 1] = old_levels[i];
	info->h_levels_num = old_levels_num + 1;

	info->h_levels[0].h_bp = root_bp;
	info->h_levels[0].h_entries = root->h_entries;
	info->h_levels[0].h_entry = root->h_entries + (selected_in_b ? 1 : 0);

	if (selected_in_b) {
		info->h_levels[1].h_bp = bp_b;
		info->h_levels[1].h_entries = node_b->h_entries;
		info->h_levels[1].h_entry = node_b->h_entries +
		    (selected_idx - first_half);
	} else {
		info->h_levels[1].h_bp = bp_a;
		info->h_levels[1].h_entries = node_a->h_entries;
		info->h_levels[1].h_entry = node_a->h_entries + selected_idx;
	}

	free(idxblock_a, M_TEMP);
	idxblock_a = NULL;
	free(idxblock_b, M_TEMP);
	idxblock_b = NULL;
	free(child_blocks, M_TEMP);
	child_blocks = NULL;
	free(child_hashes, M_TEMP);
	child_hashes = NULL;
	ip->i_flag |= IN_CHANGE | IN_UPDATE;
	return (0);

fail:
	if (bp_b != NULL && !ext2_htree_is_dirty(info, bp_b))
		brelse(bp_b);
	if (bp_a != NULL && !ext2_htree_is_dirty(info, bp_a))
		brelse(bp_a);
	if (orig_i_size != 0 && ip->i_size > orig_i_size) {
		/*
		 * One or both intermediate blocks were appended but root
		 * was not modified. Truncate to remove orphaned blocks.
		 * Capture truncate error but preserve original error.
		 */
		int trunc_error = ext2_truncate(dvp, (off_t)orig_i_size, IO_SYNC,
		    cnp->cn_cred, curthread);
		if (trunc_error && error == 0)
			error = trunc_error;
	}
	free(idxblock_a, M_TEMP);
	free(idxblock_b, M_TEMP);
	free(child_blocks, M_TEMP);
	free(child_hashes, M_TEMP);
	return (error);
}
/*
 * Insert a new leaf block entry (split_hash, leaf_blk) into the index tree
 * after a directory leaf split. Propagates index splits upward as needed and
 * grows the root when required.
 *
 * The active path in info must identify the leaf's parent index entry.
 * On success, info points at the index entry for the leaf block where the
 * new directory entry should be inserted (original or sibling leaf).
 */
static int
ext2_htree_split_index_upward(struct inode *ip, struct vnode *dvp,
    struct ext2fs_htree_lookup_info *info, uint32_t leaf_hash,
    uint32_t leaf_blk, int leaf_moved, struct componentname *cnp)
{
	struct ext2fs_htree_root *root;
	struct ext2fs_htree_entry *entries;
	uint32_t split_hash, new_blknum;
	int level, error;
	int moved;
	uint16_t split_pos;
	int child_moved;

	if (info->h_levels_num < 1)
		return (EINVAL);

	root = (struct ext2fs_htree_root *)info->h_levels[0].h_bp->b_data;

	/*
	 * Pre-check: if insertion propagates to a full root and depth is already
	 * at maximum, fail cleanly before modifying the tree.
	 */
	{
		int i;
		int need_growth = 1;

		for (i = (int)info->h_levels_num - 1; i >= 0; i--) {
			struct ext2fs_htree_entry *e = info->h_levels[i].h_entries;
			uint16_t c = ext2_htree_get_count(e);
			uint16_t l = ext2_htree_get_limit(e);
			if (c > l)
				return (EIO);
			if (c < l) {
				need_growth = 0;
				break;
			}
		}
		if (need_growth &&
		    root->h_info.h_ind_levels >= ext2_htree_max_ind_levels(ip))
			return (ENOSPC);
	}

	level = (int)info->h_levels_num - 1;
	split_hash = leaf_hash;
	new_blknum = leaf_blk;
	child_moved = leaf_moved;

	/*
	 * Insert the new leaf sibling into its parent index node. If that node
	 * is full, split it and propagate the new index sibling upward.
	 */
	for (;;) {
		struct ext2fs_htree_lookup_level *lvl;
		uint16_t count, limit;
		uint16_t insert_at;

		lvl = &info->h_levels[level];
		entries = lvl->h_entries;
		if (entries == NULL || lvl->h_entry == NULL)
			return (EINVAL);

		count = ext2_htree_get_count(entries);
		limit = ext2_htree_get_limit(entries);
		if (count > limit)
			return (EIO);

		if (count < limit) {
			/*
			 * Insert new sibling after the current child entry.
			 * h_entry points at the child that was split; the new
			 * sibling belongs immediately after it.
			 */
			insert_at = (uint16_t)(lvl->h_entry - entries);
			if (insert_at >= count)
				return (EIO);
			if (ext2_htree_track_dirty(info, lvl->h_bp) != 0)
				return (ENOSPC);
			{
				struct ext2fs_htree_entry *target;

				target = entries + insert_at + 1;
				memmove(target + 1, target,
				    (char *)(entries + count) - (char *)target);
				ext2_htree_set_block(target, new_blknum);
				ext2_htree_set_hash(target, split_hash);
				ext2_htree_set_count(entries, count + 1);
			}
			if (child_moved)
				lvl->h_entry = entries + insert_at + 1;
			return (0);
		}

		/* Node full: split it. */
		if (level == 0) {
			/*
			 * Root full. Check maximum depth before modifying.
			 */
			if (root->h_info.h_ind_levels >=
			    ext2_htree_max_ind_levels(ip))
				return (ENOSPC);
			error = ext2_htree_grow_root(ip, dvp, info,
			    info->h_levels_num == 1 ? -1 : 1,
			    split_hash, new_blknum, child_moved, cnp);
			return (error);
		}

		/*
		 * Split this index node and insert the pending child sibling.
		 * split_index_node updates the level to point at the node
		 * containing the selected h_entry.
		 */
		{
			uint16_t ins_idx;

			ins_idx = (uint16_t)(lvl->h_entry - entries) + 1;
			moved = 0;
			split_pos = 0;
			error = ext2_htree_split_index_node(ip, dvp, info, level,
			    &split_hash, &new_blknum, &moved, &split_pos,
			    split_hash, new_blknum, ins_idx, child_moved, cnp);
			if (error != 0)
				return (error);
			child_moved = moved;
		}
		level--;
	}
}

/*
 * Append an entry to the end of the directory block.
 */
static void
ext2_append_entry(char *block, uint32_t blksize,
    struct ext2fs_direct_2 *last_entry,
    struct ext2fs_direct_2 *new_entry, int csum_size)
{
	uint16_t entry_len;

	entry_len = EXT2_DIR_REC_LEN(last_entry->e2d_namlen);
	last_entry->e2d_reclen = htole16(entry_len);
	last_entry = (struct ext2fs_direct_2 *)((char *)last_entry + entry_len);
	new_entry->e2d_reclen = htole16(block + blksize - (char *)last_entry -
	    csum_size);
	memcpy(last_entry, new_entry, EXT2_DIR_REC_LEN(new_entry->e2d_namlen));
}

/*
 * Move half of entries from the old directory block to the new one.
 */
static int
ext2_htree_split_dirblock(struct inode *ip, char *block1, char *block2,
    uint32_t blksize, uint32_t *hash_seed, uint8_t hash_version,
    uint32_t *split_hash, struct ext2fs_direct_2 *entry)
{
	struct m_ext2fs *fs;
	int entry_cnt = 0;
	int size = 0, csum_size = 0;
	int i, k;
	uint32_t offset;
	uint16_t entry_len = 0;
	uint32_t new_entry_hash;
	uint32_t hash;
	struct ext2fs_direct_2 *ep, *last;
	char *dest;
	struct ext2fs_htree_sort_entry *sort_info, *sort_base;
	int error;

	fs = ip->i_e2fs;
	ep = (struct ext2fs_direct_2 *)block1;
	dest = block2;

	if (EXT2_HAS_RO_COMPAT_FEATURE(fs, EXT2F_ROCOMPAT_METADATA_CKSUM))
		csum_size = sizeof(struct ext2fs_direct_tail);

	/*
	 * Calculate name hash value for the entry which is to be added.
	 * Preserve in new_entry_hash so the final placement decision is correct.
	 */
	ext2_htree_hash(entry->e2d_name, entry->e2d_namlen, hash_seed,
	    hash_version, &new_entry_hash, NULL);

	/*
	 * Allocate temporary storage for sort descriptors to avoid overlap
	 * with destination entries in block2. Maximum entries is (blksize /
	 * sizeof(ext2fs_htree_sort_entry)) which fits in one block.
	 */
	sort_base = malloc(blksize, M_TEMP, M_WAITOK | M_ZERO);
	sort_info = sort_base + (blksize / sizeof(struct ext2fs_htree_sort_entry));

	/*
	 * Fill in directory entry sort descriptors. Validate all live entries
	 * before mutating block2 or compacting block1.
	 */
	while ((char *)ep < block1 + blksize - csum_size) {
		uint16_t reclen = le16toh(ep->e2d_reclen);
		uint16_t namlen;
		uint16_t minlen;

		if (reclen == 0 ||
		    reclen < EXT2_DIR_REC_LEN(0) ||
		    (reclen & EXT2_DIR_ROUND) != 0 ||
		    (char *)ep + reclen > block1 + blksize - csum_size) {
			error = EINVAL;
			goto fail;
		}
		if (le32toh(ep->e2d_ino) != 0) {
			namlen = ep->e2d_namlen;
			if (namlen == 0 || namlen > EXT2FS_MAXNAMLEN) {
				error = EINVAL;
				goto fail;
			}
			minlen = EXT2_DIR_REC_LEN(namlen);
			if (minlen > reclen ||
			    (char *)ep + minlen > block1 + blksize - csum_size) {
				error = EINVAL;
				goto fail;
			}
			if (sort_info <= sort_base) {
				error = EINVAL;
				goto fail;
			}
			sort_info--;
			sort_info->h_size = ep->e2d_reclen;
			sort_info->h_offset = htole16((char *)ep - block1);
			ext2_htree_hash(ep->e2d_name, ep->e2d_namlen,
			    hash_seed, hash_version, &hash, NULL);
			sort_info->h_hash = htole32(hash);
			entry_cnt++;
		}
		ep = (struct ext2fs_direct_2 *)((char *)ep + reclen);
	}

	if (entry_cnt < 2) {
		error = EINVAL;
		goto fail;
	}

	qsort(sort_info, entry_cnt, sizeof(struct ext2fs_htree_sort_entry),
	    ext2_htree_cmp_sort_entry);

	/*
	 * Count entries to move to block 2. i is the last entry that stays in
	 * block 1 (index in sort_info, 0-based ascending by hash).
	 */
	for (i = entry_cnt - 1; i >= 0; i--) {
		uint16_t esz = le16toh(sort_info[i].h_size);

		if (esz == 0) {
			error = EINVAL;
			goto fail;
		}
		if (size + esz > (int)(blksize / 2))
			break;
		size += esz;
	}

	/*
	 * There must be at least one entry staying in block 1 and one moving
	 * to block 2. split_hash is the first hash in block 2.
	 */
	if (i < 0 || i >= entry_cnt - 1) {
		error = EINVAL;
		goto fail;
	}

	*split_hash = le32toh(sort_info[i + 1].h_hash);
	if (*split_hash == le32toh(sort_info[i].h_hash))
		*split_hash += 1;

	/*
	 * Move selected entries from block 1 to block 2.
	 */
	for (k = i + 1; k < entry_cnt; k++) {
		ep = (struct ext2fs_direct_2 *)((char *)block1 +
		    le16toh(sort_info[k].h_offset));
		entry_len = EXT2_DIR_REC_LEN(ep->e2d_namlen);
		memcpy(dest, ep, entry_len);
		((struct ext2fs_direct_2 *)dest)->e2d_reclen =
		    htole16(entry_len);
		ep->e2d_ino = 0;
		dest += entry_len;
	}
	dest -= entry_len;

	/* Sort descriptors no longer needed */
	free(sort_base, M_TEMP);
	sort_base = NULL;

	/*
	 * Compaction is in-place in block1. memmove is required because the
	 * destination range can overlap the source when earlier entries were
	 * removed (ino == 0) or moved to block2.
	 */
	last = (struct ext2fs_direct_2 *)block1;
	for (offset = 0; offset < blksize - csum_size; ) {
		uint16_t reclen;

		ep = (struct ext2fs_direct_2 *)(block1 + offset);
		reclen = le16toh(ep->e2d_reclen);
		if (reclen == 0 ||
		    reclen < EXT2_DIR_REC_LEN(0) ||
		    (reclen & EXT2_DIR_ROUND) != 0 ||
		    offset + reclen > blksize - csum_size) {
			error = EINVAL;
			goto fail;
		}
		offset += reclen;
		if (le32toh(ep->e2d_ino) != 0) {
			uint16_t namlen = ep->e2d_namlen;
			uint16_t minlen = EXT2_DIR_REC_LEN(namlen);

			if (namlen == 0 || namlen > EXT2FS_MAXNAMLEN ||
			    minlen > reclen ||
			    (char *)last + minlen > block1 + blksize - csum_size) {
				error = EINVAL;
				goto fail;
			}
			memmove((void *)last, (void *)ep, minlen);
			last->e2d_reclen = htole16(minlen);
			last = (struct ext2fs_direct_2 *)
			    ((char *)last + minlen);
		}
	}
	if ((char *)last >= block1 + blksize - csum_size) {
		error = EINVAL;
		goto fail;
	}

	if (new_entry_hash >= *split_hash) {
		ext2_append_entry(block2, blksize,
		    (struct ext2fs_direct_2 *)dest, entry, csum_size);
		last->e2d_reclen = htole16(block1 + blksize - (char *)last -
		    csum_size);
	} else {
		ext2_append_entry(block1, blksize, last, entry, csum_size);
		((struct ext2fs_direct_2 *)dest)->e2d_reclen =
		    htole16(block2 + blksize - dest - csum_size);
	}

	if (csum_size) {
		ext2_init_dirent_tail(EXT2_DIRENT_TAIL(block1, blksize));
		ext2_init_dirent_tail(EXT2_DIRENT_TAIL(block2, blksize));
	}

	return (0);

fail:
	if (sort_base != NULL)
		free(sort_base, M_TEMP);
	return (error);
}


/*
 * Create an HTree index for a directory
 */
int
ext2_htree_create_index(struct vnode *vp, struct componentname *cnp,
    struct ext2fs_direct_2 *new_entry)
{
	struct buf *bp = NULL;
	struct inode *dp;
	struct ext2fs *fs;
	struct m_ext2fs *m_fs;
	struct ext2fs_direct_2 *ep, *dotdot;
	struct ext2fs_htree_root *root;
	struct ext2fs_htree_lookup_info info;
	uint32_t blksize, dirlen, split_hash;
	uint32_t hash_seed[4];
	uint8_t hash_version;
	char *buf1 = NULL;
	char *buf2 = NULL;
	char *orig_block0 = NULL;
	uint64_t orig_i_size;
	int error = 0;
	int trunc_error;

	dp = VTOI(vp);
	fs = dp->i_e2fs->e2fs;
	m_fs = dp->i_e2fs;
	blksize = m_fs->e2fs_bsize;
	orig_i_size = dp->i_size;

	buf1 = malloc(blksize, M_TEMP, M_WAITOK | M_ZERO);
	buf2 = malloc(blksize, M_TEMP, M_WAITOK | M_ZERO);
	orig_block0 = malloc(blksize, M_TEMP, M_WAITOK);

	if ((error = ext2_blkatoff(vp, 0, NULL, &bp)) != 0)
		goto out;

	root = (struct ext2fs_htree_root *)bp->b_data;
	dotdot = (struct ext2fs_direct_2 *)((char *)&(root->h_dotdot));
	ep = (struct ext2fs_direct_2 *)((char *)dotdot +
	    le16toh(dotdot->e2d_reclen));
	dirlen = (char *)root + blksize - (char *)ep;
	memcpy(buf1, ep, dirlen);
	ep = (struct ext2fs_direct_2 *)buf1;
	while ((char *)ep < buf1 + dirlen)
		ep = (struct ext2fs_direct_2 *)
		    ((char *)ep + le16toh(ep->e2d_reclen));
	ep->e2d_reclen = htole16(buf1 + blksize - (char *)ep);

	/*
	 * Save original block 0 contents so we can restore it on failure.
	 */
	memcpy(orig_block0, bp->b_data, blksize);

	/*
	 * Initialize index root in memory.
	 */
	dotdot->e2d_reclen = htole16(blksize - EXT2_DIR_REC_LEN(1));
	memset(&root->h_info, 0, sizeof(root->h_info));
	root->h_info.h_hash_version = fs->e3fs_def_hash_version;
	root->h_info.h_info_len = sizeof(root->h_info);
	ext2_htree_set_block(root->h_entries, 1);
	ext2_htree_set_count(root->h_entries, 1);
	ext2_htree_set_limit(root->h_entries,
	    ext2_htree_root_limit(dp, sizeof(root->h_info)));

	memset(&info, 0, sizeof(info));
	info.h_levels_num = 1;
	info.h_levels[0].h_entries = root->h_entries;
	info.h_levels[0].h_entry = root->h_entries;

	hash_version = root->h_info.h_hash_version;
	if (hash_version <= EXT2_HTREE_TEA)
		hash_version += m_fs->e2fs_uhash;
	ext2_get_hash_seed(fs, hash_seed);
	error = ext2_htree_split_dirblock(dp, buf1, buf2, blksize, hash_seed,
	    hash_version, &split_hash, new_entry);
	if (error)
		goto out;
	ext2_htree_insert_entry(&info, split_hash, 2);

	/*
	 * Append directory blocks 1 and 2 FIRST, before writing root block 0.
	 * This ensures that if an append fails, the root (which references
	 * both blocks) has not been persisted yet, avoiding dangling references.
	 * The IN_E3INDEX flag is set only after root conversion is committed.
	 * On failure after appends, truncate back to the original size and
	 * restore block 0 to avoid leaving a partially converted directory.
	 */
	ext2_dirent_csum_set(dp, (struct ext2fs_direct_2 *)buf1);
	error = ext2_htree_append_block(vp, buf1, cnp, blksize);
	if (error) {
		/*
		 * First append failed. The append may have extended i_size and
		 * allocated a block. Restore block 0 (though it's unmodified on
		 * disk) and truncate to the original size.
		 */
		if (bp != NULL) {
			memcpy(bp->b_data, orig_block0, blksize);
			brelse(bp);
			bp = NULL;
		}
		trunc_error = ext2_truncate(vp, (off_t)orig_i_size, IO_SYNC,
		    cnp->cn_cred, curthread);
		if (trunc_error)
			error = trunc_error;
		goto out;
	}
	ext2_dirent_csum_set(dp, (struct ext2fs_direct_2 *)buf2);
	error = ext2_htree_append_block(vp, buf2, cnp, blksize);
	if (error) {
		/*
		 * First append succeeded, second failed. Restore block 0 to the
		 * original linear directory, then truncate to remove the first
		 * leaf block. Release the root buffer before truncate to avoid
		 * lock conflicts.
		 */
		if (bp != NULL) {
			memcpy(bp->b_data, orig_block0, blksize);
			brelse(bp);
			bp = NULL;
		}
		trunc_error = ext2_truncate(vp, (off_t)orig_i_size, IO_SYNC,
		    cnp->cn_cred, curthread);
		if (trunc_error)
			error = trunc_error;
		goto out;
	}

	/*
	 * Now write directory block 0 (root) which points to blocks 1 and 2.
	 * Both bdwrite() and bwrite() release the buffer; clear bp so out:
	 * does not brelse() it again.
	 */
	ext2_dx_csum_set(dp, (struct ext2fs_direct_2 *)bp->b_data);
	if (DOINGASYNC(vp)) {
		bdwrite(bp);
		error = 0;
	} else {
		error = bwrite(bp);
	}
	bp = NULL;
	dp->i_flag |= IN_CHANGE | IN_UPDATE;
	if (error != 0) {
		/*
		 * Root write failed after both appends succeeded. The root
		 * buffer has been released by bwrite()/bdwrite(); it may have
		 * partially persisted the HTree root. Re-read block 0, restore
		 * the original linear directory, write it synchronously, then
		 * truncate both leaf blocks to restore the original linear
		 * directory. Preserve the original write error.
		 */
		int write_error = error;
		error = ext2_blkatoff(vp, 0, NULL, &bp);
		if (error == 0) {
			memcpy(bp->b_data, orig_block0, blksize);
			ext2_dirent_csum_set(dp, (struct ext2fs_direct_2 *)bp->b_data);
			error = bwrite(bp);
			bp = NULL;
		}
		trunc_error = ext2_truncate(vp, (off_t)orig_i_size, IO_SYNC,
		    cnp->cn_cred, curthread);
		if (trunc_error)
			error = trunc_error;
		if (error == 0)
			error = write_error;
		goto out;
	}
	if (error == 0)
		dp->i_flag |= IN_E3INDEX;

out:
	if (bp != NULL)
		brelse(bp);
out1:
	free(buf1, M_TEMP);
	free(buf2, M_TEMP);
	free(orig_block0, M_TEMP);
	return (error);
}

/*
 * Add an entry to the directory using htree index.
 */
int
ext2_htree_add_entry(struct vnode *dvp, struct ext2fs_direct_2 *entry,
    struct componentname *cnp)
{
	struct ext2fs_htree_lookup_info info;
	struct ext2fs_htree_entry *leaf_node;
	struct buf *bp = NULL;
	struct ext2fs *fs;
	struct m_ext2fs *m_fs;
	struct inode *ip;
	uint32_t dirhash, split_hash;
	uint32_t blksize, blknum, newblk;
	uint64_t cursize;
	uint32_t hash_seed[4];
	uint8_t hash_version;
	char *newdirblock = NULL;
	int error = 0;
	int leaf_moved;
	int info_initialized = 0;
	int write_bp_done = 0;

	ip = VTOI(dvp);
	m_fs = ip->i_e2fs;
	fs = m_fs->e2fs;
	blksize = m_fs->e2fs_bsize;

	if (ip->i_count != 0)
		return (ext2_add_entry(dvp, entry));

	memset(&info, 0, sizeof(info));
	error = ext2_htree_find_leaf(ip, entry->e2d_name, entry->e2d_namlen,
	    &dirhash, &hash_version, &info);
	if (error != 0)
		return (error);
	info_initialized = 1;

	{
		struct ext2fs_htree_root *r;
		int need_growth = 1;
		int i;

		r = (struct ext2fs_htree_root *)info.h_levels[0].h_bp->b_data;
		for (i = (int)info.h_levels_num - 1; i >= 0; i--) {
			uint16_t c = ext2_htree_get_count(
			    info.h_levels[i].h_entries);
			uint16_t l = ext2_htree_get_limit(
			    info.h_levels[i].h_entries);
			if (c > l) {
				error = EIO;
				goto finish;
			}
			if (c < l) {
				need_growth = 0;
				break;
			}
		}
		if (need_growth &&
		    r->h_info.h_ind_levels >= ext2_htree_max_ind_levels(ip)) {
			error = ENOSPC;
			goto finish;
		}
	}

	leaf_node = info.h_levels[info.h_levels_num - 1].h_entry;
	blknum = ext2_htree_get_block(leaf_node);
	error = ext2_blkatoff(dvp, (off_t)blknum * blksize, NULL, &bp);
	if (error != 0)
		goto finish;

	newdirblock = malloc(blksize, M_TEMP, M_WAITOK | M_ZERO);
	ext2_get_hash_seed(fs, hash_seed);
	error = ext2_htree_split_dirblock(ip, (char *)bp->b_data, newdirblock,
	    blksize, hash_seed, hash_version, &split_hash, entry);
	if (error != 0)
		goto finish;

	leaf_moved = (dirhash >= split_hash) ? 1 : 0;

	/*
	 * New leaf block number is the next directory block appended by
	 * ext2_htree_append_block. Index splits/growth may append index blocks
	 * first; compute the new leaf block number from the final append point
	 * by appending index metadata in-memory state via upward split after we
	 * know the leaf block number. To keep ordering defensible, we:
	 * 1) append the new leaf directory block,
	 * 2) insert/split index nodes (may append index blocks),
	 * 3) bwrite the original leaf directory block,
	 * 4) write modified index buffers.
	 * Appended blocks are not rolled back on later failure.
	 */
	cursize = roundup(ip->i_size, blksize);
	newblk = (uint32_t)(cursize / blksize);

	ext2_dirent_csum_set(ip, (struct ext2fs_direct_2 *)newdirblock);
	error = ext2_htree_append_block(dvp, newdirblock, cnp, blksize);
	if (error != 0)
		goto finish;

	error = ext2_htree_split_index_upward(ip, dvp, &info, split_hash,
	    newblk, leaf_moved, cnp);
	if (error != 0)
		goto finish;

	ext2_dirent_csum_set(ip, (struct ext2fs_direct_2 *)bp->b_data);
	error = bwrite(bp);
	ip->i_flag |= IN_CHANGE | IN_UPDATE;
	write_bp_done = 1;
	bp = NULL;
	if (error != 0)
		goto finish;

	error = ext2_htree_writebuf(ip, &info);

finish:
	if (bp != NULL && !write_bp_done)
		brelse(bp);
	free(newdirblock, M_TEMP);
	if (info_initialized)
		ext2_htree_release(&info);
	return (error);
}
