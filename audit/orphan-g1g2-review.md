ext2fs orphan G1/G2 focused review (source analysis only)
=========================================================

Scope: strictly source analysis of the G1 (detached-but-not-freed) and
G2 (reclaim last-chance failure) paths.  No production changes, no retry
queue, no inode-table sweep, no drain-traversal change.  Classifies each
case as safe / recoverable-on-next-mount / stranded-allocation /
unresolved, with source references.  Does not assume unmount coverage
implies crash coverage.

Legend for on-disk state of the inode under discussion:
  LISTed   = still on the orphan chain (reachable by the next drain)
  detached = off the chain (not reachable by the next drain)
  slotZ    = on-disk dinode zeroed (mode 0, dtime 0)
  slotOld  = on-disk dinode still has the original (nonzero) mode
  bitSET   = inode bitmap bit still set (number NOT freed)
  bitFREE  = bitmap bit clear (number freed)

G2: ext2_reclaim last-chance error-path matrix
----------------------------------------------
ext2_reclaim (ext2_inode.c ~700) last-chance, for a zero-link inode with
IN_ORPHAN_RELEASED clear, IN_ORPHAN_UNLINK clear, number != 0, and bitmap
bit set, calls ext2_orphan_release(ip).  If it returns an error, reclaim
prints "could not release ... inode number will be lost" and then drops
the in-core vnode (vfs_hash_remove, free(vp->v_data)) -- it does NOT call
ext2_vfree and does NOT free the number.  The on-disk inode and its
allocation persist.

ext2_orphan_release error returns (ext2_orphan.c:489), by stage:
  stage 1  ext2_truncate(vp,0) error != ENXIO -> return error
           (ENXIO is tolerated and continues; other truncate errors abort)
  stage 2  ext2_update(vp,1) after emptying the slot (i_mode=0) -> return
  stage 3  ext2_orphan_unlink(ip,next) error != 0 && != ENOENT -> return
           (ENOENT tolerated: not on list)
  stage 4  ext2_update(vp,1) after clearing i_dtime -> return
  stage 5  ext2_vfree(vp,number,mode) error != 0 && != ENOENT -> return
           (ENOENT tolerated: already free)

Matrix (assumes reclaim last-chance is the caller; the inode is zero-link,
bitmap set, not released, not unlink-in-progress):

  Stage that failed | LISTed? | slot on disk        | bit | next mount recovers?
  -----------------|---------|---------------------|-----|----------------------
  1 truncate (not ENXIO) | yes | slotOld (not yet zeroed) | SET | YES: still listed,
      (before any zeroing)                                  drain reclaims
                                             (truncate no-op,
                                              detach, vfree) once more.
  2 slot update (empty)  | yes | indeterminate:        | SET | YES: still listed.
      (i_mode=0 in memory,                             drain retries release;
       write may or may not have landed)                   on-disk slot state
                                                            irrelevant; release
                                                            redoes truncate+zero.
  3 unlink (not ENOENT)  | yes | slot zeroed? (i_mode  | SET | YES: still listed.
      (splice/head failed)                              in mem, dtime=next;
                                                            on-disk maybe zeroed
                                                            but still listed)
                                                            drain reclaims an
                                                            empty listed inode.
  4 dtime update (after  | detached | slot zeroed (or        | SET | STRANDED (G1):
      successful detach)                             zeroed) off list       not on list,
                                                            -> vget ESTALE; not
                                                            drained.  (See G1.)
  5 vfree (not ENOENT)   | detached | slot zeroed, off list | SET | STRANDED (G1):
                                            number not freed

So the recoverable-on-next-mount cases are the PRE-detach failures
(stages 1-3): the inode remains listed and the next mount drain reclaims
it.  The STRANDED-ALLOCATION cases are the POST-detach failures (stages
4-5) and a crash after detach before vfree: the inode is zeroed and off
the list with the number still allocated.

