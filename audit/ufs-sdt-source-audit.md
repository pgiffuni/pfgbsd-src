# UFS SDT provider: source audit and probe catalogue

Target tree: this checkout (`pfgbsd-src`), based on the FreeBSD `main`
commit `5ef002b0a2e`. The `ufs-dtrace` branch contains two provider commits on
top of that base: `744d7742100` (initial provider) and
`4f1e4eed9e7` (fixes the call-site helper argument order and moves the `free`
probe to `ffs_vfree`). All interfaces below were audited against the current
branch HEAD (`4f1e4eed9e7`).

Provider: `ufs` (SDT). Defined once in `sys/ufs/ffs/ffs_sdt.c` with
`SDT_PROBE_DEFINE`/`SDT_PROVIDER_DEFINE(ufs);`, declared in
`sys/ufs/ffs/ffs_sdt.h`. The module-name field is left empty in every probe,
so the DTrace identity is `ufs::<func>:<name>` (empty module, i.e. `ufs::`
with two colons). Probes are associated with the linker module of their
definition (`sys/ufs/ffs/ffs_sdt.c`, under `optional ffs` in
`sys/conf/files`).

## 1. Important UFS/FFS event paths

Files and the roles they play (verified in this tree):

- `sys/ufs/ffs/ffs_alloc.c`
  - `ffs_alloc()` — block allocation entry point (lines ~150). Returns 0 on
    success, `ENOSPC`/`ENXIO` on failure. This is the single place where a
    logical block is granted physical blocks. Best point for `alloc` /
    `alloc-fail`.
  - `ffs_realloccg()` — fragment/block reallocation (extends in place or
    allocates a new block and frees the old one). Not a separate probe in
    this stage; its allocations surface through `ffs_alloc`.
  - `ffs_nodealloccg()` — inode allocation inside a cylinder group.
  - `ffs_valloc()` — public inode allocation wrapper (line ~1111); selects
    the inode via `ffs_hashalloc(..., ffs_nodealloccg)` and returns a vnode.
    Best point for `inode-alloc` (the inode number is known right after
    `ffs_hashalloc` succeeds).
  - `ffs_alloccgblk()` — allocates one full `fs_bsize` block in a cylinder
    group (line ~1889). Best point for `cg-alloc` (knows the cylinder group
    and the physical block).
  - `ffs_blkfree_cg()` — releases a block/fragment in a cylinder group
    (line ~2279). Best point for `cg-free`.
  - `ffs_vfree()` / `ffs_freefile()` — inode free entry points
    (line ~2825 / ~2844). `ffs_freefile` clears the inode-in-use bit and
    updates cylinder-group counts; best point for `inode-free`.
    `ffs_vfree` is the public "free this inode" wrapper; best point for
    `free`.

- `sys/ufs/ffs/ffs_balloc.c`
  - `ffs_balloc_ufs1()` / `ffs_balloc_ufs2()` — allocate blocks for a
    logical range, creating indirect blocks as needed. The first indirect
    block is allocated in the `if (nb == 0)` block and stored into
    `di_ib[...]`; that is the clean point for `indir-update` (in the UFS2
    variant; UFS1 mirrors it).

- `sys/ufs/ufs/ufs_bmap.c`
  - `ufs_bmap()` / `ufs_bmaparray()` — logical-to-physical conversion for
    a single block. `ufs_bmaparray()` is the common code path for both
    `ufs_bmap` and `ufs_strategy`. Best point for `bmap` (at the final
    `*bnp` assignment, where the physical block is known).

- `sys/ufs/ffs/ffs_inode.c`
  - `ffs_update()` — write the inode to disk (line ~94). Fires when the
    inode is actually written. Best point for `inode-update`.

- `sys/ufs/ffs/ffs_softdep.c`
  - `softdep_setup_inomapdep()` (line ~5253), `softdep_setup_blkmapdep()`
    (line ~5323), `softdep_setup_inofree()` (line ~10989),
    `softdep_setup_blkfree()` (line ~11037) — create soft-update
    dependencies for inode map, block map, deferred inode free, and deferred
    block free respectively. These are the dependency-creation points.
  - Real implementations live inside the `SOFTUPDATES`-enabled build; the
    same-named stub `panic()` versions earlier in the file are compiled out
    in that configuration.

