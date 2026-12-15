/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Portable ext2 growth backend for growfs(8): planning, execution and
 * commit layers.  Implemented from the on-disk format and the
 * semantics of the in-tree kernel ext2fs driver; checksum algorithms
 * were cross-verified bit-exact against the kernel-derived model
 * and stored filesystem values.  No third-party implementation
 * code is used.
 *
 * Write order:
 *   relocated inode bitmaps -> bitmaps -> new inode tables ->
 *   primary GDT -> backup GDTs -> backup SBs -> [commit:]
 *   primary SB (single pwrite) -> sync.
 */

#include <sys/param.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ext2_growfs.h"

/* ------------------------------------------------------------------ */
/* small helpers                                                       */

static uint16_t
ext2_rd16(const void *p, size_t o)
{
	uint16_t v;
	memcpy(&v, (const char *)p + o, 2);
	return (le16toh(v));
}

static uint32_t
ext2_rd32(const void *p, size_t o)
{
	uint32_t v;
	memcpy(&v, (const char *)p + o, 4);
	return (le32toh(v));
}

static void
ext2_wr16(void *p, size_t o, uint16_t v)
{
	v = htole16(v);
	memcpy((char *)p + o, &v, 2);
}

static void
ext2_wr32(void *p, size_t o, uint32_t v)
{
	v = htole32(v);
	memcpy((char *)p + o, &v, 4);
}

static int
ext2_bittest(const unsigned char *bm, uint64_t bit)
{
	return ((bm[bit >> 3] >> (bit & 7)) & 1);
}

static void
ext2_bitset(unsigned char *bm, uint64_t bit)
{
	bm[bit >> 3] |= (unsigned char)(1u << (bit & 7));
}

static void
ext2_bitclear(unsigned char *bm, uint64_t bit)
{
	bm[bit >> 3] &= (unsigned char)~(1u << (bit & 7));
}

/* crc32c: reflected Castagnoli, raw-update form (no final xor). */
static uint32_t crc_tab[256];
static int crc_tab_ready;
static uint32_t
ext2_crc32c(uint32_t crc, const void *data, size_t len)
{
	const unsigned char *p = data;

	if (!crc_tab_ready) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : (c >> 1);
			crc_tab[i] = c;
		}
		crc_tab_ready = 1;
	}
	while (len--)
		crc = crc_tab[(crc ^ *p++) & 0xff] ^ (crc >> 8);
	return (crc);
}

/* crc16: reflected poly 0x8005, table form as in sys/libkern/crc16.c. */
static uint16_t crc16_tab[256];
static int crc16_tab_ready;
static uint16_t
ext2_crc16(uint16_t crc, const void *data, size_t len)
{
	const unsigned char *p = data;

	if (!crc16_tab_ready) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = (c & 1) ? (c >> 1) ^ 0xA001u : (c >> 1);
			crc16_tab[i] = (uint16_t)c;
		}
		crc16_tab_ready = 1;
	}
	while (len--)
		crc = (uint16_t)(((crc >> 8) & 0xff) ^
		    crc16_tab[(crc ^ *p++) & 0xff]);
	return (crc);
}

static uint32_t
ext2_sbcsum(const unsigned char *sb1024)
{
	return (ext2_crc32c(~0u, sb1024, 1020));
}

static uint16_t
ext2_gdcsummeta(uint32_t seed, uint32_t group,
    const unsigned char gd32[32], uint16_t desc_size)
{
	unsigned char gle[4];
	uint32_t c;
	uint16_t zero = 0;

	ext2_wr32(gle, 0, group);
	c = ext2_crc32c(seed, gle, 4);
	c = ext2_crc32c(c, gd32, 30);
	c = ext2_crc32c(c, &zero, 2);
	if (desc_size > 32) {
		/* Not reachable in supported scope (desc_size==32);
		 * kept for parity with kernel tail handling. */
	}
	return ((uint16_t)(c & 0xffff));
}

static uint16_t
ext2_gdcsumlegacy(const unsigned char uuid[16], uint32_t group,
    const unsigned char gd32[32])
{
	unsigned char gle[4];
	uint16_t crc;

	ext2_wr32(gle, 0, group);
	crc = ext2_crc16(0xffff, uuid, 16);
	crc = ext2_crc16(crc, gle, 4);
	crc = ext2_crc16(crc, gd32, 30);
	return (crc);
}

/* ------------------------------------------------------------------ */
/* counted I/O                                                         */

static int
ext2_rdblk(const struct ext2_io *io, uint64_t blk, uint32_t bsize, void *buf)
{
	ssize_t r = io->pread(io->ctx, buf, bsize, (off_t)(blk * bsize));
	return (r == (ssize_t)bsize ? 0 : EIO);
}

static int
ext2_writecnt(struct ext2_plan *plan, uint64_t off, const void *buf,
    size_t len)
{
	plan->write_seq++;
	if (plan->fail_after_writes >= 0 &&
	    (long)plan->write_seq > plan->fail_after_writes)
		return (EIO);
	ssize_t r = plan->io.pwrite(plan->io.ctx, buf, len, (off_t)off);
	return (r == (ssize_t)len ? 0 : EIO);
}

static int
ext2_wtblk(struct ext2_plan *plan, uint64_t blk, const void *buf)
{
	return (ext2_writecnt(plan, blk * plan->geom.bsize, buf,
	    plan->geom.bsize));
}

/* ------------------------------------------------------------------ */
/* geometry helpers                                                    */

static int
ext2_hassb(const struct ext2_plan *plan, uint32_t cg)
{
	const struct ext2_sb_disk *sb = &plan->sb_old;
	uint32_t compat = ext2_rd32(sb, offsetof(struct ext2_sb_disk,
	    sb_feature_compat));
	uint32_t rocompat = ext2_rd32(sb, offsetof(struct ext2_sb_disk,
	    sb_feature_rocompat));

	if (cg == 0)
		return (1);
	if (compat & EXT2G_COMPAT_SPARSESUPER2) {
		uint32_t b0 = ext2_rd32(sb, offsetof(struct ext2_sb_disk,
		    sb_backup_bgs) + 0);
		uint32_t b1 = ext2_rd32(sb, offsetof(struct ext2_sb_disk,
		    sb_backup_bgs) + 4);
		return (cg == b0 || cg == b1);
	}
	if (cg <= 1 || !(rocompat & EXT2G_ROCOMPAT_SPARSESUPER))
		return (1);
	if (!(cg & 1))
		return (0);
	for (uint32_t a3 = 3, a5 = 5, a7 = 7;
	    a3 <= cg || a5 <= cg || a7 <= cg; a3 *= 3, a5 *= 5, a7 *= 7)
		if (cg == a3 || cg == a5 || cg == a7)
			return (1);
	return (0);
}

static uint64_t
ext2_groupstart(const struct ext2_plan *plan, uint32_t cg)
{
	return ((uint64_t)plan->geom.first_dblock +
	    (uint64_t)cg * plan->geom.bpg);
}

static uint32_t
ext2_groupblocks(const struct ext2_plan *plan, uint32_t cg, uint32_t gcount,
    uint64_t bcount)
{
	uint64_t start = ext2_groupstart(plan, cg);

	if (cg + 1 < gcount)
		return (plan->geom.bpg);
	return ((uint32_t)(bcount - start));
}

