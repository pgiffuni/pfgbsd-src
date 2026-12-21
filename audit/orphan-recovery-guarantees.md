ext2fs orphan recovery: intended guarantees and current gaps
============================================================

This document states the intended safety/progress/crash-consistency
guarantees for orphan recovery, distinguishes what the current
implementation provides from what would need more work, and does NOT
change code.  It builds on audit/orphan-lifecycle.md.

Safety guarantees
-----------------
S1. Never truncate or free an inode that still has legitimate live
    references.
    Current: ext2_orphan_release is only reached with nlink==0, and
    the drain skips entries with v_usecount>1 ("still open, leaving it
    listed").  ext2_orphan_maybe_add only adds when nlink==0 and
    v_usecount>0 (open).  Truncate happens in release, after the drain
    confirmed the drain's own reference is the only one (v_usecount==1
    in the drain) or in inactive/reclaim where the vnode is being
    destroyed.  Partial: the reclaim-time last-chance release runs when
    reclaim discards the in-core vnode; if any reference somehow
    remained, that would be unsafe, but reclaim implies no references
    (vgonel).  Assessed: satisfied for the paths reviewed, with the
    caveat that reclaim-time release assumes "reclaim == no references".

S2. Never remove an orphan-list entry before the required cleanup is
    safely completed.
    Current: release orders truncate -> empty slot write -> detach ->
    dtime clear -> vfree; detach precedes dtime clear; slot precedes
    vfree.  The entry is detached only after the inode is emptied and
    written.  Partial: if vfree (step 7) fails after detach (step 5),
    the entry is removed but the NUMBER is not freed — that is the
    "detached but not freed" window (see gaps); the list entry is gone
    but the allocation is not, recovered by reclaim/flush, not the
    drain.  So "never remove before cleanup" holds for the list entry
    but the number-free can lag detachment.

S3. Never lose the remaining orphan chain because one entry cannot
    currently be processed.
    Current: the drain stops on a failing/unreadable entry but LEAVES
    the chain in place (does not clear the head); the next mount
    resumes from the current head.  A busy entry is SKIPPED and the
    walk CONTINUES (not a stop).  So one bad entry does not lose the
    chain.  Satisfied (with the caveat that a release failure stops
    the walk rather than skipping, but the chain is preserved).

S4. Do not follow invalid, cyclic, or corrupt chain metadata
    indefinitely.
    Current: ext2_orphan_valid bounds numbers to the inode table;
    self-link (next==ino) and invalid successor stop the walk; the
    walk is bounded by EXT2_ORPHAN_WALK_MAX / inode count.  ext2_orphan_
    unlink also bounds and stops on invalid cur/successor.  Satisfied.

Progress guarantees
-------------------
P1. Recoverable orphans should eventually be cleaned up.
    Current: next mount (ext2_orphan_recovery) and next unmount drain
    retry from the current head; entries reclaimed when reachable and
    not busy.  Partial: an inode detached but not freed (S2 window)
    and not reachable by the drain may rely on reclaim/flush; if
    nothing recycles it, the number could persist (gap G1).

P2. Busy entries may be deferred without being treated as corruption.
    Current: EBUSY and "still open" are explicit skips/stops with
    messages, not labeled corruption.  EBUSY from VGET stops the drain;
    v_usecount>1 skips and continues.  Neither is treated as a
    filesystem error.  Satisfied for classification.

    P3. Deferral must not become permanent accidental abandonment.
        Current: deferred entries remain on the list and are retried next
        mount/umount.  The known risks are the detached-not-freed window
        (off the list; stranded NUMBER, data freed -- G1) and the reclaim
        last-chance failure path (drops the in-core vnode but does not
        free the number; on-disk allocation persists unless G1 window --
        G2).  Partial: deferral is resumable while the entry remains
        listed; the G1/G2 windows are the exceptions.

P4. A later lifecycle event or recovery attempt must be able to resume
    cleanup.
    Current: next mount/umount drains from the current head; inactive
    retries a part-way failed release; reclaim last-chance releases.
    Satisfied for listed entries.

Crash-consistency guarantees
---------------------------
C1. A crash during recovery leaves a valid state recoverable again.
    Current: add writes inode then head; release writes emptied slot,
    detaches, clears dtime, then frees the number.  Each ordering is
    chosen so a crash leaves either (a) an allocated, listed-but-empty
    inode (reclaimed next time without double-free) or (b) an
    allocated, detached inode whose number is freed if reclaim/last-
    chance sees a vnode for it -- otherwise it can persist as a stranded
    number (G1, data already freed).  The risky window is
    detached-but-not-freed with no vnode (G1).