Important: ext2_reclaim itself does NOT lose the number.  The message
"inode number will be lost" refers to dropping the in-core vnode/retry
handle, not to freeing the on-disk allocation.  The allocation survives
on disk; whether it is recoverable depends on the LISTed/detached state
above (pre-detach recoverable; post-detach stranded unless another path
frees it -- see G1/recovery consequences).

Caveat: whether reclaim's last-chance is even reached for a given stranded
inode depends on a vnode for that number existing and being reclaimed.  If
the inode has no vnode and is off the list, reclaim last-chance is not
triggered by the drain (off list) and not by vget (ESTALE) -- see G1.

G1: reachability and vnode lifetime of the detached-but-not-freed state
-----------------------------------------------------------------------
The G1 state = inode detached from the list (step 5 succeeded), slot
zeroed (step 6 written, or step 4's zero with detach), number still
allocated (step 7 vfree not completed).  Can it survive vnode disposal
without a later ext2_vfree?

Paths that can leave this state:
  (a) crash between step 6 and step 7 (or during vfree): on-disk detached,
      zeroed, number allocated.  No vnode persists (crash).  On reboot, the
      inode is off-list and zero-mode; the drain won't see it; a vget of
      that number returns ESTALE (zero-mode -> VNON -> vgone -> reclaim).  If
      anything vget's that number, reclaim last-chance (nlink 0, not
      released, bitmap set) calls release -> unlink(ENOENT) -> vfree, freeing
      the number.  But nothing normally vget's an unreferenced number, so it
      persists as a stranded allocation until reused/swept.  The allocator
      will not reuse a bitmap-allocated number, so it stays allocated (space
      leak) while unreachable.
  (b) vnode discarded before vfree without a crash (e.g., reclaim last-chance
      itself failed at a later step, or the vnode was recycled after a
      part-way release that detached but didn't vfree): same on-disk state,
      no vnode.  Same stranded outcome unless a later vget/reclaim frees it.

Reachability of the number:
  - ext2_vget(number): zero-mode dinode -> v_type=VNON -> vgone -> reclaim
    last-chance -> (matches nlink 0, not released, bitmap set) release ->
    unlink(ENOENT, off list tolerated) -> vfree(frees number).  So a vget of
    the stranded number CAN free it via the reclaim last-chance, and returns
    ESTALE to the caller.  This is the one existing path that can reclaim a
    stranded number, but only if something vget's that specific number --
    which nothing does for an unreferenced orphan.  (If the release in that
    reclaim path fails, it stays stranded, now reported.)
  - ext2_orphan_drain: does NOT see it (off the list).
  - unmount drain-before-flush: the drain walks the LIST; the stranded inode
    is off the list, so the drain does not reclaim it.  vflush/vflushfiles
    vgonels vnodes with usecount 0 -- but there is no vnode for this inode
    (it was discarded), so flush does not sweep it either.  => Unmount does
    NOT close the G1 window for the no-vnode case.

So the G1 window is real but narrow: it requires the release to get past
detach (step 5) and then fail/crash before/during vfree (step 7), leaving
the inode zeroed and off-list with the number allocated, AND no subsequent
vget of that number.  In that state it is a stranded allocation (space leak);
data is already freed.  It is recoverable opportunistically if any vget of
that number occurs (reclaim last-chance), but nothing normally does.

Unmount vs crash (question 3) -- do not conflate:
  - Normal unmount: ext2_unmount calls ext2_orphan_drain("unmount") BEFORE
    ext2_flushfiles/vflush (vfsops ~1040).  The drain walks the LIST and
    reclaims listed entries (including detached-but-still-listed partial
    releases).  But the G1 state is OFF the list, so the drain does not
    catch it, and there is no vnode to vflush.  Therefore unmount's
    drain-before-flush closes the PRE-detach / listed windows (retry while
    vnodes are hash-resident) but does NOT close the post-detach G1 window
    for an unreferenced inode.  Unmount coverage != crash coverage: a crash
    in the G1 window leaves the same off-list stranded state, and unmount
    (if it ever ran afterward) would not fix it either.
  - Crash at each point: before detach -> listed, recoverable next mount.
    After detach before vfree -> off-list zeroed, number allocated; stranded
    unless a vget/reclaim last-chance frees it.  The crash point determines
    which; the G1 window is the post-detach/pre-vfree region.

Recovery consequences: what ext2_vget does for the zero-mode still-allocated
inode, and whether any existing path reclaims the number (question 4)
---------------------------------------------------------------------------
  ext2_vget(number) on the zeroed, still-allocated inode:
    - loads dinode, mode 0 -> v_type VNON -> vgone(vp); vput(vp); return
      ESTALE (ext2_vfsops.c ~138-142).
    - the vgone -> vgonel -> VOP_RECLAIM -> ext2_reclaim runs the last-chance:
      nlink 0, IN_ORPHAN_RELEASED clear, bitmap set -> ext2_orphan_release
      -> truncate(no-op on zeroed) -> ext2_orphan_unlink(ENOENT tolerated,
      off list) -> ext2_vfree(frees the number) -> IN_ORPHAN_RELEASED set.
      So a vget of the stranded number frees it (and returns ESTALE to the
      caller).  If that release fails, it stays stranded (reported).
  Existing paths that can reclaim the number:
    - vget(number) -> vgone -> reclaim last-chance (only if someone vget's
      that number; nothing does for an unreferenced orphan).
    - reclaim last-chance if a vnode for it is otherwise reclaimed.
  No existing path proactively sweeps off-list zeroed allocated slots.
  Distinction: this is a SPACE leak (stranded inode number), NOT data loss
  -- the file data was already freed (blocks truncated, slot zeroed) before
  detach.  The in-memory inode/data is gone; only the number is withheld
  from the allocator.

Classification summary
----------------------
  Pre-detach release failure (stages 1-3) or crash before detach:
      SAFE / recoverable on next mount (still listed).
  Post-detach, before vfree, with a later vget of the number (or reclaim of
      a vnode): RECOVERABLE on demand via reclaim last-chance (vget returns
      ESTALE but frees the number as a side effect).
  Post-detach, before vfree, with NO vget and no vnode (crash or vnode
      discard, unreferenced): STRANDED ALLOCATION (space leak; data already
      freed).  Not recovered by drain (off list) or unmount (no vnode).
      Recovered only if something vget's the number (reclaim last-chance) or
      a future sweep.
  Truncate ENXIO tolerated in reclaim (dead bufobj): continues, recovers the
      number (logs blocks leaked) -- SAFE with block-bit leak, not stranded
      (the number is freed; only block bits leak, consistently, fsck-reclaimable).

Recommendation on the residual space-leak risk
---------------------------------------------
The residual G1 risk is a narrow stranded-ALLOCATION (space) leak: it requires
the release to survive detach and then fail/crash before vfree, leaving the
inode zeroed and off-list with the number allocated, AND no subsequent vget
of that number.  The data is not at risk (already freed).  The leak is bounded
by how often a release reaches post-detach-and-fails-before-vfree without a
vget -- apparently rare, and self-heals opportunistically if the number is
ever looked up (reclaim last-chance).

Whether this justifies an additional mechanism (a sweep, or freeing off-list
zeroed allocated inodes at unmount/next-mount) is a judgment call that should
weigh: the narrowness of the window, the fact that the data is safe and only a
number is stranded, the availability of the opportunistic vget/reclaim
recovery, and the cost/risk of a sweep.  This note does NOT recommend a
specific mechanism; it establishes that the failure mode is a narrow stranded
allocation (not data loss) and is partly self-healing via vget->reclaim, which
is the basis for deciding whether any production change is warranted.  No
change is made here.