static uint32_t
ext2_flexhead(const struct ext2_plan *plan, uint32_t cg)
{
	uint32_t fs = plan->geom.flex_size;

	return (cg & ~(fs - 1));
}

struct ext2_bitmap;
static struct ext2_bitmap *ext2_findbitmap(struct ext2_plan *, uint32_t,
    int);
static struct ext2_bitmap *ext2_ensurebitmap(struct ext2_plan *, uint32_t,
    int, int);

/* Metadata placement for a group in the NEW geometry.  For flex_bg
 * the descriptors point into the flex head; the skeleton reserves
 * slots for all flex_size groups whether created yet or not. */
static int
ext2_place(struct ext2_plan *plan, uint32_t cg, uint64_t *bb,
    uint64_t *ib, uint64_t *it)
{
	const struct ext2_geom *g = &plan->geom;

	if (g->has_flex_bg) {
		uint32_t head = ext2_flexhead(plan, cg);
		uint64_t base = ext2_groupstart(plan, head) +
		    (ext2_hassb(plan, head) ?
		    1ull + plan->new_gdbcount + plan->reserved_new : 0);
		uint32_t idx = cg - head;
		int skeleton = 1;

		if (head < plan->old_gcount) {
			/* Pre-existing flex group: use full skeleton
			 * only if existing groups actually follow it
			 * (resize2fs-created); mkfs-created partial
			 * flex groups use a smaller skeleton, and new
			 * groups append after existing metadata. */
			uint32_t last_old = plan->old_gcount - 1;

			if (plan->gds[head].i_bitmap !=
			    plan->gds[head].b_bitmap + g->flex_size ||
			    plan->gds[head].i_table !=
			    plan->gds[head].b_bitmap + 2ull * g->flex_size)
				skeleton = 0;
			if (skeleton && last_old > head &&
			    last_old < head + g->flex_size) {
				uint32_t li = last_old - head;

				if (plan->gds[last_old].b_bitmap !=
				    plan->gds[head].b_bitmap + li ||
				    plan->gds[last_old].i_bitmap !=
				    plan->gds[head].b_bitmap +
				    g->flex_size + li)
					skeleton = 0;
			}
			if (skeleton) {
				/* Skeleton slots for future groups are
				 * free blocks that the allocator may have
				 * handed out for data; verify ours are
				 * still free, else fall back to append. */
				struct ext2_bitmap *hbw =
				    ext2_ensurebitmap(plan, head, 0, 1);
				uint64_t sbb = base + idx;
				uint64_t sib = base + g->flex_size + idx;
				uint64_t sit = base + 2ull * g->flex_size +
				    (uint64_t)idx * g->itpg;
				uint64_t gs = ext2_groupstart(plan, head);

				if (hbw == NULL)
					return (ENOMEM);
				if (ext2_bittest(hbw->data, sbb - gs) ||
				    ext2_bittest(hbw->data, sib - gs))
					skeleton = 0;
				for (uint32_t b = 0; skeleton &&
				    b < g->itpg; b++)
					if (ext2_bittest(hbw->data,
					    sit + b - gs))
						skeleton = 0;
			}
		}
		if (skeleton) {
			*bb = base + idx;
			*ib = base + g->flex_size + idx;
			*it = base + 2ull * g->flex_size +
			    (uint64_t)idx * g->itpg;
		} else {
			/* Append triple at the first free run at or
			 * after all metadata of groups head..cg-1
			 * (existing or already placed). */
			struct ext2_bitmap *hbw =
			    ext2_ensurebitmap(plan, head, 0, 1);
			uint64_t end = 0, gs = ext2_groupstart(plan, head);
			uint64_t hend = gs + ext2_groupblocks(plan, head,
			    plan->new_gcount, plan->new_bcount);
			uint64_t need = 2ull + g->itpg;
			uint64_t cand;
			int found = 0;

			if (hbw == NULL)
				return (ENOMEM);
			for (uint32_t i = head; i < cg; i++) {
				uint64_t e1 = plan->gds[i].b_bitmap + 1;
				uint64_t e2 = plan->gds[i].i_bitmap + 1;
				uint64_t e3 = plan->gds[i].i_table + g->itpg;

				if (e1 > end) end = e1;
				if (e2 > end) end = e2;
				if (e3 > end) end = e3;
			}
			for (cand = end; cand + need <= hend; cand++) {
				uint32_t ok = 1;

				for (uint64_t b = cand; b < cand + need; b++)
					if (ext2_bittest(hbw->data, b - gs)) {
						ok = 0;
						cand = b;
						break;
					}
				if (ok) { found = 1; break; }
			}
			if (!found)
				return (ENOSPC);
			*bb = cand;
			*ib = cand + 1;
			*it = cand + 2;
		}
	} else {
		uint64_t meta = ext2_hassb(plan, cg) ?
		    1ull + plan->new_gdbcount + plan->reserved_new : 0;
		uint64_t start = ext2_groupstart(plan, cg) + meta;

		*bb = start;
		*ib = start + 1;
		*it = start + 2;
	}
	return (0);
}

static void
ext2_gdserialize(const struct ext2_plan *plan, uint32_t cg,
    unsigned char out[32])
{
	const struct ext2_gdinfo *gd = &plan->gds[cg];

	memset(out, 0, 32);
	ext2_wr32(out, 0, (uint32_t)gd->b_bitmap);
	ext2_wr32(out, 4, (uint32_t)gd->i_bitmap);
	ext2_wr32(out, 8, (uint32_t)gd->i_table);
	ext2_wr16(out, 12, (uint16_t)gd->nbfree);
	ext2_wr16(out, 14, (uint16_t)gd->nifree);
	ext2_wr16(out, 16, (uint16_t)gd->ndirs);
	ext2_wr16(out, 18, gd->flags);
	ext2_wr16(out, 24, gd->bb_csum);
	ext2_wr16(out, 26, gd->ib_csum);
	ext2_wr16(out, 28, gd->itable_unused);
	ext2_wr16(out, 30, gd->gd_csum);
}

static uint16_t
ext2_gdcsum(const struct ext2_plan *plan, uint32_t cg,
    const unsigned char gd32[32])
{
	if (plan->geom.has_metadata_csum)
		return (ext2_gdcsummeta(plan->geom.csum_seed,
		    cg, gd32,
		    ext2_rd16(&plan->sb_old, offsetof(struct ext2_sb_disk,
		    sb_desc_size))));
	if (plan->geom.has_gdt_csum)
		return (ext2_gdcsumlegacy(plan->sb_old.sb_uuid,
		    cg, gd32));
	return (0);
}

/* ------------------------------------------------------------------ */
/* bitmap image management                                             */

static struct ext2_bitmap *
ext2_findbitmap(struct ext2_plan *plan, uint32_t cg, int is_inode)
{
	for (size_t i = 0; i < plan->nbitmaps; i++)
		if (plan->bitmaps[i].cg == cg &&
		    plan->bitmaps[i].is_inode == is_inode)
			return (&plan->bitmaps[i]);
	return (NULL);
}

