/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Portable ext2 filesystem growth backend for growfs(8).
 *
 * The growth logic is split into a read-only planner, an executor
 * and a commit step.  The core uses only POSIX pread/pwrite through
 * the ext2_io vtable; all platform specifics (device size, mount
 * detection, reload) belong to callers.
 *
 * On-disk structures below mirror sys/fs/ext2fs/ext2fs.h layout
 * (verified by _Static_assert on field offsets).
 */
#ifndef _EXT2_GROWFS_H_
#define	_EXT2_GROWFS_H_

#include <sys/endian.h>
#include <sys/types.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <fs/ext2fs/ext2_csum.h>
#include <fs/ext2fs/ext2_dinode.h>
#include <fs/ext2fs/ext2_sb.h>
#include <fs/ext2fs/ext2fs.h>
#include <fs/ext2fs/fs.h>

/*
 * Feature bits and on-disk constants are defined canonically in
 * the <fs/ext2fs/*.h> headers, shared with the kernel and
 * libext2fs; this header must not redefine them.  The kernel
 * EXT2_HAS_*_FEATURE() macros take an m_ext2fs, which userland
 * does not have, so the backend stores the raw feature words in
 * struct ext2_geom and tests the canonical bits directly.
 * These guards catch drift in values the supported scope
 * depends on.
 */
_Static_assert(EXT2F_COMPAT_RESIZE == 0x0010, "EXT2F_COMPAT_RESIZE");
_Static_assert(EXT2F_COMPAT_SPARSESUPER2 == 0x0200,
    "EXT2F_COMPAT_SPARSESUPER2");
_Static_assert(EXT2F_ROCOMPAT_GDT_CSUM == 0x0010,
    "EXT2F_ROCOMPAT_GDT_CSUM");
_Static_assert(EXT2F_ROCOMPAT_METADATA_CKSUM == 0x0400,
    "EXT2F_ROCOMPAT_METADATA_CKSUM");
_Static_assert(EXT2F_INCOMPAT_META_BG == 0x0010,
    "EXT2F_INCOMPAT_META_BG");
_Static_assert(EXT2F_INCOMPAT_64BIT == 0x0080, "EXT2F_INCOMPAT_64BIT");
_Static_assert(EXT2F_INCOMPAT_FLEX_BG == 0x0200,
    "EXT2F_INCOMPAT_FLEX_BG");
_Static_assert(EXT2F_INCOMPAT_CSUM_SEED == 0x2000,
    "EXT2F_INCOMPAT_CSUM_SEED");
_Static_assert(E2FS_REV0_GD_SIZE == 32, "E2FS_REV0_GD_SIZE");
_Static_assert(SBLOCKSIZE == 1024, "SBLOCKSIZE");

