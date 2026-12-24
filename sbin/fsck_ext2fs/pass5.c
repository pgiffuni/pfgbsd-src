/*
* Copyright (c) 2026 The FreeBSD Foundation
*
* SPDX-License-Identifier: BSD-2-Clause
*
* This software was developed by Benjamin Stürz <benni@stuerz.xyz>
* under sponsorship from the FreeBSD Foundation.
*/

#include <sys/param.h>
#include <sys/endian.h>
#include <sys/types.h>
#include <sys/bitstring.h>

#include <err.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fsck_ext2fs.h"

/*
 * Set the 16+16-bit little-endian counter lo/hi to v.
 */
static void
gd_set16(uint16_t *lo, uint16_t *hi, uint32_t v)
{

	*lo = htole16(v & 0xffff);
	*hi = htole16(v >> 16);
}

/*
 * The unused trailing bits of a bitmap block are set, never zero.
 */
static void
bmppad(char *map, uint32_t nbits, uint32_t bsize)
{
	uint32_t i, nbytes = howmany(nbits, NBBY);

	for (i = nbits; i < nbytes * NBBY; i++)
		setbit(map, i);
	memset(map + nbytes, 0xff, bsize - nbytes);
}

/*
 * Rebuild the block and inode bitmaps and the group descriptor and
 * superblock counters from what the earlier passes computed: blocks
 * claimed via blockmap plus each group's metadata layout, and inodes
 * allocated per inostat plus the reserved range.  Differences are
 * reported and, with approval, written back.
 */