static struct ext2_bitmap *
ext2_ensurebitmap(struct ext2_plan *plan, uint32_t cg, int is_inode,
    int load_existing)
{
	struct ext2_bitmap *bw = ext2_findbitmap(plan, cg, is_inode);
	uint64_t blk;
	int error;

	if (bw != NULL)
		return (bw);
	plan->bitmaps = realloc(plan->bitmaps,
	    (plan->nbitmaps + 1) * sizeof(*plan->bitmaps));
	if (plan->bitmaps == NULL)
		return (NULL);
	bw = &plan->bitmaps[plan->nbitmaps++];
	memset(bw, 0, sizeof(*bw));
	bw->cg = cg;
	bw->is_inode = is_inode;
	bw->data = calloc(1, plan->geom.bsize);
	if (bw->data == NULL)
		return (NULL);
	if (load_existing) {
		/* Existing groups keep their current (pre-relocation)
		 * bitmap location; relocation is applied to blkno. */
		blk = is_inode ? plan->gds[cg].i_bitmap :
		    plan->gds[cg].b_bitmap;
		bw->blkno = blk;
		error = ext2_rdblk(&plan->io, blk, plan->geom.bsize, bw->data);
		if (error != 0) {
			free(bw->data);
			bw->data = NULL;
			return (NULL);
		}
	}
	return (bw);
}

static void
ext2_markused(struct ext2_plan *plan, uint64_t blk)
{
	uint32_t owner = (uint32_t)((blk - plan->geom.first_dblock) /
	    plan->geom.bpg);
	struct ext2_bitmap *bw = ext2_findbitmap(plan, owner, 0);

	if (bw != NULL && bw->data != NULL)
		ext2_bitset(bw->data, blk - ext2_groupstart(plan, owner));
}

static int
ext2_addreloc(struct ext2_plan *plan, uint32_t cg, int kind,
    uint64_t from, uint64_t to)
{
	struct ext2_reloc *rel;

	plan->relocs = realloc(plan->relocs,
	    (plan->nrelocs + 1) * sizeof(*plan->relocs));
	if (plan->relocs == NULL)
		return (ENOMEM);
	rel = &plan->relocs[plan->nrelocs++];
	rel->cg = cg;
	rel->kind = kind;
	rel->from = from;
	rel->to = to;
	return (0);
}

/* ------------------------------------------------------------------ */
/* Layer A: plan                                                       */

void
ext2_freecontents(struct ext2_plan *plan)
{
	if (plan == NULL)
		return;
	free(plan->gds);
	free(plan->relocs);
	for (size_t i = 0; i < plan->nbitmaps; i++)
		free(plan->bitmaps[i].data);
	free(plan->bitmaps);
	free(plan->backups);
}

void
ext2growplanfree(struct ext2_plan *plan)
{
	if (plan == NULL)
		return;
	ext2_freecontents(plan);
	free(plan);
}

