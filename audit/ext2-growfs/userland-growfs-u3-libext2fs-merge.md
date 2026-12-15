# Phase U.3.1 — libext2fs three-way integration audit (gate)

Sources compared at exact commits:

- **Ours (kernel):** `pgiffuni/pfgbsd-src` `ext2-growfs` @ `2ad5fad0f67`
  (`sys/fs/ext2fs/ext2_csum.c` 754 lines, incl. Phase-K changes).
- **Theirs:** `realchonk/freebsd-src` `ext2fs-user-tools` @ `00350bf779b`
  (`lib/libext2fs/*`, shared `sys/fs/ext2fs/ext2_sb.c`,
  refactored `sys/fs/ext2fs/ext2_csum.c` 993 lines, `ext2_csum.h`).
- **Oracle:** e2fsprogs 1.47.2 on-disk stored checksums (images/local
  experiments from U.2, preserved in `/tmp/kilo/u2/images/`).

## 4.1 Checksum implementation comparison

### Algorithm inventory

| Function area | Ours (kernel ext2_csum.c) | libext2fs branch | Verdict |
|---|---|---|---|
| Seed derivation | `ext2_sb_csum_set_seed`: CSUM_SEED→stored; else metadata_csum→crc32c(~0,uuid); else 0 | `ext2_csum_seed(sb)`: identical logic, pure function | **Identical semantics** |
| SB checksum | verify `crc32c(~0, sb[0..sbchksum))` + type check ELF | `ext2_sb_csum_check/update/fits`: same coverage, same type gate | **Identical** |
| GD checksum (metadata_csum) | crc32c(seed, le32(group)\|\|gd[0..30)\|\|0x0000\|\|tail to desc_size), lo16 | `ext2_gd_csum_value(seed,group,gd,desc_size)`: same serialization/coverage | **Identical** |
| GD checksum (legacy GDT_CSUM) | crc16(~0,uuid)\|\|le32(group)\|\|gd[0..30), tail only if 64BIT | kernel wrapper in new file: same; userland `ext2_gd_csum_legacy`: same prefix, tail if `offset < desc_size` (diverges only when desc_size>32 without 64BIT — a combination growfs rejects anyway) | **Equivalent in supported scope** |
| Bitmap checksums | crc32c(seed, bitmap, ipg/8 or fpg/8); lo16 stored, hi16 iff desc_size ≥ hi-field offset | `ext2_bitmap_csum_value` + `ext2_gd_{b,i}bitmap_csum_update(seed,data,size,gd,desc_size)`: same size/coverage/hi rule | **Identical** |
| Inode checksum | seed → crc32c(ino LE) → crc32c(gen LE) → crc32c(inode fields per extra_isize) | `ext2_ei_csum_value(seed,ino,gen,di,isize)`: same composition, self-contained | **Identical** (see test below) |
| Dirent/extent/extattr | kernel wrappers on `struct inode*`/`struct buf*` | same code retained under `#ifdef _KERNEL`; userland variants added | N/A for growfs (never writes dirents/extents); retained kernel-side unchanged in substance |

Endianness: both sides convert explicitly (`le32toh/htole16` on group
number and stored fields; uuid/hash-seed bytes used raw). Coverage
exclusions match (gd: csum field zeroed via dummy; SB: stops at
`e4fs_sbchksum`; inode: stops at chksum_lo/hi per extra_isize rules).

### Cross-implementation empirical test (this audit)

Harness `/tmp/kilo/u3/` (preserved; sources `harness.c`,
`crc32c_provider.c`, shim headers copied from in-tree BSD headers):
compiles the branch's `ext2_csum.c` in userland mode (`!_KERNEL`) on Linux
and calls its pure functions on identical image inputs. Compared three
ways: **libext2fs-branch code vs Python reimplementation transcribed from
our kernel code (`/tmp/kilo/u2/crclib.py`) vs e2fsprogs-stored values**.
Results (all bit-exact):

- `a16.img` (metadata_csum+csum_seed, 1K): seed `599dfc18` ✓ (= stored
  seed = crc32c(~0,uuid)); SB check passes, `sb_csum_update` == stored
  `fa0316c5`; GD0/GD1 metadata csums `cd52/6681` == stored; block-bitmap
  lo16 match (GD0 `2b06`, GD1 `40f8`); inode-bitmap lo16 match on
  initialized groups; inode 2/11 csum lo16 match stored (`70a9/ffcc`).
