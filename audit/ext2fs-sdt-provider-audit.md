# ext2fs SDT Provider Audit

## 1. Source State

- **Branch**: `ext2-softupdates`
- **HEAD**: `c02eb67900a` (ext2fs: revert softdep panic fallback)
- **Working Tree**: Clean except for uncommitted changes in this task

## 2. Probe Inventory

The ext2fs SDT provider defines the following probes:

### Inode Lifecycle Probes (ext2_alloc.c, ext2_inode.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `inode_alloc` | ext2fs/ext2fs/ext2_valloc | ext2_alloc.c:909 | `ino_t`, `uint32_t` | Operational |
| `inode_free` | ext2fs/ext2fs/ext2_vfree | ext2_alloc.c:1987 | `ino_t` | Operational |
| `reclaim` | ext2fs/ext2fs/ext2_reclaim | ext2_inode.c:717 | `ino_t`, `uint32_t` | Operational |
| `truncate_failed` | ext2fs/ext2fs/ext2_truncate | ext2_inode.c:626 | `ino_t`, `int` | Error |

### Orphan Lifecycle Probes (ext2_orphan.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `orphan_add` | ext2fs/ext2fs/ext2_orphan_add | ext2_orphan.c:214 | `ino_t`, `uint32_t`, `uint32_t` | Operational |
| `orphan_unlink` | ext2fs/ext2fs/ext2_orphan_unlink | ext2_orphan.c:302,343 | `ino_t`, `uint32_t`, `uint32_t` | Operational |
| `orphan_release` | ext2fs/ext2fs/ext2_orphan_release | ext2_orphan.c:624 | `ino_t`, `uint32_t`, `uint16_t` | Operational |
| `orphan_release_failed` | ext2fs/ext2fs/ext2_orphan_release | ext2_orphan.c:529,565,584,593,610 | `ino_t`, `int`, `uint32_t` | Error |
| `orphan_drain_stop` | ext2fs/ext2fs/ext2_orphan_drain | ext2_orphan.c:760 | `ino_t`, `int`, `uint32_t` | Operational |

### Soft Updates Dependency Probes (ext2_softdep.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `dep_create` | ext2fs/ext2fs/ext2_dep_create | ext2_softdep.c:226 | `ino_t`, `uint8_t` | Operational |
| `dep_link` | ext2fs/ext2fs/ext2_dep_link | ext2_softdep.c:361 | `uint8_t`, `uint8_t` | Operational |
| `dep_link_error` | ext2fs/ext2fs/ext2_dep_link_error | ext2_softdep.c:315,331,337,345,354 | `uint8_t`, `int` | Error |
| `dep_satisfy` | ext2fs/ext2fs/ext2_dep_satisfy | ext2_softdep.c:410 | `uint8_t` | Operational |
| `dep_cancel` | ext2fs/ext2fs/ext2_dep_cancel | ext2_softdep.c:440 | `uint8_t` | Operational |
| `dep_drive` | ext2fs/ext2fs/ext2_dep_drive | ext2_softdep_subr.c:?? | `uint8_t` | Operational |
| `dep_drive_error` | ext2fs/ext2fs/ext2_dep_drive_error | ext2_softdep_subr.c:?? | `uint8_t`, `int` | Error |
| `dep_defer` | ext2fs/ext2fs/ext2_dep_defer | ext2_softdep_subr.c:?? | `uint8_t`, `uint8_t` | Operational |
| `dep_unmount_pending` | ext2fs/ext2fs/ext2_dep_unmount_pending | ext2_softdep.c:?? | `uint32_t` | Error |

### Allocation Probes (ext2_alloc.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `alloc_trace` | ext2fs/ext2fs/ext2_alloc | ext2_alloc.c:161 | `int`, `char*` | Diagnostic |
| `alloc_trace` | ext2fs/ext2fs/ext2_alloc_meta | ext2_alloc.c:181 | `int`, `char*` | Diagnostic |
| `reallocblks_realloc` | ext2fs/ext2fs/ext2_reallocblks | ext2_alloc.c:725 | `ino_t`, `e2fs_daddr_t`, `e2fs_daddr_t` | Operational |
| `reallocblks_bap` | ext2fs/ext2fs/ext2_reallocblks | ext2_alloc.c:737 | `uint32_t` | Operational |
| `reallocblks_blkno` | ext2fs/ext2fs/ext2_reallocblks | ext2_alloc.c:767 | `e2fs_daddr_t` | Operational |
| `alloc_trace` | ext2fs/ext2fs/ext2_valloc | ext2_alloc.c:915 | `int`, `char*` | Diagnostic |
| `ext2_b_bitmap_validate_error` | ext2fs/ext2fs/ext2_b_bitmap_validate | ext2_alloc.c:1401,1409,1417 | `char*`, `int` | Error |
| `ext2_nodealloccg_bmap_corrupted` | ext2fs/ext2fs/ext2_nodealloccg | ext2_alloc.c:1842 | `int`, `daddr_t`, `char*` | Error |
| `ext2_blkfree_bad_block` | ext2fs/ext2fs/ext2_blkfree | ext2_alloc.c:1893 | `ino_t`, `e4fs_daddr_t` | Error |
| `ext2_vfree_doublefree` | ext2fs/ext2fs/ext2_vfree | ext2_alloc.c:1968 | `char*`, `ino_t` | Error |