int
ext2growplan(const struct ext2_io *io, uint64_t target_bytes,
    uint64_t device_bytes, uint32_t now, struct ext2_plan **out)
{
	struct ext2_plan *plan;
	struct ext2_geom *g;
	struct ext2_sb_disk *sb;
	unsigned char *sbb;
	uint64_t bcount_old, bcount_new;
	uint32_t gcount_old, gcount_new, gdb_old, gdb_new, reserved_old;
	uint32_t bsize, bpg, ipg, ipb, itpg, isize, fd;
	uint32_t compat, incompat, rocompat;
	int excess;
	int error = EINVAL;

	*out = NULL;
	plan = calloc(1, sizeof(*plan));
	sbb = malloc(EXT2G_SB_SIZE);
	if (plan == NULL || sbb == NULL) {
		free(plan); free(sbb);
		return (ENOMEM);
	}
	plan->io = *io;
	plan->fail_after_writes = -1;
	plan->now = now;

	/* Load primary superblock. */
	{
		ssize_t r = io->pread(io->ctx, sbb, EXT2G_SB_SIZE,
		    EXT2G_SB_OFFSET);

		if (r != EXT2G_SB_SIZE) {
			error = EIO;
			goto fail;
		}
	}
	memcpy(&plan->sb_old, sbb, sizeof(plan->sb_old));
	sb = &plan->sb_old;
	g = &plan->geom;

	if (ext2_rd16(sbb, offsetof(struct ext2_sb_disk, sb_magic)) != 0xEF53) {
		error = EINVAL; goto fail;
	}
	if (ext2_rd32(sbb, offsetof(struct ext2_sb_disk, sb_rev_level)) != 1) {
		error = EINVAL; goto fail;	/* rev1/dynamic only */
	}
	{
		uint32_t logb = ext2_rd32(sbb,
		    offsetof(struct ext2_sb_disk, sb_log_block_size));
		uint32_t logf = ext2_rd32(sbb,
		    offsetof(struct ext2_sb_disk, sb_log_frag_size));
		if (logb > 2 || logf != logb) { error = EINVAL; goto fail; }
		bsize = 1024u << logb;
	}
	fd = ext2_rd32(sbb, offsetof(struct ext2_sb_disk, sb_first_data_block));
	if (fd != (bsize > 1024 ? 0 : 1)) { error = EINVAL; goto fail; }
	bpg = ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
	    sb_blocks_per_group));
	if (bpg == 0 || bpg != bsize * 8 ||
	    bpg != ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
	    sb_frags_per_group))) { error = EINVAL; goto fail; }
	isize = ext2_rd16(sbb, offsetof(struct ext2_sb_disk, sb_inode_size));
	if (isize < EXT2G_INODE_SIZE_MIN || isize > bsize ||
	    (isize & (isize - 1)) != 0) { error = EINVAL; goto fail; }
	ipb = bsize / isize;
	ipg = ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
	    sb_inodes_per_group));
	if (ipg < ipb || ipg > bsize * 8 || (ipg % ipb) != 0) {
		error = EINVAL; goto fail;
	}
	itpg = ipg / ipb;
	compat = ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
	    sb_feature_compat));
	incompat = ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
	    sb_feature_incompat));
	rocompat = ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
	    sb_feature_rocompat));

	/* Feature gate. */
	{
		const uint32_t incompat_ok = 0x0002 /*FTYPE*/ |
		    EXT2G_INCOMPAT_EXTENTS | EXT2G_INCOMPAT_FLEX_BG |
		    EXT2G_INCOMPAT_CSUM_SEED;
		const uint32_t rocompat_ok = EXT2G_ROCOMPAT_SPARSESUPER |
		    EXT2G_ROCOMPAT_LARGEFILE | EXT2G_ROCOMPAT_HUGE_FILE |
		    EXT2G_ROCOMPAT_GDT_CSUM | EXT2G_ROCOMPAT_DIR_NLINK |
		    EXT2G_ROCOMPAT_EXTRA_ISIZE | EXT2G_ROCOMPAT_METADATA_CKSUM;
		const uint32_t compat_ok = 0x0001 /*PREALLOC*/ |
		    0x0008 /*EXT_ATTR*/ | EXT2G_COMPAT_RESIZE |
		    0x0020 /*DIRHASHINDEX*/ | 0x0040 /*LAZY_BG*/ |
		    EXT2G_COMPAT_SPARSESUPER2;

		if ((incompat & ~incompat_ok) != 0) {
			error = EINVAL;
			goto fail;
		}
		if ((rocompat & ~rocompat_ok) != 0) {
			error = EINVAL;
			goto fail;
		}
		if ((compat & ~compat_ok) != 0) {
			error = EINVAL;
			goto fail;
		}
		if ((rocompat & EXT2G_ROCOMPAT_GDT_CSUM) &&
		    (rocompat & EXT2G_ROCOMPAT_METADATA_CKSUM)) {
			error = EINVAL; goto fail;
		}
		/* sparse_super + sparse_super2 together are normal:
		 * the predicate gives sparse_super2 precedence. */
		if (ext2_rd16(sbb, offsetof(struct ext2_sb_disk, sb_state)) &
		    EXT2G_SB_ERRORS) {
			error = EINVAL;
			goto fail;
		}
	}
	{
		uint16_t res = ext2_rd16(sbb, offsetof(struct ext2_sb_disk,
		    sb_reserved_gdt_blocks));
		if (res > bsize / 4) {
			error = EINVAL;
			goto fail;
		}
		reserved_old = res;
	}
	/* 64BIT rejected by mask above. */
	{
		uint16_t ds = ext2_rd16(sbb, offsetof(struct ext2_sb_disk,
		    sb_desc_size));
		if (ds != 0 && ds != EXT2G_DESC_SIZE) {
			error = EINVAL;
			goto fail;
		}
	}
	if (ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
	    sb_feature_incompat)) & EXT2G_INCOMPAT_CSUM_SEED)
		g->csum_seed = ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
		    sb_checksum_seed));
	else if (rocompat & EXT2G_ROCOMPAT_METADATA_CKSUM)
		g->csum_seed = ext2_crc32c(~0u, sb->sb_uuid, 16);
	else
		g->csum_seed = 0;
	g->has_metadata_csum = (rocompat &
	    EXT2G_ROCOMPAT_METADATA_CKSUM) != 0;
	g->has_gdt_csum = (rocompat & EXT2G_ROCOMPAT_GDT_CSUM) != 0;
	g->has_flex_bg = (incompat & EXT2G_INCOMPAT_FLEX_BG) != 0;
	g->has_sparse_super2 = (compat & EXT2G_COMPAT_SPARSESUPER2) != 0;
	g->bsize = bsize;
	g->first_dblock = fd;
	g->bpg = bpg;
	g->ipg = ipg;
	g->ipb = ipb;
	g->itpg = itpg;
	g->isize = isize;
	g->descpb = bsize / EXT2G_DESC_SIZE;
	g->compat = compat;
	g->incompat = incompat;
	g->rocompat = rocompat;
	if (g->has_flex_bg) {
		uint32_t lg = sbb[offsetof(struct ext2_sb_disk,
		    sb_log_groups_per_flex)];
		if (lg > 30) { error = EINVAL; goto fail; }
		g->flex_size = 1u << lg;
	} else
		g->flex_size = 1;

	bcount_old = ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
	    sb_blocks_count_lo));
	if (bcount_old <= fd) { error = EINVAL; goto fail; }
	gcount_old = (uint32_t)((bcount_old - fd + bpg - 1) / bpg);
	gdb_old = (gcount_old + g->descpb - 1) / g->descpb;

	/* Kernel reload cross-checks (mirrors ext2_compute_sb_data). */
	{
		uint64_t icount = ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
		    sb_inodes_count));
		if (icount != (uint64_t)gcount_old * ipg) {
			error = EINVAL; goto fail;
		}
		if (ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
		    sb_free_inodes_count)) > icount) {
			error = EINVAL;
			goto fail;
		}
		if (ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
		    sb_r_blocks_count_lo)) > bcount_old ||
		    ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
		    sb_free_blocks_count_lo)) > bcount_old) {
			error = EINVAL; goto fail;
		}
		if (g->has_metadata_csum) {
			if (sbb[offsetof(struct ext2_sb_disk,
			    sb_checksum_type)] != 1 ||
			    ext2_sbcsum(sbb) != ext2_rd32(sbb,
			    offsetof(struct ext2_sb_disk, sb_checksum))) {
				error = EIO; goto fail;
			}
		}
	}
	if ((uint64_t)gcount_old > 0xffffffffull - g->descpb) {
		error = EINVAL; goto fail;
	}

	/* Target geometry. */
	if (target_bytes == 0)
		target_bytes = device_bytes;
	if (device_bytes == 0 || target_bytes > device_bytes) {
		error = EINVAL; goto fail;
	}
	bcount_new = target_bytes / bsize;
	if (bcount_new <= bcount_old) { error = EINVAL; goto fail; }
	if (bcount_new > 0xffffffffull) { error = ERANGE; goto fail; }
	gcount_new = (uint32_t)((bcount_new - fd + bpg - 1) / bpg);
	if ((uint64_t)gcount_new > 0xffffffffull - g->descpb) {
		error = ERANGE; goto fail;
	}
	gdb_new = (gcount_new + g->descpb - 1) / g->descpb;
	if (gdb_new < gdb_old) { error = EINVAL; goto fail; } /* shrink */

	plan->old_bcount = bcount_old;
	plan->new_bcount = bcount_new;
	plan->old_gcount = gcount_old;
	plan->new_gcount = gcount_new;
	plan->old_gdbcount = gdb_old;
	plan->new_gdbcount = gdb_new;
	plan->reserved_old = reserved_old;
	if (gdb_new <= gdb_old + reserved_old) {
		plan->reserved_new = reserved_old - (gdb_new - gdb_old);
		excess = 0;
	} else {
		plan->reserved_new = 0;
		excess = (int)gdb_new - (int)(gdb_old + reserved_old);
	}
	if (excess > 0 && g->has_flex_bg) { error = EINVAL; goto fail; }

	/* Load existing GDT (contiguous primary run). */
	plan->gds = calloc(gcount_new, sizeof(struct ext2_gdinfo));
	if (plan->gds == NULL) { error = ENOMEM; goto fail; }
	{
		uint32_t start_blk = (bsize > 1024 ? 0 : 1) + 1;
		unsigned char *blk = malloc(bsize);
		if (blk == NULL) { error = ENOMEM; goto fail; }
		for (uint32_t i = 0; i < gdb_old; i++) {
			error = ext2_rdblk(io, start_blk + i, bsize, blk);
			if (error) { free(blk); goto fail; }
			for (uint32_t j = 0; j < g->descpb; j++) {
				uint32_t idx = i * g->descpb + j;
				const unsigned char *d =
				    blk + j * EXT2G_DESC_SIZE;
				struct ext2_gdinfo *gd;
				if (idx >= gcount_old)
					break;
				gd = &plan->gds[idx];
				gd->b_bitmap = ext2_rd32(d, 0);
				gd->i_bitmap = ext2_rd32(d, 4);
				gd->i_table = ext2_rd32(d, 8);
				gd->nbfree = ext2_rd16(d, 12);
				gd->nifree = ext2_rd16(d, 14);
				gd->ndirs = ext2_rd16(d, 16);
				gd->flags = ext2_rd16(d, 18);
				gd->itable_unused = ext2_rd16(d, 28);
				gd->bb_csum = ext2_rd16(d, 24);
				gd->ib_csum = ext2_rd16(d, 26);
				gd->gd_csum = ext2_rd16(d, 30);
			}
		}
		free(blk);
	}
	/* Validate old descriptors + checksums + SB totals. */
	{
		uint64_t sum_b = 0, sum_i = 0;
		uint32_t last_gdb_blk = gdb_old; /* kernel: number_gdb(0) */

		for (uint32_t cg = 0; cg < gcount_old; cg++) {
			struct ext2_gdinfo *gd = &plan->gds[cg];
			unsigned char d32[32];

			if (gd->b_bitmap == 0 || gd->i_bitmap == 0 ||
			    gd->i_table == 0 ||
			    gd->b_bitmap <= last_gdb_blk ||
			    gd->i_bitmap <= last_gdb_blk ||
			    gd->i_table <= last_gdb_blk ||
			    gd->b_bitmap >= bcount_old ||
			    gd->i_bitmap >= bcount_old ||
			    gd->i_table + itpg > bcount_old) {
				error = EINVAL; goto fail;
			}
			ext2_gdserialize(plan, cg, d32);
			/* preserve stored csums for comparison */
			{
				uint16_t stored = gd->gd_csum;
				uint16_t calc = ext2_gdcsum(plan, cg, d32);
				/* gd_csum field itself is excluded via
				 * fixed offset in calc; serialize used
				 * stored value, calc zeroes it logically. */
				if ((g->has_metadata_csum || g->has_gdt_csum) &&
				    calc != stored) {
					error = EIO; goto fail;
				}
			}
			sum_b += gd->nbfree;
			sum_i += gd->nifree;
		}
		if (sum_b != ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
		    sb_free_blocks_count_lo)) ||
		    sum_i != ext2_rd32(sbb, offsetof(struct ext2_sb_disk,
		    sb_free_inodes_count))) {
			error = EINVAL; goto fail;
		}
	}

	/* Resize inode (7): its indirect blocks live in the reserved
	 * GDT area and are consumed as the descriptor table grows;
	 * the mapping must be maintained. */
	if (compat & EXT2G_COMPAT_RESIZE) {
		uint32_t ino_off = (uint32_t)(6ull * isize);
		uint64_t slot_blk = plan->gds[0].i_table + ino_off / bsize;
		unsigned char ibuf[256];

		{
			unsigned char *tb = malloc(bsize);

			if (tb == NULL) { error = ENOMEM; goto fail; }
			error = ext2_rdblk(io, slot_blk, bsize, tb);
			if (error == 0) {
				memcpy(ibuf, tb + (ino_off % bsize),
				    isize < sizeof(ibuf) ? isize :
				    sizeof(ibuf));
				if (ext2_rd16(ibuf, 0) == 0) {
					error = EINVAL;
				} else {
					plan->resize_dind_blk =
					    ext2_rd32(ibuf, 40 + 13 * 4);
					plan->has_resize_ino = 1;
					if (plan->resize_dind_blk == 0 &&
					    reserved_old > 0)
						error = EINVAL;
				}
			}
			free(tb);
			if (error)
				goto fail;
		}
	}

	/* Backup group list in NEW geometry. */
	{
		size_t n = 0;
		for (uint32_t cg = 0; cg < gcount_new; cg++)
			if (ext2_hassb(plan, cg))
				n++;
		plan->backups = malloc(n * sizeof(uint32_t));
		if (plan->backups == NULL) { error = ENOMEM; goto fail; }
		for (uint32_t cg = 0; cg < gcount_new; cg++)
			if (ext2_hassb(plan, cg))
				plan->backups[plan->nbackups++] = cg;
	}

	/* Relocation plan (non-flex, beyond reserved). */
	if (excess > 0) {
		/* Hosts: group 0 and pre-existing backup groups. */
		for (size_t hi = 0; hi < plan->nbackups; hi++) {
			uint32_t h = plan->backups[hi];
			uint64_t run_start, disp0;
			uint32_t hblocks_old;

			if (h >= gcount_old)
				continue;
			/* newly created: fresh layout */
			run_start = ext2_groupstart(plan, h) + 1;
			disp0 = run_start + gdb_old + reserved_old;
			hblocks_old = ext2_groupblocks(plan, h, gcount_old,
			    bcount_old);
			for (int j = 0; j < excess; j++) {
				uint64_t disp = disp0 + j;
				uint32_t disp_bit;
				int kind;
				uint32_t bit;
				size_t r;
				struct ext2_bitmap *hbw;
				uint64_t target = 0;
				int found = 0;

				hbw = ext2_ensurebitmap(plan, h, 0, 1);
				if (hbw == NULL) { error = ENOMEM; goto fail; }
				disp_bit = (uint32_t)(disp -
				    ext2_groupstart(plan, h));
				if (!ext2_bittest(hbw->data, disp_bit)) {
					/* Free block: descriptor extension
					 * simply claims it; mark used. */
					ext2_bitset(hbw->data, disp_bit);
					continue;
				}
				if (disp == plan->gds[h].b_bitmap)
					kind = 0;
				else if (disp == plan->gds[h].i_bitmap)
					kind = 1;
				else {
					error = EINVAL;
					goto fail;
				}
				/* Find free target block in host group. */
				for (bit = 0; bit < hblocks_old; bit++) {
					uint64_t cand =
					    ext2_groupstart(plan, h) + bit;
					int taken = 0;

					if (ext2_bittest(hbw->data, bit))
						continue;
					if (cand >= run_start &&
					    cand < run_start + gdb_new)
						continue;
					for (r = 0; r < plan->nrelocs; r++)
						if (plan->relocs[r].to == cand)
							taken = 1;
					if (taken)
						continue;
					target = cand;
					found = 1;
					break;
				}
				if (!found) {
					error = ENOSPC;
					goto fail;
				}
				error = ext2_addreloc(plan, h, kind, disp,
				    target);
				if (error != 0)
					goto fail;
				if (kind == 0) {
					struct ext2_bitmap *rbw;

					plan->gds[h].b_bitmap = target;
					rbw = ext2_findbitmap(plan, h, 0);
					if (rbw != NULL)
						rbw->blkno = target;
				} else
					plan->gds[h].i_bitmap = target;
			}
		}
	}

	/* Initialize new group descriptors (placement; counts fixed
	 * after bitmap images are built below). */
	for (uint32_t cg = gcount_old; cg < gcount_new; cg++) {
		struct ext2_gdinfo *gd = &plan->gds[cg];
		uint64_t bb, ib, it;

		memset(gd, 0, sizeof(*gd));
		error = ext2_place(plan, cg, &bb, &ib, &it);
		if (error != 0)
			goto fail;
		gd->b_bitmap = bb;
		gd->i_bitmap = ib;
		gd->i_table = it;
		gd->flags = EXT2G_BG_INODE_ZEROED;
		gd->itable_unused = g->has_metadata_csum ?
		    (uint16_t)ipg : 0;
		gd->nifree = ipg;
	}

	/* Build block bitmap images. */
	{
		/* Groups whose block bitmap needs a write. */
		for (uint32_t cg = gcount_old; cg < gcount_new; cg++) {
			struct ext2_bitmap *bw;

			bw = ext2_ensurebitmap(plan, cg, 0, 0);
			if (bw == NULL) { error = ENOMEM; goto fail; }
			bw->blkno = plan->gds[cg].b_bitmap;
		}
		/* Completed/expanded old last group: always touched,
		 * since it grows to a full group when new groups are
		 * added, or expands within itself otherwise. */
		{
			struct ext2_bitmap *bw;
			uint32_t old_blocks = ext2_groupblocks(plan,
			    gcount_old - 1, gcount_old, bcount_old);
			uint32_t new_blocks = ext2_groupblocks(plan,
			    gcount_old - 1, gcount_new, bcount_new);

			bw = ext2_ensurebitmap(plan, gcount_old - 1, 0, 1);
			if (bw == NULL) { error = ENOMEM; goto fail; }
			bw->blkno = plan->gds[gcount_old - 1].b_bitmap;
			for (uint32_t bit = old_blocks; bit < new_blocks; bit++)
				ext2_bitclear(bw->data, bit);
		}
		/* Flex heads of new groups (existing head bitmaps) and
		 * relocation hosts already ensured above. */
		if (g->has_flex_bg) {
			for (uint32_t cg = gcount_old; cg < gcount_new; cg++) {
				uint32_t head = ext2_flexhead(plan, cg);
				struct ext2_bitmap *bw;

				if (head >= gcount_old)
					continue; /* new head: own bitmap */
				bw = ext2_ensurebitmap(plan, head, 0, 1);
				if (bw == NULL) { error = ENOMEM; goto fail; }
				bw->blkno = plan->gds[head].b_bitmap;
			}
		}
		/* Mark all newly assigned metadata blocks in owner bitmaps. */
		for (uint32_t cg = gcount_old; cg < gcount_new; cg++) {
			struct ext2_gdinfo *gd = &plan->gds[cg];

			ext2_markused(plan, gd->b_bitmap);
			ext2_markused(plan, gd->i_bitmap);
			for (uint32_t b = 0; b < itpg; b++)
				ext2_markused(plan, gd->i_table + b);
			if (ext2_hassb(plan, cg)) {
				uint64_t gs = ext2_groupstart(plan, cg);
				for (uint32_t b = 0; b < 1 + gdb_new +
				    plan->reserved_new; b++)
					ext2_markused(plan, gs + b);
			}
		}
		/* Relocation targets are used; sources stay used (now GDT). */
		for (size_t r = 0; r < plan->nrelocs; r++)
			ext2_markused(plan, plan->relocs[r].to);
		/* Tail bits for the (new) last group. */
		{
			uint32_t last = gcount_new - 1;
			uint32_t owner = last;
			struct ext2_bitmap *bw;
			uint32_t gb = ext2_groupblocks(plan, last, gcount_new,
			    bcount_new);

			if (g->has_flex_bg && last >= gcount_old)
				owner = ext2_flexhead(plan, last);
			/* The last group's own bitmap (flex: in head). */
			bw = ext2_findbitmap(plan, last, 0);
			if (bw != NULL && !(g->has_flex_bg &&
			    owner != last)) {
				for (uint32_t bit = gb; bit < bpg; bit++)
					ext2_bitset(bw->data, bit);
			} else if (g->has_flex_bg) {
				/* Set tail in the bitmap that lives in
				 * the head for group `last`. */
				struct ext2_bitmap *hbw =
				    ext2_findbitmap(plan, owner, 0);
				uint64_t last_start =
				    ext2_groupstart(plan, last);
				(void)last_start;
				/* Bits are relative to `last`'s own
				 * bitmap block, which is head-group
				 * bitmap of group `last` — ensure it. */
				hbw = ext2_ensurebitmap(plan, last, 0,
				    last < gcount_old);
				if (hbw == NULL) { error = ENOMEM; goto fail; }
				hbw->blkno = plan->gds[last].b_bitmap;
				for (uint32_t bit = gb; bit < bpg; bit++)
					ext2_bitset(hbw->data, bit);
			}
		}
	}
	/* Inode bitmaps for new groups: zero + tail bits. */
	for (uint32_t cg = gcount_old; cg < gcount_new; cg++) {
		struct ext2_bitmap *bw = ext2_ensurebitmap(plan, cg, 1, 0);

		if (bw == NULL) { error = ENOMEM; goto fail; }
		bw->blkno = plan->gds[cg].i_bitmap;
		for (uint32_t bit = ipg; bit < bpg; bit++)
			ext2_bitset(bw->data, bit);
	}

	/* Recompute nbfree for affected groups from bitmap images;
	 * nifree for new groups stays ipg (bitmap is all-free). */
	for (size_t i = 0; i < plan->nbitmaps; i++) {
		struct ext2_bitmap *bw = &plan->bitmaps[i];
		uint32_t gb;

		if (bw->is_inode)
			continue;
		gb = ext2_groupblocks(plan, bw->cg, gcount_new, bcount_new);
		uint32_t free_cnt = 0;
		for (uint32_t bit = 0; bit < gb; bit++)
			if (!ext2_bittest(bw->data, bit))
				free_cnt++;
		plan->gds[bw->cg].nbfree = free_cnt;
	}
	{
		uint64_t sum_b = 0, sum_i = 0;
		for (uint32_t cg = 0; cg < gcount_new; cg++) {
			sum_b += plan->gds[cg].nbfree;
			sum_i += plan->gds[cg].nifree;
		}
		if (sum_b > 0xffffffffull || sum_i > 0xffffffffull) {
			error = ERANGE; goto fail;
		}
		plan->final_free_blocks = (uint32_t)sum_b;
		plan->final_free_inodes = (uint32_t)sum_i;
	}

	/* Overlap/range validation for every assigned new block. */
	{
		/* Cheap O(n^2) check over new metadata assignments. */
		uint64_t *assigned = NULL;
		size_t na = 0, cap = 0;
		int bad = 0;

		for (uint32_t cg = gcount_old; cg < gcount_new && !bad; cg++) {
			uint64_t blks[3];
			blks[0] = plan->gds[cg].b_bitmap;
			blks[1] = plan->gds[cg].i_bitmap;
			for (int k = 0; k < 2; k++) {
				uint64_t b = blks[k];
				if (b < fd || b >= bcount_new) bad = 1;
				for (size_t q = 0; q < na; q++)
					if (assigned[q] == b) bad = 1;
				if (na == cap) {
					cap = cap ? cap * 2 : 1024;
					assigned = realloc(assigned,
					    cap * sizeof(uint64_t));
					if (!assigned) {
						error = ENOMEM;
						goto fail2;
					}
				}
				assigned[na++] = b;
			}
			for (uint32_t b = 0; b < itpg; b++) {
				uint64_t blk = plan->gds[cg].i_table + b;
				if (blk < fd || blk >= bcount_new) bad = 1;
				for (size_t q = 0; q < na; q++)
					if (assigned[q] == blk) bad = 1;
				if (na == cap) {
					cap = cap ? cap * 2 : 1024;
					assigned = realloc(assigned,
					    cap * sizeof(uint64_t));
					if (!assigned) {
						error = ENOMEM;
						goto fail2;
					}
				}
				assigned[na++] = blk;
			}
		}
	fail2:
		free(assigned);
		if (error == ENOMEM) goto fail;
		if (bad) { error = EINVAL; goto fail; }
	}

	free(sbb);
	*out = plan;
	return (0);