## 2. Best semantic instrumentation points (summary)

| Event | Function | Why this point |
|-------|----------|----------------|
| `alloc` | `ffs_alloc` entry | One allocation attempt per logical block; owns `size`/`flags`. |
| `alloc-fail` | `ffs_alloc` `nospace:` path | Fires only when the retry/cleanup path is exhausted with `ENOSPC`. |
| `inode-alloc` | `ffs_valloc` after `ffs_hashalloc` | Inode number known, vnode not yet fully built; mode known. |
| `inode-free` | `ffs_freefile` after bitmap clear | Inode actually returned to the free map. |
| `free` | `ffs_vfree` entry | Public free request, before the softdep/non-softdep split. |
| `cg-alloc` | `ffs_alloccgblk` return | Cylinder group and physical block known for a full block. |
| `cg-free` | `ffs_blkfree_cg` before `bdwrite` | Block released in its cylinder group. |
| `bmap` | `ufs_bmaparray` final `*bnp` | Exact logical→physical mapping for one block. |
| `indir-update` | `ffs_balloc_ufs2` indirect alloc | New indirect block installed in `di_ib`. |
| `inode-update` | `ffs_update` after IN_MODIFIED check | Inode is about to be written; `waitfor` gives sync/async. |
| `dep-inomap`/`dep-blkmap` | `softdep_setup_*mapdep` | Soft dependency created for a new inode/block. |
| `dep-inofree`/`dep-blkfree` | `softdep_setup_inofree`/`blkfree` | Deferred free dependency recorded. |

Attempt vs. completion: `alloc` and `alloc-fail` are split so consumers can
distinguish attempts from final failure; the other allocation/free probes
fire at the point the on-disk bitmap/inode state has been changed in-core
(before the eventual writeback), i.e. the logical event, not the physical
I/O completion.

## 3. Existing generic coverage (not duplicated)

- `sys/kern/vfs_lookup.c`: `vfs` provider, `namei:lookup:entry/return`.
  Covers name lookup, not allocation. No overlap here.
- `sys/kern/subr_devstat.c`: `io` provider, `io:start/done` with
  `struct bio *` and `struct devstat *`. This is generic BIO start/completion.
  The UFS provider deliberately does **not** re-emit BIO start/done; `bmap`
  reports the logical→physical mapping decision, which is a different
  (and UFS-specific) fact than "a bio was submitted".
- Generic `vfs` vnode operations (`vfs_*`, fbt) cover open/read/write/close
  at the VOP boundary. The UFS probes sit *below* the VOP boundary, on the
  allocation/mapping/metadata-update internals, so they are not duplicative
  of generic vnode-op probes.

## 4. Proposed probe names and argument contracts

All probes use the `ufs:<module>:<func>:<name>` form with an **empty
module**, i.e. the DTrace identity is `ufs::<func>:<name>` (provider, empty
module, function, probe — note the double colon after `ufs`). Hyphens in
names are `double underscore` in the C identifier (`alloc-fail` ->
`alloc__fail`). The call-site helper `FFS_SDT_PROBE<N>(func, name, ...)` takes
the defining C function and the probe name and passes them into the `func` and
`name` slots of `SDT_PROBE*`; this keeps the emitted symbol
(`sdt_ufs__<func>_<name>`) identical to the `SDT_PROBE_DEFINE*` in
`ffs_sdt.c`. Probe argument types are declared only in `ffs_sdt.c`.

