/*
* Copyright (c) 2026 The FreeBSD Foundation
*
* SPDX-License-Identifier: BSD-2-Clause
*
* This software was developed by Benjamin Stürz <benni@stuerz.xyz>
* under sponsorship from the FreeBSD Foundation.
*/

#ifndef __LIBEXT2FS_H__
#define __LIBEXT2FS_H__

#include <sys/types.h>
#include <stddef.h>

#include <fs/ext2fs/fs.h>
#include <fs/ext2fs/ext2_dinode.h>
#include <fs/ext2fs/ext2fs.h>

struct ext2fsd {
	union {
		struct ext2fs d_fs;	/* filesystem information */
		char d_sb[SBLOCKSIZE];	/* superblock as buffer */
	} d_sbunion;
	daddr_t		 d_sblock;	/* superblock location */
	off_t		 d_sblockloc;	/* where to look for the superblock */
	const char	*d_name;	/* disk name */
	const char	*d_error;	/* human readable disk error */
	int		 d_lookupflags;	/* flags to superblock lookup */
	int		 d_mine;	/* internal flags */
	int		 d_fd;		/* raw device file descriptor */
	int		 d_version;	/* 2=ext2, 3=ext3, 4=ext4 */
	struct ext2_gd	*d_gd;		/* block group descriptor table */
	uint32_t	 d_gcount;	/* number of block groups */
	uint32_t	 d_csum_seed;	/* metadata checksum seed */
};

#define	d_fs	d_sbunion.d_fs

#ifdef _LIBEXT2FS
/*
 * Trace steps through libext2fs, to be used at entry and erroneous return.
 */
static inline void
ERROR(struct ext2fsd *disk, const char *str)
{

#ifdef	_LIBEXT2FS_DEBUGGING
	if (str != NULL) {
		fprintf(stderr, "libext2fs: %s", str);
		if (errno != 0)
			fprintf(stderr, ": %s", strerror(errno));
		fprintf(stderr, "\n");
	}
#endif
	if (disk != NULL)
		disk->d_error = str;
}
#endif /* _LIBEXT2FS */

/*
 * type.c
 */
int ext2fs_disk_close(struct ext2fsd *);
int ext2fs_disk_fillout(struct ext2fsd *, const char *);
int ext2fs_disk_fillout_blank(struct ext2fsd *, const char *);
int ext2fs_disk_write(struct ext2fsd *);

/*
 * sblock.c
 */
int ext2fs_sbread(struct ext2fsd *);
/* low level superblock read/write functions */
int ext2fs_sbget(int, struct ext2fs **, off_t, int);
/*
 * Write the in-core superblock to the byte offset "loc".  This is a raw
 * write: it does not flush, so the caller must call ext2fs_flush() before
 * publishing any dependent write (e.g. a group descriptor or inode that
 * references this superblock) and to make it durable before reporting
 * success.  Returns 0 on success, or -1 with errno set on failure.
 */
int ext2fs_sbwrite(struct ext2fsd *, off_t);
int ext2fs_sbverify(struct ext2fsd *);

/*
 * group.c
 */
int ext2fs_gdread(struct ext2fsd *);
/*
 * Physical filesystem block holding the number-th descriptor-table block,
 * accounting for META_BG (descriptor blocks live in meta groups) and
 * backup-superblock placement.  Exposed so higher-level code (fsck_ext2fs
 * Pass 5) can mark the correct metadata blocks instead of assuming a
 * contiguous gfirst+i layout.
 */
uint64_t ext2fs_cg_location(const struct ext2fsd *, int, uint32_t, uint32_t,
    int, int);
/*
 * Write the in-core group descriptor table back to disk, recomputing each
 * descriptor's checksum when metadata_csum/GDT_CSUM is active.  This is a
 * raw write: the caller must call ext2fs_flush() before publishing a
 * dependent write (e.g. the superblock counters that reference these
 * descriptors) and to make it durable before reporting success.
 * Returns 0 on success, or -1 with errno set on failure.
 */