fail:
	free(sbb);
	ext2_freecontents(plan);
	free(plan);
	return (error);
}

int
ext2growvalidate(const struct ext2_plan *plan)
{
	if (plan == NULL)
		return (EINVAL);
	if (plan->new_bcount <= plan->old_bcount)
		return (EINVAL);
	if (plan->final_free_blocks >
	    ext2_rd32(&plan->sb_old, offsetof(struct ext2_sb_disk,
	    sb_free_blocks_count_lo)) + (plan->new_bcount -
	    plan->old_bcount))
		return (EINVAL);
	return (0);
}

/* ------------------------------------------------------------------ */
/* Layer B: execute                                                    */

static int
ext2_writegdt(struct ext2_plan *plan, uint64_t start_blk)
{
	const struct ext2_geom *g = &plan->geom;
	unsigned char *blk = malloc(g->bsize);
	int error = 0;

	if (blk == NULL)
		return (ENOMEM);
	for (uint32_t i = 0; i < plan->new_gdbcount; i++) {
		memset(blk, 0, g->bsize);
		for (uint32_t j = 0; j < g->descpb; j++) {
			uint32_t idx = i * g->descpb + j;
			unsigned char d32[32];

			if (idx >= plan->new_gcount)
				break;
			ext2_gdserialize(plan, idx, d32);
			/* gd csum is computed over final descriptor */
			plan->gds[idx].gd_csum = (uint16_t)ext2_gdcsum(
			    plan, idx, d32);
			ext2_gdserialize(plan, idx, d32);
			memcpy(blk + j * EXT2G_DESC_SIZE, d32, EXT2G_DESC_SIZE);
		}
		error = ext2_wtblk(plan, start_blk + i, blk);
		if (error)
			break;
	}
	free(blk);
	return (error);
}

