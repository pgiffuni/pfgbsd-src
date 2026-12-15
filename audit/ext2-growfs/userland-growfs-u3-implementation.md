# Phase U.3.3–U.3.6 — Portable implementation, metadata, crash testing, format edges

Implementation: `sbin/growfs/ext2_growfs.{c,h}` (portable core, POSIX
`pread/pwrite` via `eg_io`), Linux test driver
`sbin/growfs/tests/ext2_growfs_test.c` + suite script
`sbin/growfs/tests/ext2_growfs_test.sh`. Not yet wired into the FreeBSD
`growfs` build or `main()` dispatch (U.3.7 transfer, after libext2fs
merge per U.3.1 gate). All testing on Linux/WSL with e2fsprogs 1.47.2
as oracle; **no FreeBSD build or kernel test is claimed.**

## U.3.3 Geometry (as implemented and tested)

Formulas are exactly those proven in U.2 §2/§4:

- `gdbcount + reserved` invariant; consumption decrements
  `s_reserved_ngdb` in primary and all backup SBs.
- Beyond reserved (non-flex): contiguous extension with relocation of
  displaced b_bitmap/i_bitmap (in that physical order) to free blocks in
  the same group; displacing inode-table blocks or allocated data →
  planner rejects pre-write. No resize-inode indirection for descriptor
  location (kernel `ext2_cg_location` contiguity preserved).
- **Resize inode maintenance (found necessary in testing):** its
  indirect blocks live in the reserved GDT area. The executor rewrites
  the DIND/IND mapping for the new geometry (entries for remaining
  reserved slots × backup groups), updates inode 7 `i_blocks`
  (= DIND + IND + leaf entry blocks, in 512-byte units), and recomputes
  the inode checksum under metadata_csum. Without this, e2fsck reports
  "Resize inode not valid / illegal blocks" after GDT growth — caught
  by T4/T10 in development and fixed.
- flex_bg: skeleton placement for new flex heads; for pre-existing flex
  groups, skeleton is used only if existing groups actually follow it
  and the slots are still free, otherwise metadata appends at the first
  free run after existing flex metadata (matches resize2fs placements
  byte-for-byte in tested cases: ss2 G2 at 1108, flex G8–G10 skeleton).
- Backups: GDT copies written for every backup group in new geometry
  (primary-only `gdwrite` gap in libext2fs is covered here in growfs);
  new backup groups get SB+GDT+reserved-zeroed layout; backup SBs get
  `block_group_nr`, state=0, final counts, own checksum.

## U.3.4 Metadata initialization and checksums

- New itables: fully zeroed blocks written before descriptors reference
  them; `INODE_ZEROED` set only on groups whose itables we zeroed.
- `itable_unused`: ipg under metadata_csum, 0 otherwise (mirrors mke2fs
  observed values); maintained from construction (all new inodes free).
- Bitmaps: metadata blocks (SB/GDT/reserved/own bb/ib/itable, flex-head
  placements, relocation targets) marked used; completed last group
  tail bits cleared/set correctly; tail bits beyond group size / ipg
  set; counts recomputed from final bitmap images (nbfree popcount) and
  cross-summed into SB totals.
- Checksums: self-contained crc32c/crc16 in the backend (table-generated
  from the polynomials); algorithms verified bit-exact in U.3.1 against
  kernel-derived model, libext2fs shared code, and e2fsprogs-stored
  values (SB, GD metadata + legacy, bitmaps, inodes incl. resize inode).
  e2fsck acceptance is corroboration, not the oracle.

## U.3.5 Execution and crash testing (Linux)

Test driver supports `--fail-after N` (write-count fault injection) and
`--fail-sync`. Results on the reference scenario (16M→24M, 518 execute
writes + 1 commit write):

| Injection | Outcome | Recovery |
|---|---|---|
| write 11 (mid-execute) | SB old geometry, clean state | `e2fsck -fy` → clean old geometry |
| write 518 (execute complete, SB write fails) | SB old, valid csum | `e2fsck -fy` → clean old geometry (padding/summary fixes) |
| `--fail-sync` (SB written, sync fails) | New geometry visible, e2fsck clean | "Committed, durability unconfirmed" — reported as COMMIT-FAIL distinctly |
| mid-SB tear (resize2fs comparison, U.2) | primary csum mismatch | backup-SB recovery; our single-`pwrite` SB avoids the field-wise tear window except at device-write granularity |

No atomicity is claimed beyond one 1024-byte `pwrite` + `fsync`
barriers; a torn SB write is checksum-detectable with backup recovery.

Regression suite (`tests/ext2_growfs_test.sh`, all PASS): basic growth,
within-last-group (+1 block), GDT-boundary (264M, reserved 63→62),
legacy gdt_csum, flex_bg (64M→88M), sparse_super2 append-flex (16M→80M),
4K multi-group, data preservation (200KB random file sha256 identical
after 33-group growth), meta_bg/64bit/shrink rejection with unchanged
device hash, mid-execute fault retaining old geometry.
Beyond-reserved relocation (776M, 65→97 groups, crafted reserve=0 image
from U.2) verified in the development suite: e2fsck clean, descriptor
table contiguous 2–5, backup relocations applied. Linux loop-mount
exercise could not be run (no tty for sudo in WSL); mount acceptance
remains to be demonstrated (U.3.7 FreeBSD list covers it natively).

## U.3.6 Format edges

- **sparse_super2:** resolved — images carry both sparse bits; predicate
  precedence (sparse2 first) implemented in `eg_has_sb`; tested green.
- **4K relocation:** tested 4K growth within capacity; 4K beyond-reserved
  relocation not separately imaged (logic is block-size generic;
  1K relocation proven) — listed as a U.3.7 spot-check, not a blocker.
- **FreeBSD kernel acceptance of relocated layout:** source-inferred
  (`ext2_cg_location` contiguity + `ext2_cg_validate` bounds accept the
  relocated b_bitmap placements observed) but **not yet runtime-proven**;
  first item for the FreeBSD test host in U.3.7.
- **Resize inode:** semantics now empirically sufficient for offline
  growth (mapping maintained as in §U.3.3); populated-indirect semantics
  beyond remaining-reserved slots remain unobserved/unneeded.
- **Lazy itables:** growfs always zeroes (conservative choice stands);
  producing a lazy input image remained impossible with local mke2fs
  options, so lazy-input growth is untested beyond descriptor parsing.

## Acceptance checklist status (U.3 §11)

Done (Linux): integration decisions documented; Phase-K checksum/atomic
behavior preserved (kernel untouched by this work); portable
architecture; read-only planning; reserved accounting; beyond-reserved
relocation; flex placement; backup GDT writing; itable/INODE_ZEROED
semantics; descriptor checksums; backup SB semantic validation;
e2fsck acceptance on all supported test images; fault-injection
documentation; data preservation.

Outstanding: Linux loop-mount exercise (environment), **FreeBSD native
kernel acceptance**, libext2fs merge into this tree, FreeBSD build
wiring (growfs Makefile/dispatch/reload helper), transfer package.
Features passing only static/Linux analysis are reported as such.
