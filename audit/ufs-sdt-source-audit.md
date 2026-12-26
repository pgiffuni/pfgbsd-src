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

- `ffs_alloc.c`
  - `ffs_alloc()` — block allocation entry point (lines ~151). Returns 0 on
    success, `ENOSPC`/`ENXIO` on terminal failure. Has an internal retry
    (`retry:`/`goto retry` on reclaimable space) that is **not** a failure.
    Best point for `alloc` (attempt), `alloc-success` (after `bno > 0`, with
    the physical block), and `alloc-fail` (terminal ENOSPC/ENXIO).
  - `ffs_realloccg()` — fragment/block reallocation (extend in place via
    `ffs_fragextend`, or move via `ffs_hashalloc`/`ffs_alloccg`). Terminal
    failures (`ENOSPC`/`ENXIO`) are reported by the separate `realloccg-fail`
    probe; subordinate `bread()`/`chkdq()` errors and the internal retry are
    not reported as allocation failures. Its low-level block grant surfaces via
    `cg-alloc`.
  - `ffs_fragextend()` — in-place fragment extension (a reallocation sub-path;
    covered by `realloccg`, not separately probed).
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

| Probe | Func | Args (type) | Meaning |
|-------|------|-------------|---------|
| `alloc` | `ffs_alloc` | `ino_t ino, uint64_t lbn, uint32_t size, uint32_t flags` | Compatibility ATTEMPT event at `ffs_alloc` entry (not a successful allocation). |
| `alloc-success` | `ffs_alloc` | `ino_t ino, uint64_t lbn, uint64_t pblk, uint32_t size, uint32_t flags` | Emitted only after the allocation succeeded; `pblk` is the physical block. |
| `alloc-fail` | `ffs_alloc` | `ino_t ino, uint64_t lbn, uint32_t size, uint32_t flags, int error` | Terminal `ffs_alloc` failure (`ENOSPC` or `ENXIO`); not emitted for intermediate quota/retry conditions. |
| `realloccg-fail` | `ffs_realloccg` | `ino_t ino, uint64_t lbprev, uint32_t osize, uint32_t nsize, int error` | Terminal `ffs_realloccg` failure (`ENOSPC`/`ENXIO`); propagated bread()/chkdq() errors are excluded. |
| `inode-alloc` | `ffs_valloc` | `ino_t ino, uint32_t mode` | Inode number granted (before vnode materialization). |
| `inode-alloc-fail` | `ffs_valloc` | `uint32_t mode, int error` | Terminal `ffs_valloc` failure (`ENOSPC`/`ENXIO`). |
| `inode-free` | `ffs_freefile` | `ino_t ino, uint32_t mode` | Inode's in-core free-map bit cleared (logical free), before deferred softdep free/writeback. |
| `free` | `ffs_vfree` | `ino_t ino, uint32_t mode` | Public free request entering `ffs_vfree` (before the softdep/non-softdep split). |
| `cg-alloc` | `ffs_alloccgblk` | `uint64_t cg, uint64_t blkno, uint32_t size` | Full block cleared in cylinder group `cg` (in-core). |
| `cg-free` | `ffs_blkfree_cg` | `uint64_t cg, uint64_t blkno, uint32_t size` | Block/fragment set free in cylinder group `cg` (in-core), before deferred softdep free/`bdwrite`. |
| `bmap` | `ufs_bmaparray` | `ino_t ino, int64_t lbn, int64_t pbn` | Mapping lookup resolved (`pbn == -1` = not allocated); reads included; not an allocation. |
| `indir-update` | `ffs_balloc_ufs2` | `ino_t ino, int64_t lbn, int64_t metalbn, int level` | Single-level indirect block `metalbn` installed for `lbn` (UFS2 path); not all indirect activity. |
| `inode-update` | `ffs_update` | `ino_t ino, int waitfor` | Entry into `ffs_update` (dirty inode); `waitfor` != 0 requests synchronous. Not I/O completion. |
| `dep-inomap` | `softdep_setup_inomapdep` | `ino_t ino, uint32_t type` | Soft dependency created for inode `ino`; `type` = `UFS_DDTYPE_INODEMAP`. |
| `dep-blkmap` | `softdep_setup_blkmapdep` | `uint64_t blkno, uint32_t type` | Soft dependency created for block `blkno`; `type` = `UFS_DDTYPE_BLKMAP`. |
| `dep-inofree` | `softdep_setup_inofree` | `ino_t ino, uint32_t type` | Deferred inode free recorded; `type` = `UFS_DDTYPE_INOFREE`. |
| `dep-blkfree` | `softdep_setup_blkfree` | `uint64_t blkno, uint32_t type` | Deferred block free recorded; `type` = `UFS_DDTYPE_BLKFREE`. |
| `dep-complete` | `handle_written_bmsafemap` | `uint64_t cg, uint32_t flags` | Cylinder-group map buffer written successfully (`WRITESUCCEEDED`); the bmsafemap's dependencies have their map update complete. Map-write completion, not every dependency / not durable-storage proof. |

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

## 7. Soft Updates lifecycle: implemented and deferred

Implemented in this stage:

- `dep-inomap` / `dep-blkmap` / `dep-inofree` / `dep-blkfree` — dependency
  **creation** (unchanged; from the `softdep_setup_*` entry points).
- `dep-complete` — added at `handle_written_bmsafemap()`, emitted only when
  the cylinder-group map buffer write completes successfully (`WRITESUCCEEDED`
  in `flags`). It reports that the map write for cylinder group `bmsafemap->sm_cg`
  completed and that the inodedeps tracked by that bmsafemap had their
  `DEPCOMPLETE` transition applied. It is a map-write completion, not
  completion of every individual dependency and not proof of durable storage
  for all metadata. It is emitted after the inodedep list is processed, with
  the UFS lock held, and arguments are the cylinder group (already in the
  bmsafemap) and the work flags — no pointers, no new locking or allocation.

