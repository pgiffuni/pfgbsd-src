/*
* Copyright (c) 2026 The FreeBSD Foundation
*
* SPDX-License-Identifier: BSD-2-Clause
*
* This software was developed by Benjamin Stürz <benni@stuerz.xyz>
* under sponsorship from the FreeBSD Foundation.
*/

#include <sys/types.h>
#include <sys/endian.h>

#include <errno.h>
#include <stdint.h>
#include <unistd.h>

#include <libext2fs.h>

/*
 * Return the total block count of the filesystem (64-bit aware), or
 * (uint64_t)-1 if the superblock is unusable.
 */
static uint64_t
ext2fs_bcount(struct ext2fsd *disk)
{
	struct ext2fs *fs = &disk->d_fs;
	uint64_t bcount = le32toh(fs->e2fs_bcount);

	if ((le32toh(fs->e2fs_features_incompat) & EXT2F_INCOMPAT_64BIT) != 0)
		bcount |= (uint64_t)le32toh(fs->e4fs_bcount_hi) << 32;
	if (bcount == 0)
		return ((uint64_t)-1);
	return (bcount);
}

/*
 * Validate that reading/writing "size" bytes starting at block "blkno"
 * stays within the filesystem and does not overflow the offset.  Returns
 * 0 if valid, or an errno on an out-of-range/overflowing access.
 */
static int
ext2fs_blk_range_ok(struct ext2fsd *disk, uint64_t blkno, size_t size)
{
	uint64_t bcount, last;
	uint32_t bsize;
	off_t off;

	bcount = ext2fs_bcount(disk);
	if (bcount == (uint64_t)-1)
		return (EINVAL);
	bsize = 1024u << le32toh(disk->d_fs.e2fs_log_bsize);
	last = bcount - 1;
	if (blkno > last)
		return (EINVAL);
	off = (off_t)blkno * bsize;
	if (off < 0)
		return (EINVAL);
	/* The access must not extend past the last block's end. */
	if (blkno == last && (uint64_t)size > (uint64_t)bsize &&
	    (uint64_t)(off + (off_t)size) > (uint64_t)(last + 1) * bsize)
		return (EINVAL);
	return (0);
}

/*
 * Read "size" bytes starting at filesystem block "blkno" into "buf".
 */
ssize_t
ext2fs_bread(struct ext2fsd *disk, uint64_t blkno, void *buf, size_t size)
{
	struct ext2fs *fs;
	uint32_t bsize;
	off_t off;

	fs = &disk->d_fs;
	bsize = 1024u << le32toh(fs->e2fs_log_bsize);
	if (size == 0)
		return (0);
	if (blkno > (uint64_t)(INT64_MAX / bsize))
		return (EINVAL);
	off = (off_t)blkno * bsize;
	if (off < 0)
		return (EINVAL);
	if (ext2fs_blk_range_ok(disk, blkno, size) != 0)
		return (EINVAL);
	return (pread(disk->d_fd, buf, size, off));
}

/*
 * Write "size" bytes at filesystem block "blkno".
 */
ssize_t
ext2fs_bwrite(struct ext2fsd *disk, uint64_t blkno, const void *buf,
    size_t size)
{
	struct ext2fs *fs;
	uint32_t bsize;
	off_t off;

	fs = &disk->d_fs;
	bsize = 1024u << le32toh(fs->e2fs_log_bsize);
	if (size == 0)
		return (0);
	if (blkno > (uint64_t)(INT64_MAX / bsize))
		return (EINVAL);
	off = (off_t)blkno * bsize;
	if (off < 0)
		return (EINVAL);
	if (ext2fs_blk_range_ok(disk, blkno, size) != 0)
		return (EINVAL);
	return (pwrite(disk->d_fd, buf, size, off));
}

/*
 * Flush the disk file descriptor to stable storage.
 *
 * Call this after a batch of writes (journal data blocks, group
 * descriptors, superblock, inodes) and before publishing a dependent
 * write that must not be reordered ahead of them.  fsync() waits for
 * the device/GEOM stack to complete the flush; a failure is returned
 * so callers can abort before publishing anything that depends on it.
 *
 * Returns 0 on success, or the errno from fsync() on failure.
 */
int
ext2fs_flush(struct ext2fsd *disk)
{

	return (fsync(disk->d_fd));
}