- `legacy.img` (uninit_bg/GDT_CSUM, no metadata_csum): GD legacy crc16
  `b96a/a322` == stored for both groups. (SB check correctly inapplicable:
  stored field 0, check returns EIO — must only be called when
  metadata_csum is set, as both implementations guard.)
- `flex.img` (flex_bg, 8 groups): all 8 GD csums == stored; bitmap lo16
  match on every initialized bitmap.
- `nonstd.img` (4K, bpg=8192≠32768): SB/GD/bitmap csums all match stored
  (see §4.3 — image valid for e2fsprogs, rejected by FreeBSD kernel).

Conventions confirmed on all images: UNINIT groups store bitmap csums 0
(recomputation over the raw block differs — the kernel initializes the
bitmap and sets the csum on first use; growfs avoids this state entirely
by fully initializing new groups); unused inode slots store csum 0.

**Verdict:** the branch's checksum refactor is algorithmically identical
to ours in supported scope. Reuse the pure functions; keep kernel
wrappers (`m_ext2fs`/`buf` forms) in the kernel file.

## 4.2 Atomic descriptor reads

**Why Phase-K needed them:** `ext2_reload()` publishes a new descriptor
array + group count while read-only operations run concurrently.
Count-bounded readers snapshot via `ext2_gd_load()` (ext2_extern.h:415:
acquire-load count, then atomic-load pointer + bounds check), used by
bitmap verification at ext2_csum.c:498/545. Additionally, allocator paths
drop `EXT2_LOCK` around `bread()` and (after our fix) re-bracket the
verification calls with the lock; the gd snapshot keeps the descriptor
pointer/count pair coherent regardless.

**What the branch does:** its kernel-side
`ext2_gd_i/b_bitmap_csum_verify` (new ext2_csum.c:611/649) reads
`fs->e2fs_gd[cg]` directly — **no `ext2_gd_load`, no cg bounds check**.
Taken wholesale, this regresses Phase-K: a verify racing a reload could
dereference the retired (but still allocated — retired list) array with a
stale `cg` beyond the new count, or pair a new pointer with stale
geometry fields. (Memory safety is backstopped by the retired list, but
checksum results could be computed against the wrong descriptor.)

**Decision:**

- Shared *pure* checksum functions (`*_value`, `*_update`, seed): no
  atomics needed — pure computations; userland is single-threaded offline.
  **Reuse as-is.**
- Kernel wrappers (`ext2_gd_*_csum_verify/set(struct m_ext2fs*,...)`,
  `ext2_gd_csum_verify/set`): **kernel-specific, keep ours** — retain
  `ext2_gd_load()` + bounds check and the allocator EXT2_LOCK bracketing
  from Phase K. The merge of ext2_csum.c must be a 3-way reconciliation:
  take their pure-function extraction, keep our wrapper bodies.
- Userland growfs never needs `ext2_gd_load`: its descriptor table is
  private memory in a single-threaded offline process. The abstraction
  boundary (pure functions shared, synchronization kernel-only) is
  exactly the branch's own design intent — the regression risk is only
  if their kernel wrappers replace ours unreviewed.

## 4.3 Superblock verification (`bpg == bsize * 8`)

Initial concern (raised in U.2) was that libext2fs `ext2fs_sbverify`
(sblock.c:198) is stricter than the kernel. **Correction after checking
our tree:** the FreeBSD kernel itself requires it —
`ext2_compute_sb_data` rejects `e2fs_bpg != e2fs_bsize * 8` with
"non-standard group size unsupported" (ext2_vfsops.c:567–571). sbverify
mirrors the kernel here, including frag==block, log-size bounds,
first_dblock consistency, reserved ≤ bsize/4, ipg bounds, rev checks.

Empirical confirmation: `nonstd.img` (4K blocks, bpg=8192) is accepted by
e2fsck and its checksums verify, but the FreeBSD kernel would refuse it
at mount/reload. Since growfs' contract is "produce geometry the FreeBSD
kernel reload accepts", gating on sbverify's bpg rule is **correct for
the FreeBSD target** and is adopted. (A hypothetical Linux-only build
would inherit the restriction unnecessarily — acceptable; documented.)