| Probe | Args (type) | Meaning |
|-------|-------------|---------|
| `alloc` | `ino_t ino, uint64_t lbn, uint32_t size, uint32_t flags` | Allocation attempt for logical block `lbn`, `size` bytes, `flags` = `ffs_alloc` flags. |
| `alloc-fail` | `ino_t ino, uint64_t lbn, uint32_t size, uint32_t flags, int error` | Allocation failed; `error` is `ENOSPC` in the current path. |
| `inode-alloc` | `ino_t ino, uint32_t mode` | New inode `ino` allocated with `mode`. |
| `inode-free` | `ino_t ino, uint32_t mode` | Inode `ino` freed, `mode` its former type/mode. |
| `free` | `ino_t ino, uint32_t mode` | Public inode-free request for `ino`. |
| `cg-alloc` | `uint64_t cg, uint64_t blkno, uint32_t size` | Full block `blkno` allocated in cylinder group `cg`. |
| `cg-free` | `uint64_t cg, uint64_t blkno, uint32_t size` | Block `blkno` released in cylinder group `cg`. |
| `bmap` | `ino_t ino, int64_t lbn, int64_t pbn` | Logical `lbn` maps to physical `pbn` (`-1` = not allocated). |
| `indir-update` | `ino_t ino, int64_t lbn, int64_t metalbn, int level` | Indirect block `metalbn` installed for `lbn`; `level` = indirection level. |
| `inode-update` | `ino_t ino, int waitfor` | Inode `ino` written; `waitfor` != 0 for synchronous. |
| `dep-inomap` | `ino_t ino, uint32_t type` | Soft dependency created for inode `ino`; `type` = `UFS_DDTYPE_INODEMAP`. |
| `dep-blkmap` | `uint64_t blkno, uint32_t type` | Soft dependency created for block `blkno`; `type` = `UFS_DDTYPE_BLKMAP`. |
| `dep-inofree` | `ino_t ino, uint32_t type` | Deferred inode free recorded; `type` = `UFS_DDTYPE_INOFREE`. |
| `dep-blkfree` | `uint64_t blkno, uint32_t type` | Deferred block free recorded; `type` = `UFS_DDTYPE_BLKFREE`. |