/* On-disk superblock (first 1024 bytes), kernel field order. */
struct ext2_sb_disk {
	uint32_t sb_inodes_count;
	uint32_t sb_blocks_count_lo;
	uint32_t sb_r_blocks_count_lo;
	uint32_t sb_free_blocks_count_lo;
	uint32_t sb_free_inodes_count;
	uint32_t sb_first_data_block;
	uint32_t sb_log_block_size;
	uint32_t sb_log_frag_size;
	uint32_t sb_blocks_per_group;
	uint32_t sb_frags_per_group;
	uint32_t sb_inodes_per_group;
	uint32_t sb_mtime;
	uint32_t sb_wtime;
	uint16_t sb_mnt_count;
	uint16_t sb_max_mnt_count;
	uint16_t sb_magic;
	uint16_t sb_state;
	uint16_t sb_errors;
	uint16_t sb_minor_rev_level;
	uint32_t sb_lastcheck;
	uint32_t sb_check_interval;
	uint32_t sb_creator_os;
	uint32_t sb_rev_level;
	uint16_t sb_def_resuid;
	uint16_t sb_def_resgid;
	uint32_t sb_first_ino;
	uint16_t sb_inode_size;
	uint16_t sb_block_group_nr;
	uint32_t sb_feature_compat;
	uint32_t sb_feature_incompat;
	uint32_t sb_feature_rocompat;
	uint8_t sb_uuid[16];
	uint8_t sb_volume_name[16];
	uint8_t sb_last_mounted[64];
	uint32_t sb_algorithm_usage_bitmap;
	uint8_t sb_prealloc_blocks;
	uint8_t sb_prealloc_dir_blocks;
	uint16_t sb_reserved_gdt_blocks;
	uint8_t sb_journal_uuid[16];
	uint32_t sb_journal_inum;
	uint32_t sb_journal_dev;
	uint32_t sb_last_orphan;
	uint32_t sb_hash_seed[4];
	uint8_t sb_def_hash_version;
	uint8_t sb_jnl_backup_type;
	uint16_t sb_desc_size;
	uint32_t sb_default_mount_opts;
	uint32_t sb_first_meta_bg;
	uint32_t sb_mkfs_time;
	uint32_t sb_jnl_blocks[17];
	uint32_t sb_blocks_count_hi;
	uint32_t sb_r_blocks_count_hi;
	uint32_t sb_free_blocks_count_hi;
	uint16_t sb_min_extra_isize;
	uint16_t sb_want_extra_isize;
	uint32_t sb_flags;
	uint16_t sb_raid_stride;
	uint16_t sb_mmp_interval;
	uint64_t sb_mmp_block;
	uint32_t sb_raid_stripe_width;
	uint8_t sb_log_groups_per_flex;
	uint8_t sb_checksum_type;
	uint8_t sb_encryption_level;
	uint8_t sb_reserved_pad;
	uint64_t sb_lifetime_writes;
	uint32_t sb_snapshot_inum;
	uint32_t sb_snapshot_id;
	uint64_t sb_snapshot_r_blocks_count;
	uint32_t sb_snapshot_list;
	uint32_t sb_error_count;
	uint32_t sb_first_error_time;
	uint32_t sb_first_error_ino;
	uint64_t sb_first_error_block;
	uint8_t sb_first_error_function[32];
	uint32_t sb_first_error_line;
	uint32_t sb_last_error_time;
	uint32_t sb_last_error_ino;
	uint32_t sb_last_error_line;
	uint64_t sb_last_error_block;
	uint8_t sb_last_error_function[32];
	uint8_t sb_mount_opts[64];
	uint32_t sb_usr_quota_inum;
	uint32_t sb_grp_quota_inum;
	uint32_t sb_overhead_clusters;
	uint32_t sb_backup_bgs[2];
	uint8_t sb_encrypt_algos[4];
	uint8_t sb_encrypt_pw_salt[16];
	uint32_t sb_lpf_ino;
	uint32_t sb_project_quota_inum;
	uint32_t sb_checksum_seed;
	uint32_t sb_reserved[98];
	uint32_t sb_checksum;
};

_Static_assert(sizeof(struct ext2_sb_disk) == 1024, "ext2_sb_disk size");
_Static_assert(offsetof(struct ext2_sb_disk, sb_magic) == 56, "magic off");
_Static_assert(offsetof(struct ext2_sb_disk, sb_reserved_gdt_blocks) == 206,
    "reserved_gdt off");
_Static_assert(offsetof(struct ext2_sb_disk, sb_desc_size) == 254,
    "desc_size off");
_Static_assert(offsetof(struct ext2_sb_disk, sb_log_groups_per_flex) == 372,
    "log_gpf off");
_Static_assert(offsetof(struct ext2_sb_disk, sb_backup_bgs) == 588,
    "backup_bgs off");
_Static_assert(offsetof(struct ext2_sb_disk, sb_checksum_seed) == 624,
    "seed off");
_Static_assert(offsetof(struct ext2_sb_disk, sb_checksum) == 1020,
    "sbchksum off");

/* On-disk 32-byte group descriptor. */
struct ext2_gd_disk {
	uint32_t gd_block_bitmap_lo;
	uint32_t gd_inode_bitmap_lo;
	uint32_t gd_inode_table_lo;
	uint16_t gd_free_blocks_count_lo;
	uint16_t gd_free_inodes_count_lo;
	uint16_t gd_used_dirs_count_lo;
	uint16_t gd_flags;
	uint32_t gd_exclude_bitmap_lo;
	uint16_t gd_block_bitmap_csum_lo;
	uint16_t gd_inode_bitmap_csum_lo;
	uint16_t gd_itable_unused_lo;
	uint16_t gd_checksum;
};
_Static_assert(sizeof(struct ext2_gd_disk) == 32, "ext2_gd_disk size");