void
pass5(void)
{
	struct ext2fs *fs = &disk.d_fs;
	struct inodesc idesc;
	char *bmap, *exp, *meta;
	uint64_t nfree, nifree;
	uint32_t bsize, bpg, ipg, first, isize, firstino;
	uint32_t gcount, gdsize, descpb, gdbcount, itb;
	uint32_t incompat, rocompat, desc_size, g;
	uint64_t bcount;
	int gddirty, sbdirty;

	bsize = 1024u << le32toh(fs->e2fs_log_bsize);
	bpg = le32toh(fs->e2fs_bpg);
	ipg = le32toh(fs->e2fs_ipg);
	first = le32toh(fs->e2fs_first_dblock);
	bcount = fs_bcount(fs);
	gcount = disk.d_gcount;
	isize = le32toh(fs->e2fs_rev) == E2FS_REV0 ? E2FS_REV0_INODE_SIZE :
	    le16toh(fs->e2fs_inode_size);
	firstino = le32toh(fs->e2fs_rev) == E2FS_REV0 ? EXT2_FIRSTINO :
	    le32toh(fs->e2fs_first_ino);
	itb = howmany(ipg * isize, bsize);
	incompat = le32toh(fs->e2fs_features_incompat);
	rocompat = le32toh(fs->e2fs_features_rocompat);
	gdsize = (incompat & EXT2F_INCOMPAT_64BIT) != 0 ?
	    E2FS_64BIT_GD_SIZE : E2FS_REV0_GD_SIZE;
	desc_size = le16toh(fs->e3fs_desc_size);
	if (desc_size < gdsize)
		desc_size = gdsize;
	descpb = bsize / gdsize;
	gdbcount = howmany(gcount, descpb);

	memset(&idesc, 0, sizeof(idesc));
	idesc.id_type = ADDR;
	idesc.id_fix = nflag ? IGNORE : DONTKNOW;

	if ((bmap = malloc(bsize)) == NULL || (exp = malloc(bsize)) == NULL)
		err(8, "cannot allocate bitmap buffers");
	if ((meta = calloc(howmany(maxfsblock, 8) + 1, 1)) == NULL)
		err(8, "cannot allocate metadata map");

/*
	 * Metadata map over the whole filesystem: every group's bitmaps
	 * and inode table, and the superblock and descriptor-table blocks
	 * that physically back each group.  GDT blocks are located via
	 * ext2fs_cg_location(), so META_BG (where descriptor blocks live
	 * in meta groups, not contiguously at gfirst) and FLEX_BG
	 * (where backup superblocks move) are both handled by the
	 * library's layout logic rather than an assumed gfirst+i.
	 */
	for (g = 0; g < gcount; g++) {
		struct ext2_gd *gd = &disk.d_gd[g];
		uint64_t gfirst = first + (uint64_t)g * bpg;
		uint32_t i, db;

		setbit(meta, gd_b_bitmap(gd));
		setbit(meta, gd_i_bitmap(gd));
		for (i = 0; i < itb; i++)
			setbit(meta, gd_i_tables(gd) + i);
		/* The group's descriptor lives in GDT block g / descpb. */
		db = g / descpb;
		setbit(meta, ext2fs_cg_location(&disk, (int)db, bsize, bpg,
		    (incompat & EXT2F_INCOMPAT_64BIT) != 0,
		    (incompat & EXT2F_INCOMPAT_META_BG) != 0));
if (ext2fs_cg_hassb(&disk, g))
			setbit(meta, gfirst);	/* primary/backup SB block */
	}

	nfree = nifree = 0;
	gddirty = sbdirty = 0;
	for (g = 0; g < gcount; g++) {
		struct ext2_gd *gd = &disk.d_gd[g];
		struct inostat *istat = inostathead[g].il_stat;
		uint64_t gfirst = first + (uint64_t)g * bpg;
		uint32_t gblocks = bpg, free_cnt, ifree_cnt, ndirs;
		uint32_t i;
		int bmdiff;

		if (gfirst + gblocks > bcount)
			gblocks = (uint32_t)(bcount - gfirst);

		/*
		 * Expected block map: blocks claimed by inodes, plus the
		 * metadata that physically lives in this group.
		 */
		memset(exp, 0, bsize);
		for (i = 0; i < gblocks; i++)
			if (isset(meta, gfirst + i) || testbmap(gfirst + i))
				setbit(exp, i);
		bmppad(exp, gblocks, bsize);

		if (le16toh(gd->ext4bgd_flags) & EXT2_BG_BLOCK_UNINIT) {
			/* Bitmap never written: zeros are legitimate. */
			free_cnt = 0;
			for (i = 0; i < gblocks; i++)
				if (isclr(exp, i))
					free_cnt++;
			goto bcounters;
		}
		if (ext2fs_bread(&disk, gd_b_bitmap(gd), bmap,
		    bsize) != (ssize_t)bsize) {
			pwarn("GROUP %u: BLOCK BITMAP UNREADABLE\n", g);
			goto inodebitmap;
		}
		/*
		 * P5-3: verify the on-disk block bitmap's checksum before
		 * trusting it.  A mismatch means the bitmap itself is
		 * corrupt; rebuild it from exp instead of comparing against
		 * corrupt data (which would report false differences).
		 * GDT_CSUM-only filesystems do not store a separate bitmap
		 * csum, so verification is skipped for them.
		 */
		if ((rocompat & EXT2F_ROCOMPAT_METADATA_CKSUM) != 0) {
			uint32_t want = ext2_bitmap_csum_value(disk.d_csum_seed,
			    bmap, bpg / 8);
			uint32_t stored = ((uint32_t)le16toh(
			    gd->ext4bgd_b_bmap_csum_hi) << 16) |
			    le16toh(gd->ext4bgd_b_bmap_csum);

			if (want != stored) {
				pwarn("GROUP %u: BLOCK BITMAP CHECKSUM "
				    "WRONG (rebuilding)\n", g);
				memcpy(bmap, exp, bsize);
				bmdiff = 1;
			}
		}
		int bmcorrupt;

		bmdiff = 0;
		bmcorrupt = 0;
		/*
		 * P5-3: verify the on-disk block bitmap's checksum before
		 * trusting it.  A mismatch means the bitmap itself is
		 * corrupt; rebuild it from exp instead of comparing against
		 * corrupt data (which would report false differences).
		 * GDT_CSUM-only filesystems do not store a separate bitmap
		 * csum, so verification is skipped for them.
		 */
		if ((rocompat & EXT2F_ROCOMPAT_METADATA_CKSUM) != 0) {
			uint32_t want = ext2_bitmap_csum_value(disk.d_csum_seed,
			    bmap, bpg / 8);
			uint32_t stored = ((uint32_t)le16toh(
			    gd->ext4bgd_b_bmap_csum_hi) << 16) |
			    le16toh(gd->ext4bgd_b_bmap_csum);

			if (want != stored) {
				pwarn("GROUP %u: BLOCK BITMAP CHECKSUM "
				    "WRONG (rebuilding)\n", g);
				memcpy(bmap, exp, bsize);
				bmcorrupt = 1;
			}
		}
		for (i = 0; i < gblocks; i++) {
			if (isset(exp, i) && isclr(bmap, i)) {
				pwarn("GROUP %u: BLOCK %ju MARKED FREE "
				    "BUT IN USE\n", g, (uintmax_t)(gfirst + i));
				bmdiff++;
			} else if (isclr(exp, i) && isset(bmap, i)) {
				pwarn("GROUP %u: BLOCK %ju MARKED IN USE "
				    "BUT FREE\n", g, (uintmax_t)(gfirst + i));
				bmdiff++;
			}
		}
		if (bmcorrupt != 0 && bmdiff == 0)
			bmdiff = 1;	/* force rebuild from exp */
		free_cnt = 0;
		for (i = 0; i < gblocks; i++)
			if (isclr(exp, i))
				free_cnt++;
		if (bmdiff != 0 && dofix(&idesc, "FIX BLOCK BITMAP") != 0) {
			memcpy(bmap, exp, bsize);
			if (ext2fs_bwrite(&disk, gd_b_bitmap(gd),
			    bmap, bsize) == (ssize_t)bsize) {
				fsmodified = 1;
				if (rocompat & EXT2F_ROCOMPAT_METADATA_CKSUM) {
					ext2_gd_bbitmap_csum_update(
					    disk.d_csum_seed, bmap, bpg / 8,
					    gd, desc_size);
					gddirty = 1;
				}
			} else
				pwarn("GROUP %u: BLOCK BITMAP WRITE FAILED\n",
				    g);
		}

bcounters:
		if (free_cnt != gd_nbfree(gd)) {
			pwarn("GROUP %u: FREE BLOCK COUNT WRONG IN DESCRIPTOR "
			    "(computed %u, descriptor %u)\n", g, free_cnt,
			    gd_nbfree(gd));
			if (dofix(&idesc, "FIX") != 0) {
				gd_set16(&gd->ext2bgd_nbfree,
				    &gd->ext4bgd_nbfree_hi, free_cnt);
				gddirty = 1;
			}
		}
		nfree += free_cnt;

inodebitmap:
		/*
		 * Expected inode map: reserved inodes plus everything the
		 * earlier passes found allocated.
		 */
		memset(exp, 0, bsize);
		ifree_cnt = 0;
		ndirs = 0;
		for (i = 0; i < ipg; i++) {
			ino_t ino = (ino_t)g * ipg + i + 1;

			if ((uint64_t)ino < firstino ||
			    istat[i].ino_state != USTATE) {
				setbit(exp, i);
				if (istat[i].ino_ftype == EXT2_FT_DIR)
					ndirs++;
			} else
				ifree_cnt++;
		}
		bmppad(exp, ipg, bsize);

		if (le16toh(gd->ext4bgd_flags) & EXT2_BG_INODE_UNINIT) {
			/* Bitmap never written: zeros are legitimate. */
			nifree += ifree_cnt;
			if (ndirs != gd_ndirs(gd)) {
				pwarn("GROUP %u: DIRECTORY COUNT WRONG IN "
				    "DESCRIPTOR (computed %u, descriptor %u)\n",
				    g, ndirs, gd_ndirs(gd));
				if (dofix(&idesc, "FIX") != 0) {
					gd_set16(&gd->ext2bgd_ndirs,
					    &gd->ext4bgd_ndirs_hi, ndirs);
					gddirty = 1;
				}
			}
			continue;
		}
		if (ext2fs_bread(&disk, gd_i_bitmap(gd), bmap,
		    bsize) != (ssize_t)bsize) {
			pwarn("GROUP %u: INODE BITMAP UNREADABLE\n", g);
			continue;
		}
		/*
		 * The never-used inode tail: inodes above the highest
		 * used one.  Without GDT_CSUM the field stays zero, so
		 * only maintained filesystems check it.
		 */
		if (rocompat & (EXT2F_ROCOMPAT_GDT_CSUM |
	    EXT2F_ROCOMPAT_METADATA_CKSUM)) {
		for (i = ipg; i > 0; i--)
			if (isset(exp, i - 1))
				break;
		if (ipg - i != le16toh(gd->ext4bgd_i_unused)) {
			pwarn("GROUP %u: UNUSED INODE COUNT WRONG IN "
			    "DESCRIPTOR (computed %u, descriptor %u)\n", g,
			    ipg - i, le16toh(gd->ext4bgd_i_unused));
			if (dofix(&idesc, "FIX") != 0) {
				gd_set16(&gd->ext4bgd_i_unused,
				    &gd->ext4bgd_i_unused_hi, ipg - i);
				gddirty = 1;
			}
		}
		}
		bmdiff = 0;
		for (i = 0; i < ipg; i++) {
			if (isset(exp, i) && isclr(bmap, i)) {
				pwarn("GROUP %u: INODE %ju MARKED FREE "
				    "BUT IN USE\n", g,
				    (uintmax_t)((uint64_t)g * ipg + i + 1));
				bmdiff++;
			} else if (isclr(exp, i) && isset(bmap, i)) {
				pwarn("GROUP %u: INODE %ju MARKED IN USE "
				    "BUT FREE\n", g,
				    (uintmax_t)((uint64_t)g * ipg + i + 1));
				bmdiff++;
			}
		}
		if (bmdiff != 0 && dofix(&idesc, "FIX INODE BITMAP") != 0) {
			memcpy(bmap, exp, bsize);
			if (ext2fs_bwrite(&disk, gd_i_bitmap(gd),
			    bmap, bsize) == (ssize_t)bsize) {
				fsmodified = 1;
				if (rocompat & EXT2F_ROCOMPAT_METADATA_CKSUM) {
					ext2_gd_ibitmap_csum_update(
					    disk.d_csum_seed, bmap, ipg / 8,
					    gd, desc_size);
					gddirty = 1;
				}
			} else
				pwarn("GROUP %u: INODE BITMAP WRITE FAILED\n",
				    g);
		}

		if (ifree_cnt != gd_nifree(gd)) {
			pwarn("GROUP %u: FREE INODE COUNT WRONG IN DESCRIPTOR "
			    "(computed %u, descriptor %u)\n", g, ifree_cnt,
			    gd_nifree(gd));
			if (dofix(&idesc, "FIX") != 0) {
				gd_set16(&gd->ext2bgd_nifree,
				    &gd->ext4bgd_nifree_hi, ifree_cnt);
				gddirty = 1;
			}
		}
		nifree += ifree_cnt;

		if (ndirs != gd_ndirs(gd)) {
			pwarn("GROUP %u: DIRECTORY COUNT WRONG IN DESCRIPTOR "
			    "(computed %u, descriptor %u)\n", g, ndirs,
			    gd_ndirs(gd));
			if (dofix(&idesc, "FIX") != 0) {
				gd_set16(&gd->ext2bgd_ndirs,
				    &gd->ext4bgd_ndirs_hi, ndirs);
				gddirty = 1;
			}
		}
	}
	free(bmap);
	free(meta);
	free(exp);

	/*
	 * P5-2 / X-1: bitmaps are durable before the descriptor table
	 * that references them, and the GDT before the superblock
	 * counters that describe them.  Flush between each dependent
	 * write using ext2fs_flush() (reused from Stage 3A).
	 */
	if (gddirty != 0) {
		/* Flushing here makes the per-group bitmap writes durable
		 * before the GDT (which may carry their checksums). */
		if (ext2fs_flush(&disk) != 0)
			pwarn("FLUSH BEFORE GDT FAILED\n");
		if (ext2fs_gdwrite(&disk) == 0)
			fsmodified = 1;
		else
			pwarn("GROUP DESCRIPTOR TABLE WRITE FAILED\n");
		if (ext2fs_flush(&disk) != 0)
			pwarn("FLUSH AFTER GDT FAILED\n");
	}

	if (nfree != fs_fbcount(fs)) {
		pwarn("FREE BLOCK COUNT WRONG IN SUPERBLOCK (computed %ju, "
		    "superblock %ju)\n", (uintmax_t)nfree,
		    (uintmax_t)fs_fbcount(fs));
		if (dofix(&idesc, "FIX") != 0) {
			fs->e2fs_fbcount = htole32((uint32_t)nfree);
			fs->e4fs_fbcount_hi =
			    htole32((uint32_t)(nfree >> 32));
			sbdirty = 1;
		}
	}
	if (nifree != le32toh(fs->e2fs_ficount)) {
		pwarn("FREE INODE COUNT WRONG IN SUPERBLOCK (computed %ju, "
		    "superblock %u)\n", (uintmax_t)nifree,
		    le32toh(fs->e2fs_ficount));
		if (dofix(&idesc, "FIX") != 0) {
			fs->e2fs_ficount = htole32((uint32_t)nifree);
			sbdirty = 1;
		}
	}
	if (sbdirty != 0) {
		if (ext2fs_sbwrite(&disk, disk.d_sblockloc) == 0)
			fsmodified = 1;
		else
			pwarn("SUPERBLOCK WRITE FAILED\n");
		/* Make the superblock durable before reporting success. */
		if (ext2fs_flush(&disk) != 0)
			pwarn("FLUSH AFTER SUPERBLOCK FAILED\n");
	}
}