Remaining sbverify gaps vs kernel (growfs must add): `ipg % ipb == 0`
exactness, `icount == gcount*ipg` cross-check, free-count sanity beyond
kernel checks. These are planner validations (§U.3.3), not libext2fs
defects per se.

## 4.4 Reuse decision (final classification)

| Component | Decision |
|---|---|
| Checksum algorithms (pure functions) | **Reuse after verification** — done above, bit-exact 3-way |
| Superblock I/O (`ext2_sbget`, `ext2fs_sbwrite`, backup placement helpers) | **Reuse** |
| Group descriptor I/O (`gdread`) | **Reuse** |
| Backup GDT writing | **Extend** — `gdwrite` is primary-only; growfs adds backup copies (or library extension) |
| Kernel buffer-cache operations (`buf`, `bread`, `m_ext2fs` wrappers) | **Kernel-specific** — stay in kernel, keep Phase-K synchronization |
| Geometry validation | **Shared rules, separate checks** — sbverify as base + growfs planner invariants |
| Growth planning | **New implementation** (growfs) |
| Metadata relocation | **New implementation** (growfs) |
| flex_bg placement | **New implementation** (growfs; libext2fs has no placement logic) |
| Device-size / mount-state detection | **Platform-specific** (growfs; libext2fs `type.c` covers open/resolution only) |

## Gate U.3.1 verdict

**PASS with conditions.** Safe approach established:

1. Merge libext2fs into this tree as the userland foundation, with
   ext2_csum.c reconciled 3-way (their pure functions in; our kernel
   wrappers + `ext2_gd_load` + bounds checks retained).
2. Growfs growth logic (planner, relocation, flex placement, backup GDT)
   implemented in growfs on top of libext2fs — not in the library initially.
3. `ext2fs_sbverify` adopted as baseline gate (its bpg rule matches the
   kernel); planner adds the remaining invariants.
4. No kernel synchronization weakened; no growfs behavior depends on
   e2fsprogs at runtime.

Until item 1's merge actually lands, Linux-side development (U.3.2+)
proceeds against a clean-room portable backend with libext2fs-shaped
interfaces (same structs/functions), so the eventual swap is mechanical.
No production code was changed by this audit.

## U.3.7A integration outcome (executed after this audit)

Landed in two commits on `ext2-growfs`:

- `380fdd18bd3` — libext2fs + shared sources + wiring imported;
  kernel `ext2_csum.c` reconciled (diff vs the branch file is exactly
  the reapplied Phase-K protections: `ext2_gd_load()` snapshot +
  bounds check in both bitmap verify functions; allocator lock
  bracketing untouched). `ext2fs.h` gained a self-include of
  `<sys/queue.h>` for its STAILQ list.
- `39d8b9b3338` — growfs backend now calls the shared pure checksum
  functions and shared `ext2_sbget()`; its private crc32c/crc16/SB/GD/
  bitmap/inode implementations are deleted (206 lines removed).
  Feature bits come solely from canonical `<fs/ext2fs/ext2fs.h>`
  (`EXT2F_*`); the backend's local EXT2G_* feature definitions are
  gone, with drift-guard static asserts for scope-critical bits.
  The `ext2grow*` API and `ext2_io` boundary are unchanged.

Verification: full Linux regression suite passes against the shared
code (built from tree sources); kernel files pass clang
`-fsyntax-only`. Native build attempts on this host: `bmake` stops at
missing staged FreeBSD headers (`sys/disklabel.h`, generated
`errno.h`/`stdint.h` — both are buildworld-stage artifacts), so a
linked native build is **not** claimed. As a stronger-than-syntax
check, libext2fs objects (type/sblock/group/block/inode/journal),
shared ext2_csum.o/ext2_sb.o and the backend all compile cleanly
with `clang --target=x86_64-unknown-freebsd` against staged FreeBSD
headers (object level only, no link). Remaining for a FreeBSD host:
full `buildworld`/`buildkernel` with the new wiring, growfs Makefile
integration, and the U.3.7 kernel acceptance matrix.