/* Host-order group descriptor used in memory. */
struct ext2_gdinfo {
	uint64_t b_bitmap;
	uint64_t i_bitmap;
	uint64_t i_table;
	uint32_t nbfree;
	uint32_t nifree;
	uint32_t ndirs;
	uint16_t flags;
	uint16_t itable_unused;
	uint16_t bb_csum;
	uint16_t ib_csum;
	uint16_t gd_csum;
};

struct ext2_io {
	void *ctx;
	ssize_t (*pread)(void *, void *, size_t, off_t);
	ssize_t (*pwrite)(void *, const void *, size_t, off_t);
	int (*sync)(void *);
};

struct ext2_geom {
	uint32_t bsize;
	uint32_t first_dblock;
	uint32_t bpg;
	uint32_t ipg;
	uint32_t ipb;
	uint32_t itpg;
	uint32_t isize;
	uint32_t descpb;
	uint32_t flex_size;	/* 1 when !flex_bg */
	uint32_t compat, incompat, rocompat;
	uint32_t csum_seed;
	int has_metadata_csum;
	int has_gdt_csum;
	int has_flex_bg;
	int has_sparse_super2;
};

struct ext2_reloc {
	uint32_t cg;		/* host group */
	int kind;		/* 0=b_bitmap, 1=i_bitmap */
	uint64_t from, to;
};

struct ext2_bitmap {
	uint32_t cg;		/* group whose bitmap this is */
	int is_inode;		/* 0=block, 1=inode */
	uint64_t blkno;		/* final location */
	unsigned char *data;	/* bsize image, owned by plan */
};

struct ext2_plan {
	struct ext2_io io;
	uint64_t device_bytes;	/* capacity from platform layer */
	uint64_t old_bcount, new_bcount;
	uint32_t old_gcount, new_gcount;
	uint32_t old_gdbcount, new_gdbcount;
	uint32_t reserved_old, reserved_new;
	struct ext2_geom geom;
	struct ext2_sb_disk sb_old;	/* primary SB as read */
	struct ext2_gdinfo *gds;	/* descriptors, final state */
	struct ext2_reloc *relocs;
	size_t nrelocs;
	struct ext2_bitmap *bitmaps;
	size_t nbitmaps;
	uint32_t *backups;		/* backup groups in new geometry */
	size_t nbackups;
	uint64_t resize_dind_blk;	/* inode 7 DIND block, 0=none */
	int has_resize_ino;		/* maintain resize inode mapping */
	uint32_t final_free_blocks;
	uint32_t final_free_inodes;
	uint32_t write_seq;		/* executor pwrite counter */
	uint32_t now;			/* timestamp for SB wtime (0=time()) */
	long fail_after_writes;		/* test hook: -1 disabled */
	int fail_sync;			/* test hook */
	int executed;
};

/* Layer A: load, validate features/geometry, build complete plan.
 * Read-only with respect to the device. target_bytes==0 means "grow
 * to device_bytes". now==0 means time(NULL) at commit. */
int ext2growplan(const struct ext2_io *io, uint64_t target_bytes,
    uint64_t device_bytes, uint32_t now, struct ext2_plan **out);

/* Re-verify plan invariants (counts, checksums-to-be, overlaps). */
int ext2growvalidate(const struct ext2_plan *plan);

/* Layer B: write relocated/new metadata, bitmaps, GDTs, backups.
 * Leaves primary SB untouched. */
int ext2growexecute(struct ext2_plan *plan);

/* Layer C: validate, write primary SB in one pwrite, sync. */
int ext2growcommit(struct ext2_plan *plan);

void ext2growplanfree(struct ext2_plan *plan);

/* Human-readable one-line plan summary for tests/tools. */
void ext2growplandump(const struct ext2_plan *plan, FILE *out);

#endif /* _EXT2_GROWFS_H_ */