static int
ext2_writesb(struct ext2_plan *plan, unsigned char img[1024],
    uint32_t bgnr, int is_backup)
{
	const struct ext2_geom *g = &plan->geom;
	struct ext2_sb_disk *sb = (void *)img;

	memcpy(img, &plan->sb_old, sizeof(plan->sb_old));
	ext2_wr32(img, offsetof(struct ext2_sb_disk, sb_inodes_count),
	    plan->new_gcount * g->ipg);
	ext2_wr32(img, offsetof(struct ext2_sb_disk, sb_blocks_count_lo),
	    (uint32_t)plan->new_bcount);
	ext2_wr32(img, offsetof(struct ext2_sb_disk, sb_blocks_count_hi), 0);
	ext2_wr32(img, offsetof(struct ext2_sb_disk, sb_free_blocks_count_lo),
	    plan->final_free_blocks);
	ext2_wr32(img, offsetof(struct ext2_sb_disk, sb_free_inodes_count),
	    plan->final_free_inodes);
	ext2_wr16(img, offsetof(struct ext2_sb_disk, sb_reserved_gdt_blocks),
	    (uint16_t)plan->reserved_new);
	ext2_wr16(img, offsetof(struct ext2_sb_disk, sb_block_group_nr),
	    (uint16_t)bgnr);
	if (is_backup) {
		ext2_wr16(img, offsetof(struct ext2_sb_disk, sb_state), 0);
	} else {
		ext2_wr16(img, offsetof(struct ext2_sb_disk, sb_state),
		    EXT2G_SB_CLEAN);
	}
	ext2_wr32(img, offsetof(struct ext2_sb_disk, sb_wtime),
	    plan->now != 0 ? plan->now : (uint32_t)time(NULL));
	if (g->has_metadata_csum)
		ext2_wr32(img, offsetof(struct ext2_sb_disk, sb_checksum),
		    ext2_sbcsum(img));
	(void)sb;
	return (0);
}