int ext2fs_gdwrite(struct ext2fsd *);
int ext2fs_cg_hassb(const struct ext2fsd *, int);

/*
 * block.c
 */
ssize_t ext2fs_bread(struct ext2fsd *, uint64_t, void *, size_t);
/*
 * Write "size" bytes at filesystem block "blkno" (bounds-checked against
 * the filesystem).  This is a raw write and does not flush; the caller
 * must call ext2fs_flush() before publishing a dependent write and to
 * make the data durable before reporting success.  Returns the number of
 * bytes written, or -1 with errno set (e.g. EINVAL if the block range is
 * outside the filesystem).
 */
ssize_t ext2fs_bwrite(struct ext2fsd *, uint64_t, const void *, size_t);

/*
 * Flush the disk file descriptor to stable storage after a batch of
 * writes, before publishing a dependent write that must not be reordered
 * ahead of them.  Returns 0 on success, or the errno from fsync() on
 * failure; callers must abort before publishing on non-zero.
 */
int ext2fs_flush(struct ext2fsd *);

/*
 * journal.c
 */
struct ext2fs_journal_info {
	uint32_t	ji_ino;		/* the journal inode */
	uint32_t	ji_trans;	/* transactions replayed */
	uint32_t	ji_blocks;	/* data blocks applied */
};
int ext2fs_journal_replay(struct ext2fsd *, struct ext2fs_journal_info *);
int ext2fs_journal_reset(struct ext2fsd *);

/*
 * inode.c
 */
int ext2fs_iget(struct ext2fsd *, ino_t, struct ext2fs_dinode *);
int ext2fs_iput(struct ext2fsd *, ino_t, const struct ext2fs_dinode *);
/*
 * Write the inode di back to its on-disk slot, recomputing its metadata
 * checksum when metadata_csum is active.  Raw write: the caller must
 * ext2fs_flush() before publishing dependents and before reporting
 * success.  Returns 0 on success, -1 with errno on failure.
 */
int ext2fs_icsum(struct ext2fsd *, ino_t);

/*
 * Metadata checksums (ext2_csum.c, shared with the kernel ext2fs
 * driver).  The seed comes from ext2_csum_seed() over the superblock.
 */
struct ext2fs_direct_tail;
uint32_t ext2_csum_seed(const struct ext2fs *);
int ext2_sb_csum_fits(const struct ext2fs *);
int ext2_sb_csum_check(const struct ext2fs *);
void ext2_sb_csum_update(struct ext2fs *);
uint32_t ext2_ei_csum_value(uint32_t, uint32_t, uint32_t,
    const struct ext2fs_dinode *, uint32_t);
int ext2_ei_csum_check(uint32_t, uint32_t, uint32_t,
    const struct ext2fs_dinode *, uint32_t);
void ext2_ei_csum_update(uint32_t, uint32_t, uint32_t,
    struct ext2fs_dinode *, uint32_t);
int ext2_dirent_has_tail(const void *, uint32_t);
int ext2_dirent_csum_check(uint32_t, uint32_t, uint32_t, void *, uint32_t);
void ext2_dirent_csum_update(uint32_t, uint32_t, uint32_t, void *, uint32_t);
void ext2_init_dirent_tail(struct ext2fs_direct_tail *);
uint16_t ext2_gd_csum_value(uint32_t, uint32_t, const struct ext2_gd *,
    uint16_t);
uint16_t ext2_gd_csum_legacy(const uint8_t *, uint32_t,
    const struct ext2_gd *, uint16_t);
uint32_t ext2_bitmap_csum_value(uint32_t, const void *, uint32_t);
void ext2_gd_bbitmap_csum_update(uint32_t, const void *, uint32_t,
    struct ext2_gd *, uint16_t);
void ext2_gd_ibitmap_csum_update(uint32_t, const void *, uint32_t,
    struct ext2_gd *, uint16_t);

#endif /* __LIBEXT2FS_H__ */
