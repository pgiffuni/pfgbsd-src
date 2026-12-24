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
#include <unistd.h>

#include <libext2fs.h>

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
	off = (off_t)blkno * bsize;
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
	off = (off_t)blkno * bsize;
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