static uint32_t
ext2_eicsum(uint32_t seed, uint32_t ino, uint32_t gen,
    const unsigned char *slot, uint32_t isize)
{
	unsigned char tmp[4];
	uint32_t crc;
	uint16_t zero = 0;
	size_t off;

	ext2_wr32(tmp, 0, ino);
	crc = ext2_crc32c(seed, tmp, 4);
	ext2_wr32(tmp, 0, gen);
	crc = ext2_crc32c(crc, tmp, 4);
	crc = ext2_crc32c(crc, slot, 124);	/* offsetof(chksum_lo) */
	crc = ext2_crc32c(crc, &zero, 2);
	off = 126;
	crc = ext2_crc32c(crc, slot + off, 128 - off);
	if (isize > 128) {
		off = 130;	/* offsetof(chksum_hi) */
		crc = ext2_crc32c(crc, slot + 128, off - 128);
		if (ext2_rd16(slot, 128) >= 4) {	/* extra_isize */
			crc = ext2_crc32c(crc, &zero, 2);
			off += 2;
		}
		crc = ext2_crc32c(crc, slot + off, isize - off);
	}
	return (crc);
}

/* Maintain the resize inode (7) indirect mapping: its blocks live
 * in the reserved GDT area and are consumed as the descriptor table
 * grows.  Rewritten from scratch for the
 * new geometry: DIND[<gdbcount+s>] = <primary block gdbcount+s>,
 * and that block maps the s-th reserved block of every backup group. */
static int
ext2_updresizeino(struct ext2_plan *plan, unsigned char *buf)
{
	const struct ext2_geom *g = &plan->geom;
	uint64_t run_start = (g->bsize > 1024 ? 0 : 1) + 1;
	size_t nent = g->bsize / 4;
	int error;

	if (!plan->has_resize_ino)
		return (0);
	/* DIND block. */
	error = ext2_rdblk(&plan->io, plan->resize_dind_blk, g->bsize, buf);
	if (error)
		return (error);
	memset(buf, 0, g->bsize);
	for (uint32_t s = 0; s < plan->reserved_new; s++) {
		uint64_t idx = (uint64_t)plan->new_gdbcount + s;
		if (idx >= nent)
			return (EINVAL);
		ext2_wr32(buf, (size_t)idx * 4, (uint32_t)(run_start + idx));
	}
	error = ext2_wtblk(plan, plan->resize_dind_blk, buf);
	if (error)
		return (error);
	/* IND blocks for remaining reserved slots. */
	for (uint32_t s = 0; s < plan->reserved_new; s++) {
		uint64_t phys = run_start + plan->new_gdbcount + s;
		size_t e = 0;

		memset(buf, 0, g->bsize);
		for (size_t bi = 0; bi < plan->nbackups; bi++) {
			uint32_t bg = plan->backups[bi];

			if (bg == 0)
				continue;
			if (e >= nent)
				return (EINVAL);
			ext2_wr32(buf, e * 4, (uint32_t)(ext2_groupstart(plan,
			    bg) + 1 + plan->new_gdbcount + s));
			e++;
		}
		error = ext2_wtblk(plan, phys, buf);
		if (error)
			return (error);
	}
	/* Inode 7 slot update (itable block read-modify-write):
	 * i_blocks always; checksum only under metadata_csum. */
	{
		uint32_t ino_off = (uint32_t)(6ull * g->isize);
		uint64_t slot_blk = plan->gds[0].i_table + ino_off / g->bsize;
		unsigned char *slot = buf + (ino_off % g->bsize);
		uint32_t gen, v;

		error = ext2_rdblk(&plan->io, slot_blk, g->bsize, buf);
		if (error)
			return (error);
		gen = ext2_rd32(slot, 100);
		/* i_blocks (512-byte units): DIND block + one IND block
		 * per remaining reserved slot + one leaf block per
		 * (slot, backup group) entry. */
		{
			uint64_t nb = 1ull + plan->reserved_new +
			    (uint64_t)plan->reserved_new *
			    (plan->nbackups > 0 ? plan->nbackups - 1 : 0);

			ext2_wr32(slot, 28, (uint32_t)(nb * (g->bsize / 512)));
		}
		if (g->has_metadata_csum) {
			v = ext2_eicsum(g->csum_seed, 7, gen, slot,
			    g->isize);
			ext2_wr16(slot, 124, (uint16_t)(v & 0xffff));
			if (g->isize > 128 && ext2_rd16(slot, 128) >= 4)
				ext2_wr16(slot, 130, (uint16_t)(v >> 16));
		}
		error = ext2_wtblk(plan, slot_blk, buf);
		if (error)
			return (error);
	}
	return (0);
}