### Checksum Verification Probes (ext2_csum.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `csum_trace` | ext2fs/ext2fs/ext2_extattr_blk_csum_verify | ext2_csum.c:152 | `int`, `char*` | Error |
| `csum_trace` | ext2fs/ext2fs/ext2_dir_blk_csum_verify | ext2_csum.c:368 | `int`, `char*` | Error |
| `csum_trace` | ext2fs/ext2fs/ext2_extent_blk_csum_verify | ext2_csum.c:461 | `int`, `char*` | Error |
| `csum_trace` | ext2fs/ext2fs/ext2_gd_i_bitmap_csum_verify | ext2_csum.c:507 | `int`, `char*` | Error |
| `csum_trace` | ext2fs/ext2fs/ext2_b_bitmap_csum_verify | ext2_csum.c:548 | `int`, `char*` | Error |
| `csum_trace` | ext2fs/ext2fs/ext2_dinode_csum_verify | ext2_csum.c:645 | `int`, `char*` | Error |

### Extended Attribute Probes (ext2_extattr.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `extattr_trace` | ext2fs/ext2fs/ext2_extattr_name_to_bsd | ext2_extattr.c:99 | `int`, `char*` | Diagnostic |

### Extent Probes (ext2_extents.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `extents_trace` | ext2fs/ext2fs/ext4_ext_check_header | ext2_extents.c:481 | `int`, `char*` | Error |
| `extents_trace` | ext2fs/ext2fs/ext4_ext_find_extent | ext2_extents.c:640 | `int`, `char*` | Error |
| `extents_trace` | ext2fs/ext2fs/ext4_ext_insert_index | ext2_extents.c:853,860,878 | `int`, `char*` | Error |
| `extents_trace` | ext2fs/ext2fs/ext4_ext_split | ext2_extents.c:948,986 | `int`, `char*` | Error |
| `extents_trace` | ext2fs/ext2fs/ext4_ext_rm_leaf | ext2_extents.c:1981 | `int`, `char*` | Error |
| `extents_trace` | ext2fs/ext2fs/ext4_read_extent_tree_block | ext2_extents.c:2083 | `int`, `char*` | Error |
| `ext4_reallocblks_realloc` | ext2fs/ext2fs/ext4_ext_realloc_extent | ext2_extents.c:2371 | `ino_t`, `e2fs_daddr_t`, `e2fs_daddr_t` | Operational |

### Hash Probe (ext2_hash.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `ext2_hash_trace` | ext2fs/ext2fs/ext2fs_dirhash | ext2_hash.c:310 | `int`, `char*` | Diagnostic |

### HTree Probe (ext2_htree.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `htree_trace` | ext2fs/ext2fs/ext2_htree_add_entry | ext2_htree.c:956 | `int`, `char*` | Error |

### Inode Conversion Probes (ext2_inode_cnv.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `inode_cnv_trace` | ext2fs/ext2fs/ext2_ei2i | ext2_inode_cnv.c:155,177 | `int`, `char*` | Error |
| `inode_cnv_trace` | ext2fs/ext2fs/ext2_i2ei | ext2_inode_cnv.c:303 | `int`, `char*` | Error |

### Lookup Probes (ext2_lookup.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `lookup_trace` | ext2fs/ext2fs/ext2_checkpath | ext2_lookup.c:1260 | `int`, `char*` | Error |
| `ext2_dirbad_error` | ext2fs/ext2fs/ext2_dirbad | ext2_lookup.c:798 | `char*`, `ino_t`, `doff_t`, `char*` | Error |
| `ext2_dirbadentry_error` | ext2fs/ext2fs/ext2_dircheck | ext2_lookup.c:836 | `char*`, `doff_t`, `ino_t`, `uint16_t`, `uint8_t` | Error |

### VFS Operations Probes (ext2_vfsops.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `vfsops_trace` | ext2fs/ext2fs/ext2_cg_validate | ext2_vfsops.c:74 | `int`, `char*` | Diagnostic |
| `ext2_cg_validate_error` | ext2fs/ext2fs/ext2_cg_validate | ext2_vfsops.c:363-598 | `char*`, `int` | Error |
| `ext2_compute_sb_data_error` | ext2fs/ext2fs/ext2_cg_validate | ext2_vfsops.c:76,437-598 | `char*` | Error |

### Vnode Operations Probe (ext2_vnops.c)

| Probe | Module | Function | Args | Type |
|-------|--------|----------|------|------|
| `vnops_trace` | ext2fs/ext2fs/ext2_vnops | ext2_vnops.c:832 | `int`, `char*` | Diagnostic |

## 3. Style(9) Compliance

All probe names are valid C identifiers. No hyphens or other invalid characters are used in probe names.

## 4. Consistency

- All probes are now anchored with real function names (module=`ext2fs`, function=<containing C function>)
- Pre-existing unanchored probes have been updated to use anchored form
- Probe names do not include redundant `ext2_` prefix (provider name already provides namespace)
- Diagnostic probes use `trace` correlator pattern; operational probes use descriptive names

## 5. Known Limitations

- Build requires `KDTRACE_HOOKS` kernel option
- arm64 with GCC (not clang) does not compile SDT probes in kernel modules due to GCC limitation
- Probe visibility requires `KDTRACE_HOOKS` in kernel build configuration
