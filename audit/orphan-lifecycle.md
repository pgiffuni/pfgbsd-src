ext2fs orphan management: source-level lifecycle and state-transition audit
============================================================================

Scope
-----
This document traces the intended orphan lifecycle in the current
ext2-softupdates branch (HEAD f4aa8c8b0ef) at the source level.  It is
an audit: it does NOT change production code.  Conclusions are based on
FreeBSD vnode/VFS semantics and the existing FreeBSD ext2fs
architecture, not on Linux.

All references are to the current branch.  Note that several
instrumentation commits were rewritten by `git rebase main`; the current
equivalents of the originally cited SHAs are:

  cited                        current equivalent
  --------------------------  -------------------------------------
  ed9b5f7b3a5  (drain summary) 55dca95cd67
  a1ad2e0dcdd  (release head)  3663dbf1fa7
  c1bb96cd289  (per-entry)     4c62a07130c   (runtime sysctl version;
                                          ce73313b624 was the amend)
  842450a61c0  (parser)        842450a61c0    (still an ancestor)
  ac895bf8e78  (report)        ac895bf8e78    (still an ancestor)

The three diagnostic commits are present in the tree (they are
instrumentation for the audit; section 8 covers eventual removal).

Writers/modifiers of the orphan-list state
-----------------------------------------
The on-disk orphan list is (superblock `e3fs_last_orphan` head) + (each
inode's `i_dtime` successor).  Exactly two writers of the head:

  1. ext2_orphan_add()        -- ext2_orphan.c:196
         head = new inode (ip->i_number); inode i_dtime = old head.
  2. ext2_orphan_unlink()     -- ext2_orphan.c:296 (head case) and the
         splice loop (a predecessor's i_dtime is rewritten to `next`).
         head = next when the detached inode was the head.

`i_dtime` is written as the orphan successor in ext2_orphan_add()
(line ~193) and as the splice target in ext2_orphan_unlink() (the
predecessor's i_dtime = next), and is cleared to 0 in
ext2_orphan_release() after detach (line ~612).  No other path writes
i_dtime as an orphan successor.

State represented by the list
----------------------------
An inode on the orphan list is, by invariant:
  - allocated (bitmap bit set),
  - i_nlink == 0 (it has lost its last name),
  - possibly still open / referenced (v_usecount > 0) — an unlinked-but-
    still-open file is added while it is still open (see
    ext2_orphan_maybe_add callers),
  - i_dtime == successor (0 for the tail).

Transition 1: adding an inode to the orphan list
------------------------------------------------
Trigger: ext2_orphan_maybe_add(ip), called from ext2_vnops.c:
  - ext2_unlink / ext2_dirremove after ip->i_nlink-- (vnops ~693),
  - ext2_dec_nlink (vnops ~758), reached from rename/unlink paths.
maybe_add (orphan.c:251) returns early if nlink != 0, no vnode, or
v_usecount == 0 (not open).  Otherwise calls ext2_orphan_add.

ext2_orphan_add (orphan.c:186):
  - no-op if read-only or nlink > 0.
  - reads current head (prev); if prev == this inode, already listed.
  - if prev != 0 and prev is not a valid inode number, returns EINVAL
    and does NOT publish (leaves the inode allocated, unlisted: costs
    space, not correctness).
  - sets ip->i_dtime = prev, head = ip->i_number under EXT2_LOCK.
  - writes the inode FIRST (ext2_update wait=1), then the superblock
    head (ext2_sbupdate wait=1).  Comment: inode-first order means an
    interruption leaves an allocated, orphaned-but-not-listed inode
    (fsck reclaims), rather than a head pointing at an unflushed link.

Crash window: after head/i_dtime are set in memory but before the
inode write, the change is not on disk (no orphan entry, inode still
allocated with nlink==0 — fsck/reclaim handles).  After the inode write
but before the head write, an inode may be on disk as nlink==0 allocated
but not listed — still recoverable (fsck or next add/reclaim).  The
chosen order avoids a head-to-unflushed-inode.

Protection/live refs during add: the inode is being detached from its
name (nlink 0) but may still be open (maybe_add requires v_usecount>0).
It is NOT truncated at add time — only recorded.  Safe to remove from
the list only after its blocks are freed (see release).

Transition 2: removing an inode from the orphan list
----------------------------------------------------
Done by ext2_orphan_release() (orphan.c:489), which:
  1. ext2_truncate(vp, 0, ...) — frees blocks, zeroes the file.
     ENXIO tolerated (reclaim-after-vgonel: dead bufobj; logs
     "blocks will leak"); other errors abort (release failed).
  2. ext2_extattr_free(ip) (ENXIO logged, continues).
  3. recovers mode if 0 (VTTOIF(v_type)) so directory accounting is
     right on a retry; sets i_mode=0, IN_CHANGE|IN_UPDATE.
  4. ext2_update(vp,1) — write the emptied inode BEFORE detaching
     (so the number is not reused while the slot still describes freed
     blocks).  Error -> release failed (stage 2).
  5. ext2_orphan_unlink(ip, next) — detach from the chain (splice or
     head update).  ENOENT tolerated (not on list).  Other error ->
     release failed (stage 3); the inode is left listed-but-empty.
  6. ip->i_dtime = 0; ext2_update(vp,1) (stage 4).
  7. ext2_vfree(vp, ip->i_number, mode) — free the number; ENOENT
     tolerated (already free via a stale successor).  Other error ->
     release failed (stage 5); number still allocated.
  8. sets IN_ORPHAN_RELEASED (in-core only) — signals "release
     completed" so ext2_inactive/reclaim do not retry/recycle it.

Ordering rationale (from comments): the emptied slot (step 4) reaches
disk before the number is freed (step 7), so a crash cannot hand the
number to a new inode while the old slot still names freed blocks.
Detach (step 5) before clearing i_dtime (step 6), so a crash cannot
leave a head pointing at an inode whose successor just became 0 and
strand the rest.

A deferred/failed release leaves the inode: allocated, nlink 0,
possibly i_mode==0 with IN_ORPHAN_RELEASED clear, still listed (or
emptied-but-listed if the failure was after step 4).  It is NOT freed.

Transition 3: mount-time traversal and recovery
-----------------------------------------------
ext2_orphan_recovery (orphan.c:840), called from ext2_mountfs
(vfsops ~962) after softdep_mount and before the fs is visible:
  - reads head; if 0, nothing to do.
  - if read-only: prints "orphan list not empty; nothing reclaimed,
    mounted read-only" and returns (does not drain).
  - else ext2_orphan_drain(ump, "recovery").
The drain (orphan.c:653) walks from the head, bounded by
EXT2_ORPHAN_WALK_MAX (and inode count), and for each entry:
  - validates the number; stops on out-of-range/self-link/invalid
    successor (prints and stops).
  - VFS_VGET(ino, LK_EXCLUSIVE|LK_NOWAIT): EBUSY or other error ->
    stops ("busy"/"unreadable").  Does not treat EBUSY as corruption.
  - reads next = i_dtime; checks self-link / invalid successor -> stop.
  - if v_usecount > 1 (still open beyond the drain's own reference):
    leaves it listed, moves to next, continues (does NOT block the
    walk on a busy inode — this is the "can a retained orphan block
    progress?" answer: the walk continues past it).
  - else ext2_orphan_release(ip); on error, stops (failed=1) and
    leaves the chain in place.
  - on a full walk to ino==0, returns silently (no summary printed);
    on an early stop, prints "stopped after N, head H" and leaves the
    chain in place (does not clear it).
After the walk, ext2_mountfs marks the fs clean only if the drain
succeeded far enough / wasvalid logic in the caller governs; the drain
itself does not clear the head.

Recovery after interruption: a partial drain leaves the remaining list
intact (the head was only advanced by successful head releases).  The
next mount calls ext2_orphan_recovery again and resumes from the
current head.  Deferred (busy/open) entries remain listed and are
retried next mount.  This is the "later opportunity to retry" mechanism:
the next mount, and the next unmount drain.

Transition 4: vnode acquisition through VFS_VGET
-----------------------------------------------
VFS_VGET(mp, ino, LK_EXCLUSIVE|LK_NOWAIT, &vp) in the drain.  A hash
resident vnode is returned; a miss loads the dinode via ext2_vget.  If
the dinode is zero-mode (freed/released slot), ext2_vget returns
ESTALE (the inode number is not a valid live inode) — the drain stops
("unreadable (70)").  LK_NOWAIT avoids blocking on a vnode the
caller/thread may already hold (cycle or re-entry); EBUSY is a stop,
not corruption.

Transition 5: truncation and block release
-----------------------------------------
ext2_orphan_release step 1 truncates to 0.  Truncation frees blocks
and updates the inode/bitmaps.  In the reclaim context (vgonel after
vinvalbuf), the file vnode's bufobj is dead, so truncate breads fail
ENXIO; the code tolerates that specific ENXIO (logs "blocks will
leak") and continues with the device-vnode steps (slot, detach,
vfree), recovering the inode number at the cost of leaked block bits
(which stay consistent and fsck-reclaimable).  Other truncate errors
abort the release.

Transition 6: vnode inactive and reclaim interactions
-----------------------------------------------------
ext2_inactive (inode.c ~630): if nlink <= 0:
  - if IN_ORPHAN_UNLINK set, clear and return (avoid recursion while
    the unlink walk holds it).
  - if i_mode != 0 OR IN_ORPHAN_RELEASED clear: retry
    ext2_orphan_release(ip); on error print and RETAIN the vnode
    (do not recycle).  This is the retry mechanism for a part-way
    failed release (zero-mode inode from an earlier attempt).
  - if nlink<=0 and (mode==0 and IN_ORPHAN_RELEASED set): fall through
    to normal recycling (the release completed; the inode number is
    free, slot zeroed).
ext2_reclaim (inode.c ~700): last-chance release for a zero-link inode
with IN_ORPHAN_RELEASED clear and not IN_ORPHAN_UNLINK and bitmap bit
set: calls ext2_orphan_release (live mode included).  If that fails,
prints "inode number will be lost" and frees the in-core inode (the
allocation is lost but reported).  Guards: already-released, unlink in
progress, bitmap already clear (would panic in vfree), nonzero links.

Interaction: reclaim discards the in-core inode; if release had not
completed, the on-disk inode may remain allocated and orphaned, and the
number is only recovered if the reclaim-time release succeeded.  The
drain-before-flush ordering at unmount (below) exists to retry these
while vnodes are still hash-resident.

Transition 7: handling of busy or referenced vnodes
---------------------------------------------------
- A busy vnode (EBUSY from VGET under LK_NOWAIT) stops the drain; the
  inode stays listed; the next mount/unmount retries.
- A vnode with v_usecount>1 (still open) is skipped by the drain
  ("still open, leaving it listed") but the walk CONTINUES with the
  next entry — a deferred entry does not block progress through the
  rest of the list.
- In ext2_inactive, a part-way failed release retains the vnode for
  retry rather than recycling.

Transition 8: recovery after an interrupted cleanup
---------------------------------------------------
A crash mid-release leaves a state defined by the ordering:
  - after step 4 (slot emptied, before detach/vfree): inode listed,
    emptied, mode 0, nlink 0, number still allocated.  Next mount
    drain reclaims it: truncate (no-op), detach, vfree — safe, frees
    once.  The IN_ORPHAN_RELEASED clear means inactive/reclaim will
    retry rather than recycle.
  - after detach (step 5/6) but before vfree (step 7) completes, or if
    the vnode is discarded before vfree: on-disk slot is zeroed (mode
    0, dtime 0) and the inode is OFF the list, while its number is
    still allocated in the bitmap.  This is the G1 window: the number
    is stranded (allocated but unreachable -- a later ext2_vget gets
    ESTALE on the zero-mode slot, and the drain will not see it because
    it is off the list).  The file DATA is already freed (blocks
    truncated, slot zeroed) in this window; only the inode NUMBER is
    stranded (space leak), not unrecoverable data.  Recovering it needs
    a bitmap sweep or a reclaim of a vnode obtainable for that number
    -- which a normal vget cannot provide (ESTALE).  This is why the
    review distinguishes "stranded number" from "unrecoverable data".
    (Mitigations currently: reclaim last-chance if a vnode exists, and
    unmount drain-before-flush; neither sweeps off-list zeroed slots.)
  - add before inode write: not listed, allocated nlink 0 (fsck).
  - add after inode write before head write: allocated nlink 0 not
    listed (fsck).

Transition 9: unmount and subsequent remount
-------------------------------------------
ext2_unmount (vfsops ~1040): if not read-only, calls
ext2_orphan_drain(ump, "unmount") BEFORE ext2_flushfiles()/vflush,
so retained vnodes are still hash-resident and obtainable (the
comment explains vflush would vgonel them and destroy a retained
zero-mode vnode, after which the drain could only stop at it with
ESTALE).  Then flushfiles (revokes remaining), then cgupdate and
mark clean if wasvalid.  A later remount calls ext2_orphan_recovery
again and resumes from the current head.

Deferred cleanup: does a busy orphan remain linked and recoverable?
-------------------------------------------------------------------
Yes: a busy/open inode is left listed (drain skips it and continues;
inactive retains it; reclaim last-chance if it comes up).  It is
recovered on the next mount/umount drain.  There is no retry queue or
background worker — deferral = "remain on disk, retry next mount".
Whether a retained orphan can block progress: the drain does NOT block
on a skipped busy/open entry (it continues), but a failed RELEASE of an
entry (not a busy skip) stops the walk.  So "busy" does not block
progress; "release failure" stops the walk (and the chain stays).

Known gaps / risks observed in the code (for the guarantees doc):
  - Detached-but-not-freed window (release step 5->7) with no vnode:
    relies on reclaim/flush to free the number; not swept by the drain
    (it's off the list).  Potential number leak if nothing recycles.
  - A release failure (e.g., ENXIO-truncate tolerated but a later step
    fails) stops the drain and leaves the entry listed; retried next
    mount.  Acceptable but the walk stops rather than skipping.
  - ext2_reclaim "will be lost" path frees the in-core inode and loses
    the allocation if the release fails there (reported, not recovered).
  - add onto an invalid head returns EINVAL and leaves the inode
    allocated/unlisted (space cost, not correctness).

No production code is changed by this document.
