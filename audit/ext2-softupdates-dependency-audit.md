# ext2 Soft Updates dependency audit (source-level)

Branch: `ext2-softupdates`
HEAD: `e438dfbb75b` ("audit: pho validation runbook for ext2fs vget errno semantics")
Working tree: one uncommitted unrelated edit `sbin/Makefile` (+`fsck_ext2fs` in SUBDIR),
LEFT UNTOUCHED per instructions.  No production source/tests/docs/build modified, no
commits, no branch change.  Committed source/history authoritative.

Evidence legend: [SRC] confirmed in this checkout; [INFERRED] reasoned from source;
[EXT] canonical/UFS/external; [EXPERIMENT] needs test/run.  The checkout is a partial
FreeBSD tree (has sys/kern/vfs_bio.c, geom/*, cam/*, ufs/ffs/ffs_softdep.c, fs/ext2fs/*;
lacks sys/kern/bio.c).  Files referenced here all exist in the checkout unless marked.

Scope note: the assignment is complete; this document is Deliverable A (main audit).
It covers §3 (dependency model), §4 (allocation rollback/failure atomicity), §5
(coverage inventory), §6 (block reuse/revoke), §9 (crash-state summary).  Deliverable B
(journal integration plan) and C (test plan) are separate documents and cross-reference
this one.  It does not implement UFS-style rollback or redesign soft updates.

---

## 1. Dependency architecture (current) [SRC]

Files: ext2_softdep.h/.c, ext2_softdep_subr.c; created/used in ext2_balloc.c,
ext2_alloc.c, ext2_extents.c, ext2_htree.c, ext2_lookup.c.

Structures/types (ext2_softdep.h):
- `struct ext2_dep { uint8_t dep_state; struct buf *dep_bp; struct ext2_dep *dep_prereq;
  struct ext2_dep *dep_dependent; ... refcnt, dep_sd, dep_type; }` (~145-151).
- States: `EXT2_DEP_PENDING=0, SATISFIED, CANCELLED` (~122-124).
- Types: `EXT2_DEP_NEWBLK=1, EXT2_DEP_METADATA` (~111-112).
- Async classes: `EXT2_SD_ASYNC_NEWBLK=0x01, EXTENT=0x02, DIR=0x04` (~215-217).
- `EXT2_BP_DEP(bp)=(bp)->b_fsprivate1` (~226) — attached to buffer, not b_dep (so
  ext2fs and UFS don't collide on the UFS softdep vtable).
- `EXT2_DEP_MAXDEPTH 8` (~132).

Lifecycle functions:
- create ext2_dep_create (ext2_softdep.c:158): allocates dep, inserts on sd_all,
  EXT2_SET_BP_DEP(bp,dep), refcnt 1, PENDING; returns NULL if ip/bp NULL, sd==NULL,
  buffer already has a dep, or sd_shutting_down.
- ref/rele: ext2_dep_ref_locked (:203), ext2_dep_rele (:216) -> ext2_dep_free when
  refcnt 0 (:240).
- link ext2_dep_link (:273): ELOOP if dep==prereq / cycle / depth>8; EINVAL if dep
  already has prereq or prereq already has a dependent; returns 0 if prereq not PENDING.
- unlink ext2_dep_unlink (:327): clears prereq/dependent links, releases prereq ref.
- satisfy ext2_dep_satisfy (:352): PENDING->SATISFIED, clear dep_bp, unlink, rele.
- cancel ext2_dep_cancel (:380): PENDING->CANCELLED, clear dep_bp, unlink, rele.
- subr: ext2_dep_bwrite_depth (:60) recursively writes prereq, clears dep from buffer,
  bwrite, then satisfy (ok) or cancel (err).  ext2_dep_drive_depth (:133) forces prereq
  writes before the dependent (called from ext2_strategy, ext2_vnops.c:1594).
  ext2_dep_biodone (:183) satisfices/cancels on deferred completion.  defer (:215) and
  write (:250) defer only if async class enabled AND no prereq AND PENDING, else
  synchronous ext2_dep_bwrite (or plain bwrite/bdwrite if dep==NULL).  bdwrite (:278),
  bawrite (:302), discard (:322, clear dep + cancel without writing).

Coverage fact [SRC]: ext2_dep_create is called ONLY in ext2_balloc.c:276-277 (indirect
new-block ndep + parent metadata pdep).  All ext2_dep_write/defer callers elsewhere
(ext2_extents.c:833/1008/1129, ext2_htree.c:472/863/866/992/1051, ext2_lookup.c:1054/
1057/1094/1114/1116/1144, ext2_alloc.c:753/759) pass buffers with EXT2_BP_DEP==NULL,
so they execute plain bwrite/bdwrite — no dependency edge.  The forest is therefore
instantiated only for indirect-block new-block→parent ordering.

## 2. Single-parent forest (§3.1) [SRC]

One dep_prereq, one dep_dependent (ext2_softdep.h:150-151) => a forest of directed
chains/trees with in-degree ≤1 and a single child slot.  ext2_dep_link enforces:
no self/cycle (ELOOP), depth ≤ 8 (ELOOP), dep must not already have a prereq (EINVAL),
prereq must not already have a dependent (EINVAL), prereq must be PENDING (else no link,
return 0).  Teardown: unlink + refcount release; terminal states freed by ext2_dep_free.

Is it strictly a forest under all concurrency? The link/satisfy/cancel operate under
EXT2_SOFTDEP_LOCK, and the cycle/depth/parent checks are under that lock, so the
single-parent/single-child invariant holds per-lock for the linked graph.  However:
- There are relationships NOT represented by these fields: ordering that relies on
  program order, synchronous-by-default writes, or the buffer cache is not a dependency
  edge.  The forest only captures the explicit new-block→parent edge.
- Under deferred mode, a dep can remain PENDING across operations; the depth-8/single-
  parent limits bound chain length.  A chain needing fan-in (two prereqs) or >8 depth
  cannot be represented as one edge — would need an intermediate node (but the model has
  no AND node, so fan-in genuinely cannot be represented; a chain can only serialize).

Consequences of single-parent:
- Multiple independent prerequisites (fan-in/AND): NOT representable as one dep; would
  need an intermediate aggregation node that the model lacks.  Latent (no current caller).
- Crossing operation/transaction boundaries: a dep can stay PENDING across them, but
  depth-8 and single-parent limit long chains; crossing a transaction boundary with an
  unsatisfiable-in-transaction prereq is not expressible as one edge.
- Representable via intermediate node: a chain A->B->C is fine; A->C with B as an
  intermediate is representable; A needing both B and D (AND) is not.

## 3. Cycle/depth failures and the single link caller (§3.2) [SRC]

Call-site inventory (ext2_dep_link): exactly ONE — ext2_balloc.c:279 `ext2_dep_link(pdep,
ndep)`; its return value is IGNORED (not checked).  (ext2_dep_link is also declared in
ext2_softdep.h:235 but that's the prototype.)

Behavior if it returns ELOOP (cycle/depth/self) or EINVAL (dep has prereq / prereq has
dependent): the link simply doesn't take effect; the code proceeds to write nbp then bp
relying on program order.  There is no retry, no defer, no abort, no propagation to the
VOP.  Metadata (the parent indirect block `bp`) may be about to be/was written; the
new block nbp is written first.  Allocations/references: the deps pdep/ndep remain
attached (PENDING) if not linked; they are cleaned when their writes complete (satisfy)
or fail (cancel).  A dependent write (bp) can proceed despite the failed link because
the link result is ignored — but the subsequent ext2_dep_bwrite(bp) still honors whatever
prereq pdep has (none, if link failed) so it writes bp.  [INFERRED consequence; the
exact on-disk safety if a link unexpectedly fails depends on program order being the
real ordering — to confirm with fault injection.  Currently the only link site and the
intended direction make a cycle/depth/EINVAL here unlikely in practice, but the ignored
return is a latent robustness gap, not a demonstrated bug.]

ext2_dep_create returns NULL (not an error) on: NULL ip/bp, sd==NULL, buffer already has
a dep, sd_shutting_down.  ext2_balloc.c:277-279 guards `if (pdep && ndep)` before
linking, so NULL create also degrades to no-link/program order.  [SRC]

## 4. Allocation rollback and failure atomicity (§4) [SRC]

States (ext2_extern.h:100-103): ALLOCATED=0, MAPPED, PUBLISHED, ROLLED_BACK.
Legal transitions (ext2_alloc_transition, ext2_alloc.c:509-528):
  ALLOCATED -> MAPPED | ROLLED_BACK
  MAPPED   -> PUBLISHED | ROLLED_BACK
  PUBLISHED, ROLLED_BACK -> terminal (KASSERT false on any transition).
Meaning in practice:
  ALLOCATED: ext2_alloc_run allocated the run (bitmap marked, accounting applied).
  MAPPED: the block number is installed in the map (bap[off]=pref in balloc; or the
     extent tree written via ext4_ext_dirty in extents) — metadata references it but
     the referencing metadata write may not be complete.
  PUBLISHED: the referencing metadata write completed (sync ext2_dep_bwrite(bp) returned
     in balloc:383, or ext4_ext_dirty wrote the tree in extents:1407) — block named by
     on-disk metadata.  Terminal.
  ROLLED_BACK: from ALLOCATED or MAPPED only — revert accounting, free run via
     ext2_abort_allocated_runs->ext2_blkfree (blocks to bitmap), drop hints
     (ext2_alloc.c:445-474).  ext2_rollback_unpublished (alloc.c:425) is the scalar
     wrapper (accounting_applied=true).

Rollback/cancel paths [SRC]:
- balloc new-block write failure (ext2_balloc.c:~293): ext2_dep_discard(bp) [cancel
  parent dep] + ext2_rollback_unpublished(ip,pref,1) [free the new block].
- balloc parent-write failure after child ok (ext2_balloc.c:~313): ext2_rollback_
  unpublished(ip,pref,1) [child on disk but unreachable -> free]; the parent dep is
  cancelled by ext2_dep_bwrite(bp)'s internal cancel on bwrite error (subr.c:103).
- balloc pref>UINT_MAX not yet installed (ext2_balloc.c:~357): ext2_rollback_allocation.
- extents cleanup on error (ext2_extents.c ~1390-1407): rollback via ctx then MAPPED/
  PUBLISHED transitions only on success.
Answers:
1. "Unpublished" = allocation in ALLOCATED or MAPPED (not yet PUBLISHED); the block is
   not yet named by completed on-disk metadata.
2. Published at: balloc after ext2_dep_bwrite(bp) succeeds (line 383); extents after
   ext4_ext_dirty writes the tree (line 1407).
3. Rollback after a metadata write submitted: yes for the PRE-submit/allockated/mapped
   states; once PUBLISHED (metadata write completed) rollback is terminal and not done.
   A sync write that failed -> rollback; a deferred write that later fails -> the
   allocation is already PUBLISHED only if the write "completed"; a deferred parent
   that never completes is a different (unmount/cleanup) concern.
4/5. Failed op leaving allocated-but-unreachable: possible transiently but rollback
   frees it; reachable-but-free: the design avoids freeing a PUBLISHED block (rollback
   not from PUBLISHED); a reachable block should not be freed.  [INFERRED for crash
   interleavings; see §9.]
6. Counters/bitmaps: rollback reverts i_blocks accounting and frees the run to the
   bitmap (ext2_abort_allocated_runs).  [SRC]
7. Rollback racing deferred-write processing: a deferred parent that is later cancelled/
   discarded vs rollback — the deferred path holds the dep until completion; rollback
   of an unpublished alloc while a deferred write is pending needs care (the dep keeps
   the buffer alive).  [INFERRED — to confirm; relevant to §9 crash states.]
8. DIAGNOSTIC/witness: ext2_dep_* take EXT2_SOFTDEP_LOCK; alloc transitions are
   internal with KASSERTs; the code appears to respect locking but a full witness audit
   needs a build/run.  [EXPERIMENT]

Distinguish: safe resource leak (unreachable block freed later / orphan) vs structural
corruption (reachable block freed / bad pointer) vs data exposure (uninitialized data
reachable).  Current rollback targets the first (leaks) and is designed to avoid the
second/third for the alloc paths; it is NOT equivalent to UFS dependency-cycle rollback.

## 5. Dependency coverage inventory (§5) [SRC]

For each metadata operation: deps created? writes sync/async? bypass? (The key fact:
only ext2_balloc indirect allocation creates deps; everything else is dep==NULL plain
write, ordered by program order / synchronous default.)

- Block allocation (indirect new block): deps pdep/ndep created+linked (balloc 276-279);
  new block written sync (or deferred if async class on); parent written after.  Covered.
- Block allocation (extent metadata / data via ext4_ext_get_blocks->ext4_new_blocks):
  uses ext2_alloc_run/ext2_commit_allocated_block; metadata written via ext4_ext_dirty
  -> ext2_dep_write but dep==NULL (no edge) -> plain bwrite/bdwrite.  NOT dependency-
  covered (program order only).
- Block deallocation (ext2_blkfree / ext4_ext_rm_leaf freeing blocks): bitmap update +
  metadata write; no dep created; program order / synchronous default.  Not covered.
- Block reuse: after rollback/free, block returns to bitmap; reuse via allocation; the
  dep ordering for the new use is not tracked as a revoke (see §6).
- Indirect block creation/update: covered (the one dep site).
- Extent tree updates (split/grow/insert/merge): ext4_ext_dirty -> ext2_dep_write NULL
  dep -> plain write; no edge.  Not covered.
- Unwritten extent conversion (be7ed46): zeroes data via plain bwrite (not dep), then
  extent metadata via ext4_ext_dirty (dep==NULL plain write); no edge.  Not covered
  (and no flush — see the BIO_FLUSH audit).
- Truncation/partial-block: ext4_ext_rm_leaf + block free; no dep; program order.
  Not covered.
- Inode allocation/init: ext2_makeinode/ext2_alloc inode; metadata (inode table block,
  bitmap) writes; no dep edges; program order.  Not covered.
- Inode metadata updates (ext2_update): writes inode + bitmap/gd; no dep; program order.
- Inode deletion / orphan: orphan list ops (ext2_orphan.c) and reclaim; no dep edges.
- Link-count changes: inode update; no dep.
- Inode bitmap / group descriptor updates: part of ext2_update/alloc; no dep edges.
- Directory creation / dirent insert/remove / rename / expansion: ext2_lookup/ext2_direntry
  writes via ext2_dep_write DIR class but dep==NULL -> plain write; htree via
  ext2_htree.c dep_write NULL dep -> plain.  Not covered (program order).
- Orphan-list operations: ext2_orphan.c metadata writes; no dep; program order.
- Extended attributes: (if present) metadata writes; no dep edges.
- Superblock / group descriptor / bitmap updates: ext2_alloc.c:753/759 dep_write NULL
  dep -> plain write; sbupdate/cgupdate direct writes.  Not covered.
- Mount/unmount metadata: sync paths; no dep edges.

Conclusion (§5): dependency-edge coverage is limited to the indirect new-block→parent
relationship.  Everything else relies on program order plus the default synchronous
writes (or buffer-cache deferral), NOT on the dependency forest.  This is not
automatically a bug — the synchronous-by-default writes do submit in program order — but
it means the dependency forest does not express most metadata ordering, which matters
for JBD2 readiness (the journal would carry that ordering, or deps must be added).

## 6. Block reuse, deallocation and revoke (§6) [SRC + INFERRED]

Block lifecycle: allocate (bitmap set, accounting) -> MAPPED (referenced) -> PUBLISHED
(metadata write done) -> later freed (bitmap clear, metadata updated) -> reusable.
Current soft updates: on free, the freeing metadata write and the bitmap update are
ordered by program/synchronous writes; there is no journal and no revoke concept.  The
protection against a stale on-disk metadata image referencing a reused block comes from
the soft-updates ordering (metadata that references the block is written/updated before
or such that the old reference is gone before reuse) — but this relies on write ordering
and, per the BIO_FLUSH audit, not on stable-storage persistence guarantees.

For JBD2: revoke records are needed when a freed block could be referenced by an older
journal transaction that could be replayed after reuse.  Conditions requiring revoke:
a block is freed (bitmap clear + metadata update) and then reallocated/reused, and an
older transaction might still contain a metadata block pointing to the old physical
block; without revoke, replay could resurrect the old pointer (or write stale metadata
over the new).  Current soft updates does not have revoke; it relies on ordering so
that the free/reuse metadata is not overtaken by old metadata — which the journal must
preserve via revoke/checkpointing.  Data blocks: data journaling is out of scope
(meta journaling, ordered data), so data block reuse needs the journal to not replay
data over new data; with ordered metadata + data written before metadata commit, the
risk is bounded but revoke for data is generally not needed if data is ordered and the
journal only carries metadata.  [INFERRED — the exact revoke conditions must be pinned
against the JBD2 on-disk format and the chosen ordered-data policy; see Deliverable B.]

## 7. Crash-state summary (§9) [SRC + INFERRED]

Current soft-updates-only (no journal, no flush): on crash, the on-disk state is
whatever metadata writes reached stable storage in program order (subject to device
cache).  The dependency model orders submission for the indirect new-block case; other
metadata relies on program order.  Expected recoverable states: some allocations
unpublished (leak, fsck/fs clears) or metadata behind memory; the strong UFS
"fsck-only-leaks / always-consistent" property is NOT demonstrated here and depends on
complete ordering + persistence (not currently guaranteed — see BIO_FLUSH audit).
With JBD2 (Deliverable B): transactions give atomicity; crash states map to
committed-vs-not, replay idempotent; fsck generally not needed for consistency (only
leaks), pending validation.  Per-scenario tables (alloc/publish, free/reuse, inode
create, dir insert/remove/rename, truncate, unwritten convert, orphan insert/remove,
journal commit/checkpoint/replay/repeated) are the substance of Deliverable B §9 and
the test plan C; this audit records the current (soft-updates-only) expectations and
flags that the strong property is unverified.  [INFERRED; EXPERIMENT to demonstrate]

## 8. Confirmed findings vs unresolved

Confirmed [SRC]: dep_create only in balloc; single link site with ignored return; the
forest is single-parent/depth-8; alloc state machine and terminal PUBLISHED; rollback
frees blocks and reverts accounting; deps satisfied/cancelled on write completion/error.
Unresolved / to-confirm [INFERRED/EXPERIMENT]: safety of program-order fallback when
dep create/link fails; rollback-vs-deferred-write interleavings; witness/diagnostic
correctness; whether the current implementation meets any specific on-disk consistency
guarantee (not demonstrated).  No defects are labeled as bugs without a demonstrated
unsafe path; the ignored link return and sparse coverage are design limitations/robustness
questions, not proven corruption.

---

## Phase A (this work): dependency state machine, ownership, locking, failure paths

Supersedes/expands the earlier §1-§3 with the contract needed for the framework.
Confirmed against current source (HEAD e438dfbb75b plus the Phase B/G commits).

### State machine (per dependency)

```
                 create()                    link(prereq)
   (none) --> PENDING ------------------------> PENDING(prereq set)
                 |  ^                            |
      cancel()   |  | satisfy()                   | cancel()/satisfy() of prereq
                 v  v                            v
             CANCELLED  SATISFIED   (terminal; refcount->free via ext2_dep_rele)
```
- PENDING: dep created, not yet written/satisfied; may be linked to a prereq.
- SATISFIED: the dep's buffer reached the disk (bwrite done / deferred completion); dep_bp
  cleared; terminal; freed when refcount drops.
- CANCELLED: write failed or discarded; dep_bp cleared; terminal; freed on refcount 0.
- Terminal states reject further satisfy/cancel (KASSERT in satisfy/cancel).
- `ext2_dep_free` only frees SATISFIED/CANCELLED (terminal) and asserts refcount handling.

### Ownership / lifetime
- The dependency is owned by the buffer it guards (EXT2_BP_DEP(bp) in b_fsprivate1) and
  by the mount's sd_all list while PENDING.  The buffer owns it via the attachment;
  the mount list keeps it findable until terminal.  refcount tracks extra references
  (e.g. the prereq reference from a dependent).  Release: ext2_dep_rele (refcount--,
  free at 0) after unlink/satisfy/cancel.  The buffer must not outlive its dep's
  expectation: satisfy/cancel clear dep_bp before releasing, so a freed buffer is not
  referenced by a live dep.  [Confirmed: satisfy/cancel clear dep_bp then unlink/rele.]

### Locking / concurrency
- All create-insert, link, unlink, satisfy, cancel, rele/free take EXT2_SOFTDEP_LOCK(sd)
  (an mtx, ext2_softdep.h:238).  ext2_dep_ref_locked is internal (called under the lock).
- The single link caller (ext2_balloc.c) runs under EXT2_LOCK(ump) for the allocation
  but the dep link itself takes sd_lock; lock order is ump then sd (or sd alone in the
  helper) — verify no inverse ordering elsewhere; the helpers take only sd_lock.  [Confirmed
  for the helpers; the balloc call site holds EXT2_LOCK(ump) across the create/link,
  so the effective order is ump->sd; no path takes sd then ump in the dep code.]
- Fault-injection checks (added) run before taking sd_lock and touch no shared state.

### Failure paths (every dep create/link/satisfy/cancel/discard)
- create: returns NULL on NULL ip/bp, sd==NULL, buffer already has a dep, or
  sd_shutting_down; (fault-injected) on CREATE_FAIL.  Caller must handle NULL.
- link: ELOOP (self/cycle/depth), EINVAL (dep has prereq / prereq has dependent),
  0 if prereq not PENDING (no link); (fault-injected) LINK_FAIL -> EIO.  Caller must
  check the return (Phase B fix does in the balloc indirect path).
- satisfy/bwrite: on bwrite error the dep is cancelled internally (subr.c).
- discard: clears the buffer dep and cancels without writing (rollback path).
- No path silently ignores a create-NULL or link-nonzero in the fixed balloc indirect
  path; other ext2_dep_write/defer callers operate on dep==NULL buffers (plain write)
  so their "failure" is the underlying bwrite/bdwrite, not a dep error.

## Phase D (this work): allocation/publication/rollback invariants

Confirmed: the allocation state machine (ALLOCATED->MAPPED->PUBLISHED terminal,
ROLLED_BACK from ALLOCATED/MAPPED) is used consistently in the balloc run path
(ext2_balloc.c ~341-383) and the extent paths (ext2_extents.c ~1406-1407, ~2355-2368),
with ext2_rollback_allocation KASSERTing non-terminal state (ext2_alloc.c:452).  The
balloc indirect single-block path (ext2_balloc.c ~233-320) uses the scalar
ext2_rollback_unpublished (no ctx state machine) and must only be called before the
parent is published; its failure sites (nbp write failure ~291, parent write failure
~310, and the new dep-failure path) all roll back before writing the parent pointer,
so the block is unpublished at rollback.  The extents realloc path deliberately does
not commit i_blocks (it's a relocation, not new allocation) and rolls back on
realloc_extent failure.  Conclusion: rollback cannot free a PUBLISHED block (PUBLISHED
is terminal and rollback is from ALLOCATED/MAPPED), and unpublished allocations are
rolled back on the failure paths.  [Confirmed for the paths reviewed; a full
interleaving/crash audit needs phо runs — see Phase G / tests doc.]

---

## Phase C (this work): metadata coverage matrix

Legend: Enforcement = DEP (dependency edge), OP (operation/program ordering),
SYNC (synchronous-by-default write completes before the next step in the same op),
GROUP (grouped/deferred publication), NONE-documented (outside framework / no ordering
needed because independent).  "Current" = as committed before this phase's additions.

The single dependency edge in the tree is indirect new-block (ndep) -> parent metadata
(pdep) in ext2_balloc.c.  Everything else is enforced by OP/SYNC/GROUP, not by a dep
edge.  The framework does not mechanically add edges; where several related updates
must become visible together, operation grouping / deferred publication is preferred.

| Metadata class / operation | Metadata objects | Prerequisite | Publication point | Current enforcement | Failure behavior | Required action |
|---|---|---|---|---|---|---|
| Indirect block new (single, ext2_alloc path) | new indirect block + parent indirect | new block on disk before parent names it | parent pointer write | DEP (ndep->pdep) [THE one edge] + SYNC | Phase B fix: create/link fail -> rollback + EIO, no parent publish | keep DEP; fix done |
| Indirect block run (ext2_alloc_run path) | parent indirect + data | data/metadata order | parent write | OP/SYNC (no dep edge; deferred via bdwrite if async) | rollback unpublished on write failure | document; consider DEP/group if relaxed writes |
| Extent tree split/grow/insert/merge | extent metadata blocks (leaf/index/root) | child metadata before parent index; inode root last | ext4_ext_dirty write | OP (ext4_ext_dirty plain write; program order) | rollback unpublished allocation on failure (state machine) | document; grouping for multi-block atomicity |
| Unwritten extent conversion | zeroed data blocks + extent record | zeroed data before extent marked written | extent record (ext4_ext_dirty) | OP (zero loop then ext4_ext_dirty) in memory; NO flush (persistence gap, Phase F) | allocation rollback on failure; zero failure leaves unwritten | document ordering; persistence barrier is Phase F / journal |
| Inode allocation/init | inode block, inode bitmap, group desc | inode table block before inode pointer | inode update | OP/SYNC | rollback unpublished | document |
| Inode metadata update (ext2_update) | inode + bitmap/gd | — | ext2_update write | OP/SYNC | error propagates | document |
| Inode delete / orphan | inode, bitmap, orphan list | orphan chain consistency | orphan/inode writes | OP | orphan cleanup | document |
| Directory entry insert/remove/rename | directory block (+ inode/bitmap as needed) | dir block before entry; inode init before name | dirent write | OP/SYNC (htree via ext2_dep_write but dep==NULL plain) | rollback/orphan | document; grouping for multi-block |
| Directory expansion/htree | htree nodes/index | node before parent index | ext2_htree write | OP (dep==NULL plain) | rollback | document; grouping |
| Truncation / block free | extent/indirect, bitmap, block free | extent shortened before block free | extent/bitmap writes | OP | rollback unpublished | document; reuse/revoke is journal concern |
| Orphan list add/remove | orphan list head/inode | list consistency | orphan writes | OP (ext2_orphan.c) | orphan recovery | document |
| Superblock / group descriptor / bitmap | sb, gd, bitmaps | consistency with inodes | sbupdate/cgupdate writes | OP/SYNC (dep==NULL plain) | error | document |
| Mount/unmount metadata | sb/state | — | sync paths | OP/SYNC | — | document |

Gaps / rationale:
- The framework's explicit DEP coverage is the indirect new-block case only.  Other
  classes rely on OP/SYNC/GROUP.  This is acceptable for the default synchronous path
  (operations submit in order) but means those classes are NOT enforced by the dependency
  forest and, per the persistence audit, are not guaranteed for stable-storage ordering.
- No mechanical edges were added.  If future relaxed/deferred writes make a class need an
  explicit edge, the smallest case is a genuine multi-write ordering the forest can express
  (e.g., a metadata block before the inode/root that names it) — to be decided with
  measured need, not speculation.  Operation grouping / deferred publication is preferred
  where several updates must be atomic together.

---

## Phase E (this work): a clean metadata-write coordination boundary (no journal)

Goal (per assignment): reduce unexplained direct metadata writes and make metadata
updates consistently visible to the coordination layer, without JBD2/transactions.
Do not introduce journal objects/records/replay.

Observation: the closest existing choke point is the dep-aware write pair
- `ext2_dep_write(bp, class)` / `ext2_dep_bwrite(bp)` / `ext2_dep_defer(bp, class)`
  (ext2_softdep_subr.c) — these already do: (a) dependency handling (drive prereqs /
  defer / satisfy-cancel), (b) submission (bwrite/bdwrite/bawrite), and they report
  completion/error via the return value and the dep lifecycle.  But they only act when
  the buffer has a dependency (EXT2_BP_DEP != NULL); otherwise they degrade to plain
  bwrite/bdwrite, and the many metadata callers call them with dep==NULL buffers.

Proposed boundary (documented; minimal code change this phase):
- A metadata write goes through one conceptual path:
    1. prepare buffer (content initialized, B_INVALONERR as appropriate),
    2. attach/establish required dependency(s) (or record that operation ordering
       suffices),
    3. submit via the coordination entry (dep-aware write/defer),
    4. completion/error via the dep lifecycle (satisfy/cancel) and the return value,
    5. any required persistence (Phase F / future journal) as a separate explicit step.
- The existing `ext2_dep_write`/`ext2_dep_bwrite`/`ext2_dep_defer` already implement
  steps 2-4 for dep'd buffers; the gap is that callers with dep==NULL bypass the
  coordination semantics.  The smallest coherent step is to route metadata writes that
  have a required ordering through the dep-aware path (create the dep or use operation
  grouping), rather than introducing a parallel framework.
- No generic storage framework, no JBD2 objects.  Future journaling can hook at step
  3/4 (submission/completion) and add a transaction/commit layer without changing
  allocation/dependency ownership (see journal-integration.md).

This phase therefore: documents the boundary and the current mapping (ext2_dep_write/
bwrite/defer are the coordination entry; dep==NULL callers are the gap to route or
document), and makes no broad refactor.  Any future helper is a thin wrapper over the
existing dep-aware writes, preserving allocation/dependency ownership.

---

## Phase F (this work): BIO_FLUSH and persistence semantics (ordering vs completion vs durability)

Revisited per assignment; keeps the three distinctions explicit.

- In-memory dependency tracking: the dep graph (PENDING/SATISFIED/CANCELLED) — tracks
  intended write order among metadata buffers.
- Allocation/publication state: ALLOCATED/MAPPED/PUBLISHED/ROLLED_BACK — tracks whether
  a block is named by completed on-disk metadata.
- I/O submission/completion ordering: ext2_dep_drive/bwrite_depth submit prereqs before
  the dependent; ext2_dep_satisfy on bwrite return = I/O completion, NOT durability.
- Stable-storage persistence: requires a flush/FUA that the current ext2fs does not
  issue (see the BIO_FLUSH audit: no BIO_FLUSH/FUA in ext2fs; bwrite completion !=
  stable storage; BIO_ORDERED is not a flush).

Explicit statements:
- BIO_ORDERED is not a substitute for a cache flush.  Synchronous completion does not
  prove stable-storage persistence.  No arbitrary flushes added per operation here.
- Do not claim durability the device/stack can't provide; do not silently downgrade a
  required persistence guarantee after an error (fail/abort/read-only instead).
- Which Soft Updates operations need ORDERING (satisfiable by deps/completion) vs which
  FUTURE persistence requirements need a common flush/FUA interface: ordering is
  satisfied today by the dep graph + synchronous default; the unwritten-extent
  zero-before-metadata and any journal commit/checkpoint barriers need persistence that
  is currently absent (documented in the BIO_FLUSH audit).
- Unresolved (marked, not guessed): the exact buffer->GEOM BIO_FLUSH insertion point and
  BIO_ORDERED/flush serialization in the base revision — sys/kern/bio.c is absent from
  this partial checkout; verify against a full FreeBSD tree.  Whether specific devices
  honor FLUSH, and unsupported-flush policy (EOPNOTSUPP -> fail/require recovery), are
  device/hardware dependent and are validation items, not code changes here.

---

## Phase G (this work): tests / fault injection

Added tooling (committed 19139253bfe) to test the Phase B error path without relying on
real allocation failure:
- ext2_dep_fault_point/enabled (extern, defined in ext2_softdep.c, off by default):
  1 -> next ext2_dep_create() returns NULL; 2 -> next ext2_dep_link() returns EIO.
- EXT2_CRASH points EXT2_CRASH_BEFORE_DEP_LINK (19) and EXT2_CRASH_AFTER_DEP_ROLLBACK
  (20) in the balloc indirect path, for interruption tests under a snapshot.

Test cases (to run on phо/FreeBSD with DIAGNOSTIC+WITNESS; NOT executed here):
1. Fault point 1 (create fails): indirect allocation returns EIO, new block rolled back
   (bitmap/accounting consistent), no parent published, no leaked dependency/buffer.
2. Fault point 2 (link fails): same rollback + EIO returned; no parent published.
3. Crash BEFORE_DEP_LINK / AFTER_DEP_ROLLBACK under snapshot: verify consistent on-disk
   state (no published parent naming an unwritten/unreachable block; block either
   allocated-and-unreferenced and reclaimed, or cleanly rolled back).
4. Normal indirect allocation still succeeds and the dep is created/linked/satisfied
   (regression: the fix must not break the happy path or the deferred path).
5. Deferred (async class) path still defers/satisfies correctly with the new checks.
6. DIAGNOSTIC/WITNESS: no lock-order/deadlock in the new failure path (takes sd_lock
   only in the helpers; the fault check is before the lock).

Distinguish: process kill / clean unmount / VM reset are not power-loss; the EXT2_CRASH
snapshot approach emulates loss of completed writes; real power-loss with volatile cache
is a separate [HW] item.  A pass on these does not by itself prove stable-storage
durability (Phase F).

Known limitations after this phase: the fix covers the indirect single-block path's
dep create/link; other metadata classes remain OP/SYNC-enforced (Phase C matrix) with no
dep edges and no flush (persistence gap documented, not fixed here — intentionally out
of scope for the Soft-Updates-completion phase and for the future journal phase).

---

