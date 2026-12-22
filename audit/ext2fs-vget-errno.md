# ext2fs errno semantics: stale (ESTALE) vs invalid/corrupt inode (EIO)

Branch: `ext2-softupdates` (rebased onto `main`).
Commit: `93be51d1d62` "ext2fs: return EIO for ordinary free-inode lookup;
preserve ESTALE for stale handles".

This document records the errno decision for each `ext2_vget()` /
`ext2_fhtovp()` path, how NFS stale-file-handle semantics are preserved,
the UFS/FFS reference behavior, the test added, and the open questions.
It does not claim any test was run on a kernel here (see "Build and
validation"): the changes are kernel code and were not compiled or
executed in this environment.

## 1. Functions and paths changed

- `sys/fs/ext2fs/ext2_vfsops.c`
  - `ext2_vget()`:
    - cached `VNON`/`VN_IS_DOOMED` vnode (hash-hit): now drops the
      reference, retries `vfs_hash_get()` once (bounded), uses a live
      vnode if found, falls through to allocate a fresh vnode/inode if
      the retry finds none, and only returns `ESTALE` if a concurrent
      reclaim still owns a `VNON`/doomed vnode after that single retry.
    - fresh vnode after `ext2_vinit()` with `v_type == VNON` (on-disk
      inode unallocated): now returns `EIO` (was `ESTALE`), keeping
      `vgone`/`vput` and `*vpp == NULL`.
  - `ext2_fhtovp()`:
    - pre-screens the inode bitmap before `VFS_VGET()`: clear bit
      (unallocated) -> `ESTALE` (stale handle); bitmap read error ->
      `EIO`.
    - if `VFS_VGET()` then fails, re-screens: still unallocated ->
      `ESTALE`; otherwise propagates the real error (no EIO->ESTALE
      translation).
    - retains the existing post-`VGET` check for `i_mode == 0`,
      generation mismatch, and `i_nlink <= 0` -> `ESTALE`.
- `sys/fs/ext2fs/ext2_orphan.c`
  - new `ext2_inode_bitmap_allocated_ino(struct mount *, ino_t)`
    (1 allocated / 0 free / -1 read error), alongside the existing
    inode-keyed `ext2_inode_bitmap_allocated()`.
- `sys/fs/ext2fs/ext2_extern.h`
  - declaration for `ext2_inode_bitmap_allocated_ino()`.

## 2. errno chosen per case

| Case | Path | Before | After |
|------|------|--------|-------|
| Ordinary lookup, dirent -> unallocated inode (mode 0) | `ext2_vget` fresh VNON | ESTALE | **EIO** |
| Ordinary lookup, cached VNON/doomed vnode, resolved by retry | `ext2_vget` hash-hit | ESTALE | live vnode (success) or fall through |
| Ordinary lookup, cached VNON/doomed still owned after 1 retry | `ext2_vget` hash-hit | ESTALE | ESTALE (genuine reclaim race, documented) |
| Stale NFS handle, unallocated inode (bitmap clear) | `ext2_fhtovp` pre-screen | ESTALE (via VGET) | ESTALE (explicit) |
| Stale NFS handle, allocated but gen mismatch / nlink<=0 | `ext2_fhtovp` post-check | ESTALE | ESTALE (unchanged) |
| Stale NFS handle, out-of-range ino | `ext2_fhtovp` range | ESTALE | ESTALE (unchanged) |
| Inode-table/bitmap I/O error on an allocated inode | `ext2_fhtovp`/VGET | propagated | propagated (not ESTALE) |
| Bitmap read error in fhtovp pre-screen | `ext2_fhtovp` | n/a | EIO |

Rationale: `ESTALE` is the stale NFS file-handle error. Ordinary pathname
lookup of a dirent to a free inode is a metadata consistency error ->
`EIO`. The cached-doomed case is a reclamation race, not corruption; a
single bounded retry handles the common case, and the residual ESTALE is
a genuine concurrent-reclaim transient, distinct from the free-inode
corruption case. `ext2_fhtovp` preserves ESTALE for stale handles by
pre-screening the bitmap (so the new ordinary-lookup EIO does not leak
into the NFS path) and never translating a real I/O error into ESTALE.

## 3. How NFS stale-file-handle semantics are preserved

- `ext2_fhtovp()` still returns `ESTALE` for: out-of-range ino,
  unallocated inode (bitmap clear, checked before and after `VGET`),
  generation mismatch, and `nlink <= 0` (post-check).
- It does not blind-translate `EIO` from `VFS_VGET()` into `ESTALE`; if
  the inode is allocated and `VGET` fails, the real error propagates.
- Reference: `ffs_inotovp()` (sys/ufs/ffs/ffs_vfsops.c) validates range
  then, after `ffs_vgetf()`, rejects `i_mode == 0 || gen mismatch` with
  `ESTALE`; `ffs_vgetf()` itself does not reject a free inode in the
  ordinary path and returns I/O errors from bread/load/vinit. ext2fs
  mirrors the observable contract (ESTALE for stale handles) without
  copying UFS internals (ext2 has its own `ext2_vinit`/mode-0 convention).

## 4. UFS/FFS differences documented

- `ffs_vgetf()` does not use ESTALE as a general rejection for cached
  `VNON`/doomed vnodes; it only special-cases DOOMED under
  `FFSV_REPLACE_DOOMED`. ext2fs now does a bounded retry and only returns
  ESTALE if a reclaim still owns the vnode after that retry.
- `ffs_inotovp()` owns stale-handle validation and returns ESTALE for
  invalid inode/generation combinations. ext2fs `ext2_fhtovp` mirrors
  this via the bitmap pre-screen + post-check.
- Ordinary pathname lookup errors are not conflated with file-handle
  validation errors: the free-inode case is EIO in ordinary lookup but
  ESTALE in `fhtovp`.

## 5. Tests

Added `tests/sys/fs/ext2fs/ext2fs-vget-errno-test.sh` (manual/helper,
not the ATF suite). It:
1. creates a file, notes its inode;
2. unmounts, uses `debugfs -w -R "sif <ino> mode 0"` to make that inode
   unallocated offline while the dirent still names it (intentional
   inconsistency; no e2fsck -fy);
3. remounts and `stat(2)`s the name via a tiny helper capturing errno;
   asserts `EIO` (5), failing if it is `ESTALE` (70) or anything else.

Not covered by that script (require NFS `fhtovp` or fault injection,
exercised on pho by hand): stale handle ESTALE for unallocated/gen
mismatch/nlink<=0; inode-table I/O error not becoming ESTALE; cached
doomed-vnode retry under concurrent reclamation; repeated lookup/reclaim
livelock. The script explicitly does not claim coverage it does not run.

Reproduction: the test's steps 1-3 above; the key precondition is a
directory entry referencing an inode whose mode is 0 on disk.

## 6. Build and validation

- Build: NOT performed in this environment (FreeBSD kernel cannot be
  built here; must be built on pho with the ext2fs module/kernel, e.g.
  `bmake -C sys/modules/ext2fs` / a kernel build including ext2fs).
- Tests: NOT executed. The script is provided for pho. No coverage is
  claimed for unrun tests.
- Manual checks to run on pho: build; mount/create/lookup/unlink/remount
  smoke; DIAGNOSTIC+WITNESS; verify no vnode ref leaks/double vput and
  `*vpp == NULL` on the error paths (ext2_vget EIO, cached-retry ESTALE,
  fhtovp pre-screen paths).

## 7. Open questions / unresolved

- The residual cached-doomed-after-one-retry `ESTALE` is a transient
  reclaim race; whether a caller should instead retry at a higher layer
  is a policy call. Documented, not changed.
- `ext2_fhtovp` does an extra bitmap read (pre-screen + possible
  post-failure re-screen); cost is negligible for the NFS path but is a
  behavior addition (fhtovp now reads the inode bitmap). If that is
  undesirable, the alternative is to keep `ext2_vget` ESTALE for the
  fhtovp caller via a flag — larger surface, not chosen.
- Interaction with the orphan/reclaim code that comments on
  "zero-mode inode reached through ext2_vget (ESTALE)": those paths now
  may observe EIO instead for a fresh free inode; they treat any
  non-EBUSY error uniformly (log/stop/retry), so behavior is preserved,
  but the errno in diagnostics may change.