Deferred (deliberately, with reasons):

- **Individual dependency completion** (e.g. an `inodedep` reaching
  `DEPCOMPLETE` outside the bmsafemap write path) and **cancellation**
  (`cancel_indirdep` setting `GOINGAWAY`): these sit in recovery/truncation
  and journal worklist paths whose object lifetime and lock state are
  context-dependent, and the caller context (e.g. truncation) is specific.
  Instrumenting them risks reporting invalid object state or duplicates.
- **Metadata flush / `softdep_fsync` / `softdep_setup_sbupdate`**: tied to
  write ordering and superblock-dependency lifecycle; the observable
  "completed" point is the buffer completion, already covered by the generic
  `io` provider, so a UFS probe would duplicate it.

If a later stage needs individual completion/cancellation, the safe pattern is
to emit at the explicit state-set site with only scalar ids already present in
the worklist, after re-validating object lifetime with the invariants already
in those functions, and to confirm the transition is not re-entrant.

## 8. Static verification performed (this workspace)

The Linux workspace has no FreeBSD toolchain or kernel headers, so a native
kernel build and DTrace runtime testing were not possible. The following
source-level checks were performed:

- **Triple consistency** (declarations in `ffs_sdt.h`, definitions in
  `ffs_sdt.c`, and `FFS_SDT_PROBE*` call sites): all 18 probes have matching
  `(function, probe name)` pairs and matching argument counts/types.
- **Compile check** of `ffs_sdt.c` (all `SDT_PROBE_DEFINE*`) and representative
  call sites, using the real `sys/sys/sdt.h` macro semantics (4-arg
  `SDT_PROBE_DECLARE`, N-arg `SDT_PROBE_DEFINE*` with type strings, empty
  module) under a stub kernel environment. Both compile cleanly.
- **No behavior change**: probes are added at existing points with scalar
  arguments; no locks, allocations, dereferences, or control-flow changes were
  introduced.

A full FreeBSD kernel/FFS module build (with `KDTRACE_HOOKS`), the
`KDTRACE_HOOKS`-disabled build, and runtime `dtrace -l/-lv` remain to be run by
the maintainer on FreeBSD. On a FreeBSD host, verify with:

```
# kernel + module build with DTrace hooks (Clang; GCC is not the target)
make build
# build with hooks disabled via the usual options, then:
kldload dtraceall
dtrace -l  -P ufs
dtrace -lv -P ufs
```

and run the example scripts in `audit/ufs-sdt-examples.md` under file
create/delete/write/extend/truncate, indirect-block growth, and soft-update
mounts.

## 9. Filesystem identity: recommendation (deferred)

The probes identify resources by inode number, block number, and cylinder group
but not by filesystem instance, which is ambiguous with multiple UFS filesystems
active. Investigation:

- A stable, consumer-friendly, scalar identity is the underlying **device number**
  (`dev_t`), obtainable cheaply as `ump->um_devvp->v_rdev` (or the relevant
  `devvp->v_rdev`). It is not a kernel pointer and requires no string formatting.
- `struct fs` in this tree has no `fs_fsid` field (unlike ext2), and
  `mnt_stat.f_fsid` is a `fsid_t` struct (not a scalar), so a device number is
  the most economical stable scalar.

Recommendation (deferred, not applied broadly): add a leading `dev_t`/numeric
device argument to probes, consistently, in a future change. Because that would
change the positional signature of existing probes (breaking existing D scripts),
the preferred approach is either (a) a dedicated, additive "with-device" variant
of each probe, or (b) a carefully reviewed signature bump with explicit
deprecation. This is intentionally not expanded now: it is secondary, and the
task directs not to broaden every probe automatically. The new `dep-complete`
probe deliberately matches the other dep probes (no device arg) to keep the softdep
group consistent; if device identity is adopted, it should be added to the whole
group together.

## 10. Validation report (static vs build vs runtime)

- **Static/source checks**: performed — triple consistency, stub compile of
  `ffs_sdt.c` and representative call sites, review of all new call sites and
  their lock/context, confirmation that no filesystem behavior changed. See
  section 8.
- **Build checks**: NOT run here (no FreeBSD toolchain). To run on FreeBSD:
  `make build` (Clang) with `KDTRACE_HOOKS`, then the `KDTRACE_HOOKS`-disabled
  build.
- **Runtime / probe-registration / firing / argument-value / semantic checks**:
  - Probe **registration** (`dtrace -l -P ufs`): CONFIRMED by the maintainer.
    All 18 probes appear with provider `ufs`, module `kernel`, and the correct
    function and hyphenated runtime names (verified to match the manpage and
    source declarations exactly).
  - Argument metadata (`dtrace -lv -P ufs`): CONFIRMED by the maintainer for
    five probes — `alloc`, `alloc-fail`, `bmap`, `indir-update`, and
    `inode-update` — matching the declared types.
  - Example **firing**: the maintainer confirmed the `alloc` and `bmap`
    examples fired with plausible values; the test directory
    `/var/tmp/ufs-dtrace-test` is UFS on `/dev/ada1p2`.
  - Not yet demonstrated: firing/argument values for `alloc-success`,
    `realloccg-fail`, `inode-alloc-fail`, and `dep-complete`, and the
    remaining examples (inode activity, Soft Updates dependencies, smoke
    test). These are validated against source declarations only.
  - The maintainer must not be assumed to have run every example; do not treat
    probe appearance in `dtrace -l` as proof of firing or correct argument
    values for probes not specifically listed above.