See [Event semantics](#5-event-semantics-independent-of-probe-ids) for what
each event guarantees (request vs. success vs. failure vs. persistence),
independent of the probe IDs.

## 5. Event semantics (independent of probe IDs)

This section states what each event *means* to a consumer, regardless of the
probe identifier chosen. The categories are: **request** (an operation is
attempted/initiated), **success** (a logical in-core state change has been
made), **failure** (an operation definitively failed), and **persistence**
(whether the change is guaranteed on stable storage). No event in this
provider reports completion of the physical disk I/O; that is left to the
generic `io` provider.

| Event | Phase | Guarantee at the probe point |
|-------|-------|------------------------------|
| `alloc` | request | An allocation attempt for logical block `lbn` with the given `size`/`flags`. Fires before the search; says nothing about success. |
| `alloc-fail` | failure | The `ffs_alloc` path is exhausted and returns `ENOSPC` (after cleanup/retry). A final failure, not a transient one. |
| `inode-alloc` | success (logical) | An inode number has been granted by `ffs_nodealloccg` (in-core free map updated). The vnode is not yet materialized; this is the allocation, before vnode creation. |
| `inode-free` | success (logical) | The inode's in-use bit has been cleared in the cylinder group and the cg counts updated (logical free-map change), before any deferred softdep free or writeback. |
| `free` | request | A public "free this inode" request has entered `ffs_vfree`, before the softdep/non-softdep split. Says nothing about whether it succeeds. |
| `cg-alloc` | success (logical) | A full block has been cleared in its cylinder group (bitmap/counts updated in-core), immediately before returning. |
| `cg-free` | success (logical) | A block/fragment has been set free in its cylinder group (bitmap/counts updated in-core), before the deferred softdep free and before `bdwrite`. |
| `bmap` | success (mapping) | A logical-to-physical mapping has been resolved for one block (or reported unmapped as `-1`). Pure lookup; no allocation implied. |
| `indir-update` | success (logical) | An indirect block has been allocated and installed into the inode's `di_ib` pointer (logical mapping update). |
| `inode-update` | request (entry) | Entry into `ffs_update` because the inode is dirty (`IN_MODIFIED` or `waitfor`). Reports that an update is being performed; `waitfor` distinguishes synchronous from lazy. It is **not** completion of the disk write. |
| `dep-inomap` / `dep-blkmap` | success (dependency creation) | A soft-update dependency has been created and linked for the inode/block map. Creation only — not completion. |
| `dep-inofree` / `dep-blkfree` | success (dependency creation) | A deferred free dependency has been recorded. Creation only — not completion, cancellation, or flush. |

Persistence notes:

- None of the allocation/mapping/free events imply the change is durable.
  They reflect in-core (or buffer) state; the actual writeback and any
  softdep dependency completion happen later and are not reported here.
- `inode-update` with `waitfor != 0` requests a synchronous inode write, but
  the probe fires on entry, so it does not by itself prove the write
  completed.
- `alloc-fail` is the only failure event; it is specific to the `ENOSPC`
  path of `ffs_alloc` and does not cover `ffs_realloccg` failures.

## 6. Lifetime, locking, module-boundary concerns

- **No stack-local pointers.** All arguments are scalars (numbers), so no
  pointer lifetime issues. Objects are referenced by inode/block number,
  not by pointer.
- **No dereference/lock/allocation at the probe site.** Probes are placed
  after the relevant state is already established, without taking extra
  locks or allocating. `cg-alloc`/`cg-free` read `cgp->cg_cgx`/block numbers
  already in hand; the UFS lock is held as per the surrounding code.
- **Module boundary.** `ffs_sdt.c` is in the same FFS linker module as every
  call site (`optional ffs` in `sys/conf/files`). Probes are defined exactly
  once and declared in `ffs_sdt.h`; no probe spans an unloadable boundary.
  When FFS is built into the kernel vs. as a module, the provider moves with
  it because the definition and call sites share the module.
- **Build with and without `KDTRACE_HOOKS`.** With `KDTRACE_HOOKS` off,
  `sys/sys/sdt.h` expands every `SDT_PROVIDER_DEFINE/DECLARE` and
  `SDT_PROBE*` to nothing, and `__sdt_used` marks the (absent) provider
  unused. Call sites become no-ops; no behaviour change.
- **Softdep safety.** Dependency-creation probes fire in `softdep_setup_*`
  after the dependency is linked into its `bmsafemap`/worklist, with the UFS
  lock held and the inode/block number known. They report creation only.
  Completion, cancellation and metadata-flush transitions were **not**
  instrumented: they occur in journal/worklist completion paths where the
  referenced objects may already be gone or the state is being mutated, so
  exposing them at a single point risks reporting invalid object state.
  This is deliberate per the task's "omit if not safe" rule.

## 7. Deferred / omitted softdep events

- Dependency completion (`DEPCOMPLETE`), cancellation (`GOINGAWAY`/cancel),
  and metadata flush/`softdep_fsync`/`softdep_setup_sbupdate` are deferred.
  Reasons: they are either asynchronous completion callbacks (object may be
  freed before the consumer observes them) or superblock-dependency lifecycle
  tied to write ordering; instrumenting them without changing state machines
  risked reporting transitions that are not observable at a stable point.
- If a later stage needs them, the safe pattern is to emit at the explicit
  state-set site (e.g. where `DEPCOMPLETE` is first set) with only scalar
  ids already present in the worklist, and to validate object validity with
  the invariants already present in those functions.

## 8. Build / verification status

The new files were syntax-checked with the real `sys/sys/sdt.h` macro set
(4-argument `SDT_PROBE_DECLARE`, N-argument `SDT_PROBE_DEFINE*` with type
strings, empty module) using a stub kernel environment; both `ffs_sdt.h`
and `ffs_sdt.c` compile cleanly. A full FreeBSD kernel/FFS module build,
the `KDTRACE_HOOKS`-disabled build, and runtime `dtrace -l/-lv` were not
possible in this Linux workspace (no FreeBSD toolchain or kernel headers).
On a FreeBSD host, verify with:

```
# kernel + module build with DTrace hooks
make build
# build with hooks disabled (e.g. -DKDTRACE_HOOKS off via the usual options)
# then, on a booted DTrace-enabled system:
kldload dtraceall
dtrace -l  -P ufs
dtrace -lv -P ufs
```

and run the example scripts in `audit/ufs-sdt-examples.md` under file
create/delete/write/extend/truncate, indirect-block growth, and soft-update
mounts.