C2. Metadata ordering must not leave an inode simultaneously lost from
    the orphan list and left with resources requiring cleanup.
    Current: the slot is emptied and written BEFORE detach and before
    vfree, so when the entry leaves the list the inode is already
    zeroed and its blocks already freed (or the release aborts before
    detach, leaving it listed).  The detached-not-freed window has the
    resources already freed (blocks truncated, slot zeroed) but the
    NUMBER not yet returned — that is not "resources requiring
    cleanup" (they are freed), it is just an unallocated-number
    accounting lag that reclaim/flush resolves.  Assessed: satisfied
    in the sense that no inode is left with live resources needing
    cleanup while unlisted; the number may be temporarily not-free.

Explicit: current vs. requires-work
----------------------------------
Provided by current implementation:
  - list add/remove with inode-first and detach-before-dtime ordering
    (crash-consistent for the listed state).
  - drain continues past busy/open entries (progress).
  - stop-and-preserve-chain on failure/invalid metadata (no loss).
  - inactive retry and reclaim last-chance for part-way releases.
  - mount/umount resumable from the current head.

Requires additional work / not guaranteed today:
  - the detached-but-not-freed window (G1): no dedicated sweep; relies
    on reclaim/flush; the stranded item is the inode NUMBER (data
    already freed), a potential space leak.
  - reclaim-time last-chance release failure (G2): reclaim drops the
    in-core vnode but does NOT free the number; the on-disk allocation
    persists (recoverable unless it reached the G1 zeroed-detached
    state).  The "will be lost" message is imprecise; not an
    allocation loss by reclaim itself.
  - release failure stops the walk (does not skip) — acceptable but not
    "continue past a failed entry".
  - add onto an invalid head leaves the inode unlisted (space cost).

Identified gaps (for the prioritized plan; not fixed here, and not
all established as defects -- G1/G2 need the focused review the
reviewer requested):
  G1. Detached-but-not-freed window (release after detach/dt-clear,
      before vfree completes, or vnode discarded before vfree): by the
      time the inode is detached, its file DATA and on-disk inode slot
      have already been cleared (blocks truncated, dinode zeroed,
      i_mode 0 / dtime 0), but the INODE BITMAP BIT REMAINS SET -- the
      number is not yet freed.  The inode is off the orphan list and
      zero-mode, so a later ext2_vget returns ESTALE and the drain will
      not see it (off the list).  Residual risk: a STRANDED ALLOCATED
      NUMBER (space leak), NOT unrecoverable live data -- the data and
      slot are already gone.  This is the case the detailed
      audit/orphan-g1g2-review.md analyzes stage by stage, including
      vnode lifetime and reachability.  Recovering the number needs a
      bitmap sweep or a reclaim of an obtainable vnode; a normal vget
      alone returns ESTALE.  Severity/justification for any sweep is a
      separate judgment.
  G2. ext2_reclaim last-chance failure path: when the last-chance
      ext2_orphan_release fails, reclaim drops the in-core vnode (does
      NOT call ext2_vfree and does not free the number), so the on-disk
      allocation persists.  Distinguish by detachment:
        - pre-detach failure (truncate non-ENXIO, slot write, unlink
          non-ENOENT): the inode is STILL LISTED, so the next mount
          drain reclaims it -- recoverable on a later mount.
        - post-detach failure (dtime write, or vfree after detach):
          the inode is zeroed and off the list with the number still
          allocated -- the G1 stranded-allocation case above.
      "inode number will be lost" is therefore imprecise: reclaim does
      not free the number, and pre-detach failures remain recoverable;
      only the post-detach zeroed-detached state is stranded.  Which
      specific errors reach the path and the resulting on-disk state
      are itemized in audit/orphan-g1g2-review.md.
  G3. A release failure (as opposed to a busy/open skip) stops the drain
      walk rather than skipping the entry and continuing.  Preserving
      the chain is prioritized over one-pass progress; continuing past a
      failed release is not automatically safe if the failure affects a
      predecessor or the splice.  This is a deliberate choice, not
      necessarily a defect -- flagging for the plan, not fixing.

  Unmount guarantee (narrow): unmount's drain-before-flush
  (ext2_unmount -> ext2_orphan_drain before ext2_flushfiles/vflush)
  recovers LISTED, pre-detach entries while their vnodes remain
  available to the drain.  It does NOT close the post-detach G1 window
  for an unreferenced inode (off the list, and with no vnode for
  vflush to act on), and it is not implied to cover a crash in that
  window.  See audit/orphan-g1g2-review.md for the unmount-vs-crash
  split.

  Recovery-on-demand qualification: ext2_vget(n) -> vgone(n) -> reclaim
  last-chance can free a stranded G1 number if that number is looked up
  (the vget returns ESTALE but the reclaim last-chance runs release and
  vfree).  There is NO general mechanism to discover unreferenced
  stranded inodes (the drain only walks the list; vflush only acts on
  existing vnodes), so such a number persists as a stranded allocation
  unless something vget's it or a future sweep runs.

None of these are classified as bugs requiring a fix by this document;
they are stated as current gaps/limits against the guarantees.
