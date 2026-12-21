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
    mount/umount.  The known risk is the detached-not-freed window
    (off the list) and the reclaim "will be lost" path (frees the
    in-core inode and loses the number if release fails there).  Partial:
    deferral is resumable while the entry remains listed; the detached
    window and reclaim-loss path are the exceptions (gaps G1/G2).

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
    allocated, detached inode whose number is freed by reclaim/flush.
    The risky window is detached-but-not-freed with no vnode (G1).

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
    on reclaim/flush.
  - reclaim-time "inode number will be lost" when release fails there
    (G2): reported, not recovered; the allocation is lost.
  - release failure stops the walk (does not skip) — acceptable but not
    "continue past a failed entry".
  - add onto an invalid head leaves the inode unlisted (space cost).

Identified gaps (for the prioritized plan; not fixed here):
  G1. Detached-but-not-freed inode with no remaining vnode: no sweep
      frees its number; relies on reclaim/flush.  If neither sees it,
      the number leaks (inode already freed/zeroed though).
  G2. ext2_reclaim last-chance failure path frees the in-core inode and
      loses the number ("will be lost") rather than retaining.
  G3. A release failure stops the drain walk instead of skipping the
      entry and continuing; chain preserved but progress halts for the
      mount.

None of these are classified as bugs requiring a fix by this document;
they are stated as current gaps/limits against the guarantees.
