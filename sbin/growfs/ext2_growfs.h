/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Portable ext2 filesystem growth backend for growfs(8).
 *
 * This is the clean-room, growth-only implementation developed in
 * Phase U.3 on Linux and intended for transfer to FreeBSD (U.3.7),
 * where it will sit on top of libext2fs.  The core uses only POSIX
 * pread/pwrite through the eg_io vtable; all platform specifics
 * (device size, mount detection, reload) belong to callers.
 *
 * On-disk structures below mirror sys/fs/ext2fs/ext2fs.h layout
 * (verified by _Static_assert on field offsets).  Supported scope
 * is documented in audit/ext2-growfs/userland-growfs-u3-architecture.md.
 */
#ifndef _EXT2_GROWFS_H_
#define	_EXT2_GROWFS_H_

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#if defined(__linux__)
#include <endian.h>
#else
#include <sys/endian.h>
#endif

#define	EG_SB_SIZE	1024	/* on-disk superblock size */
#define	EG_SB_OFFSET	1024	/* superblock byte offset */
#define	EG_DESC_SIZE	32	/* non-64bit descriptor size (scope) */
#define	EG_INODE_SIZE_MIN	128

/* Feature bits (mirror sys/fs/ext2fs/ext2fs.h). */
#define	EG_COMPAT_RESIZE	0x0010u
#define	EG_COMPAT_SPARSESUPER2	0x0200u
#define	EG_COMPAT_HASJOURNAL	0x0004u
#define	EG_ROCOMPAT_SPARSESUPER	0x0001u
#define	EG_ROCOMPAT_LARGEFILE	0x0002u
#define	EG_ROCOMPAT_HUGE_FILE	0x0008u
#define	EG_ROCOMPAT_GDT_CSUM	0x0010u
#define	EG_ROCOMPAT_DIR_NLINK	0x0020u
#define	EG_ROCOMPAT_EXTRA_ISIZE	0x0040u
#define	EG_ROCOMPAT_METADATA_CKSUM 0x0400u
#define	EG_INCOMPAT_RECOVER	0x0004u
#define	EG_INCOMPAT_META_BG	0x0010u
#define	EG_INCOMPAT_EXTENTS	0x0040u
#define	EG_INCOMPAT_64BIT	0x0080u
#define	EG_INCOMPAT_FLEX_BG	0x0200u
#define	EG_INCOMPAT_CSUM_SEED	0x2000u

#define	EG_BG_INODE_UNINIT	0x0001u
#define	EG_BG_BLOCK_UNINIT	0x0002u
#define	EG_BG_INODE_ZEROED	0x0004u

#define	EG_SB_CLEAN		0x0001u
#define	EG_SB_ERRORS		0x0002u

/* On-disk superblock (first 1024 bytes), kernel field order. */
struct eg_sb_disk {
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

_Static_assert(sizeof(struct eg_sb_disk) == 1024, "eg_sb_disk size");
_Static_assert(offsetof(struct eg_sb_disk, sb_magic) == 56, "magic off");
_Static_assert(offsetof(struct eg_sb_disk, sb_reserved_gdt_blocks) == 206,
    "reserved_gdt off");
_Static_assert(offsetof(struct eg_sb_disk, sb_desc_size) == 254, "desc_size off");
_Static_assert(offsetof(struct eg_sb_disk, sb_log_groups_per_flex) == 372,
    "log_gpf off");
_Static_assert(offsetof(struct eg_sb_disk, sb_backup_bgs) == 588, "backup_bgs off");
_Static_assert(offsetof(struct eg_sb_disk, sb_checksum_seed) == 624, "seed off");
_Static_assert(offsetof(struct eg_sb_disk, sb_checksum) == 1020, "sbchksum off");

/* On-disk 32-byte group descriptor. */
struct eg_gd_disk {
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
_Static_assert(sizeof(struct eg_gd_disk) == 32, "eg_gd_disk size");

/* Host-order group descriptor used in memory. */
struct eg_gd {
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

struct eg_io {
	void *ctx;
	ssize_t (*pread)(void *, void *, size_t, off_t);
	ssize_t (*pwrite)(void *, const void *, size_t, off_t);
	int (*sync)(void *);
};

struct eg_geom {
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

struct eg_reloc {
	uint32_t cg;		/* host group */
	int kind;		/* 0=b_bitmap, 1=i_bitmap */
	uint64_t from, to;
};

struct eg_bitmap_write {
	uint32_t cg;		/* group whose bitmap this is */
	int is_inode;		/* 0=block, 1=inode */
	uint64_t blkno;		/* final location */
	unsigned char *data;	/* bsize image, owned by plan */
};

struct eg_plan {
	struct eg_io io;
	uint64_t device_bytes;	/* capacity from platform layer */
	uint64_t old_bcount, new_bcount;
	uint32_t old_gcount, new_gcount;
	uint32_t old_gdbcount, new_gdbcount;
	uint32_t reserved_old, reserved_new;
	struct eg_geom geom;
	struct eg_sb_disk sb_old;	/* raw primary SB as read */
	struct eg_gd *gds;		/* new_gcount entries, final state */
	struct eg_reloc *relocs;
	size_t nrelocs;
	struct eg_bitmap_write *bitmaps;
	size_t nbitmaps;
	uint32_t *backups;		/* backup groups in new geometry */
	size_t nbackups;
	uint64_t resize_dind_blk;	/* resize inode (7) DIND block, 0=none */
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
int ext2_grow_plan(const struct eg_io *io, uint64_t target_bytes,
    uint64_t device_bytes, uint32_t now, struct eg_plan **out);

/* Re-verify plan invariants (counts, checksums-to-be, overlaps). */
int ext2_grow_validate(const struct eg_plan *plan);

/* Layer B: write relocated/new metadata, bitmaps, GDTs, backups.
 * Leaves primary SB untouched. */
int ext2_grow_execute(struct eg_plan *plan);

/* Layer C: validate, write primary SB in one pwrite, sync. */
int ext2_grow_commit(struct eg_plan *plan);

void ext2_grow_plan_free(struct eg_plan *plan);

/* Human-readable one-line plan summary for tests/tools. */
void ext2_grow_plan_dump(const struct eg_plan *plan, FILE *out);

#endif /* _EXT2_GROWFS_H_ */