int
ext2growexecute(struct ext2_plan *plan)
{
	const struct ext2_geom *g = &plan->geom;
	unsigned char *buf;
	int error;

	if (plan == NULL || plan->executed)
		return (EINVAL);
	error = ext2growvalidate(plan);
	if (error)
		return (error);
	buf = malloc(g->bsize);
	if (buf == NULL)
		return (ENOMEM);

	/* 0. Resize inode mapping (before GDT writes consume the
	 * indirect blocks in the reserved area). */
	error = ext2_updresizeino(plan, buf);
	if (error)
		goto out;

	/* 1. Relocated inode bitmaps: verbatim copies. (Relocated
	 * block bitmaps are written as final bitmap images below.) */
	for (size_t r = 0; r < plan->nrelocs; r++) {
		struct ext2_reloc *rel = &plan->relocs[r];

		if (rel->kind != 1)
			continue;
		error = ext2_rdblk(&plan->io, rel->from, g->bsize, buf);
		if (error)
			goto out;
		error = ext2_wtblk(plan, rel->to, buf);
		if (error)
			goto out;
	}

	/* 2. Bitmap images (final locations, incl. relocated
	 * block bitmaps).  Compute bitmap checksums into GDs first. */
	for (size_t i = 0; i < plan->nbitmaps; i++) {
		struct ext2_bitmap *bw = &plan->bitmaps[i];
		struct ext2_gdinfo *gd = &plan->gds[bw->cg];

		if (g->has_metadata_csum) {
			uint32_t len = bw->is_inode ? g->ipg / 8 : g->bpg / 8;
			uint32_t c = ext2_crc32c(g->csum_seed, bw->data, len);
			if (bw->is_inode)
				gd->ib_csum = (uint16_t)(c & 0xffff);
			else
				gd->bb_csum = (uint16_t)(c & 0xffff);
		}
		error = ext2_wtblk(plan, bw->blkno, bw->data);
		if (error)
			goto out;
	}

	/* 3. New inode tables: zeroed blocks. */
	memset(buf, 0, g->bsize);
	for (uint32_t cg = plan->old_gcount; cg < plan->new_gcount; cg++) {
		for (uint32_t b = 0; b < g->itpg; b++) {
			error = ext2_wtblk(plan,
			    plan->gds[cg].i_table + b, buf);
			if (error)
				goto out;
		}
	}

	/* 4. Primary GDT. */
	{
		uint64_t start = (g->bsize > 1024 ? 0 : 1) + 1;
		error = ext2_writegdt(plan, start);
		if (error)
			goto out;
	}

	/* 5. Backup GDT copies (+ zeroed reserved remainder for
	 * newly-created backup groups). */
	for (size_t bi = 0; bi < plan->nbackups; bi++) {
		uint32_t bg = plan->backups[bi];
		uint64_t start;

		if (bg == 0)
			continue;
		start = ext2_groupstart(plan, bg) + 1;
		error = ext2_writegdt(plan, start);
		if (error)
			goto out;
		if (bg >= plan->old_gcount) {
			memset(buf, 0, g->bsize);
			for (uint32_t r = 0; r < plan->reserved_new; r++) {
				error = ext2_wtblk(plan,
				    start + plan->new_gdbcount + r, buf);
				if (error)
					goto out;
			}
		}
	}

	/* 6. Backup superblocks. */
	for (size_t bi = 0; bi < plan->nbackups; bi++) {
		uint32_t bg = plan->backups[bi];
		unsigned char img[1024];
		uint64_t off;

		if (bg == 0)
			continue;
		ext2_writesb(plan, img, bg, 1);
		off = ext2_groupstart(plan, bg) * g->bsize +
		    (g->bsize == 1024 ? 0 : EXT2G_SB_OFFSET);
		error = ext2_writecnt(plan, off, img, EXT2G_SB_SIZE);
		if (error)
			goto out;
	}

	plan->executed = 1;
out:
	free(buf);
	return (error);
}

/* ------------------------------------------------------------------ */
/* Layer C: commit                                                     */

int
ext2growcommit(struct ext2_plan *plan)
{
	unsigned char img[1024];
	int error;

	if (plan == NULL || !plan->executed)
		return (EINVAL);
	error = ext2growvalidate(plan);
	if (error)
		return (error);
	ext2_writesb(plan, img, 0, 0);
	error = ext2_writecnt(plan, EXT2G_SB_OFFSET, img, EXT2G_SB_SIZE);
	if (error)
		return (error);
	if (plan->fail_sync)
		return (EIO);
	if (plan->io.sync != NULL && plan->io.sync(plan->io.ctx) != 0)
		return (EIO);
	return (0);
}

void
ext2growplandump(const struct ext2_plan *plan, FILE *out)
{
	if (plan == NULL)
		return;
	fprintf(out,
	    "ext2-grow: blocks %llu -> %llu, groups %u -> %u, "
	    "gdbcount %u -> %u, reserved %u -> %u, "
	    "free_blocks=%u free_inodes=%u, relocs=%zu bitmaps=%zu "
	    "backups=%zu flex=%u mcsum=%d gdtcsum=%d\n",
	    (unsigned long long)plan->old_bcount,
	    (unsigned long long)plan->new_bcount,
	    plan->old_gcount, plan->new_gcount,
	    plan->old_gdbcount, plan->new_gdbcount,
	    plan->reserved_old, plan->reserved_new,
	    plan->final_free_blocks, plan->final_free_inodes,
	    plan->nrelocs, plan->nbitmaps, plan->nbackups,
	    plan->geom.has_flex_bg, plan->geom.has_metadata_csum,
	    plan->geom.has_gdt_csum);
}
