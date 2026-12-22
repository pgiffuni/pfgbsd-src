# pho validation runbook: ext2fs vget errno semantics (commits 93be51d1d62, 326ce55900f)

STATUS: **UNVALIDATED**. The two code/doc commits below are not compiled or
executed anywhere yet. This runbook is the pho operator's checklist to
obtain the build and runtime evidence that discriminates correctness.
Do not treat the change as complete until the build succeeds and the test
passes. Any fix goes in as a SEPARATE commit on top, not amend.

Commits under test (branch ext2-softupdates, rebased onto main):
  93be51d1d62  ext2fs: return EIO for ordinary free-inode lookup; preserve ESTALE for stale handles
  326ce55900f  ext2fs: add test + audit for vget errno semantics

HEAD before validation: a35eba216a4 (plus the two commits above).

## 0. Preconditions / what is being validated

- ext2fs module/kernel built from this tree, with the errno change.
- DIAGNOSTIC and WITNESS if practical (see build note). If not practical,
  record that they were not enabled; do not claim they were.
- The change is NOT to be assumed correct: the bitmap pre-screen in
  ext2_fhtovp() and the cached-doomed retry in ext2_vget() are the two
  behaviors most likely to expose API/locking/lifecycle issues.

## 1. Build the affected kernel on pho

Build the ext2fs module/kernel with a config that includes ext2fs. If a
kernel build is impractical, build at least the module:
  kldload / module build path per pho convention.
Typical (adjust to pho's tree/build system):
  cd /usr/src
  # build the module (faster discriminator for compile errors):
  make -C sys/modules/ext2fs
  # and/or build a kernel with the option/config that includes ext2fs,
  # with DIAGNOSTIC and WITNESS:
  #   options DIAGNOSTIC
  #   options WITNESS
  #   (add to the kernel config used for the build)
Record: exact build command, config (DIAGNOSTIC/WITNESS on/off), and
result (success/failure). If the build fails, capture the first error and
commit any fix separately; do not proceed to runtime on a broken build.

Note: the change touches ext2_vfsops.c, ext2_orphan.c, ext2_extern.h.
The new helper ext2_inode_bitmap_allocated_ino() must compile in
ext2_orphan.c and link from ext2_vfsops.c via the extern declaration.
Watch for: missing/incorrect types (ino_t, struct mount vs struct
ext2mount), VFSTOEXT2 usage on struct mount *, bread/brelse/isclr
availability, and whether ext2_orphan.c can call VFSTOEXT2 (it already
does once) and exposes the helper with the right linkage.

## 2. Run ext2fs-vget-errno-test.sh and confirm EIO (not merely "failed")

  ./tests/sys/fs/ext2fs/ext2fs-vget-errno-test.sh

The test must print:
  PASS  free-inode lookup returns EIO (got 5)
and exit 0. It fails if the lookup returns ESTALE (70) or any other errno.

Critical: the test asserts the SPECIFIC errno EIO. A lookup that fails
for a different reason (e.g. ENOENT because the dirent was dropped,
EIO from something else, ESTALE) must FAIL the test, not pass. If the
test reports a different errno, capture dmesg and the exact errno and
treat it as a real finding (the free-inode path did not yield EIO, or
the corruption was handled elsewhere).

Confirm the test actually created the inconsistent state (debugfs sif
mode 0 succeeded) and that the name still existed (it did — stat failed
with EIO, not ENOENT). If stat returns ENOENT, the dirent/ino targeting
is wrong; fix the test setup, not the kernel.

## 3. Ordinary operations; leaks/panics/hangs

On the same built kernel, exercise:
  - mount the fs, create files/dirs, lookup (stat/ls), unlink, remount
    (umount/mount) repeatedly;
  - a small stress (e.g. the existing ext2fs5/ext2fs6c workloads or a
    simple create/lookup/unlink loop) to exercise the new EIO path and
    the cached-vnode retry concurrently;
  - check dmesg for panics, "vnode" WARN/WITNESS hits, and hangs (run
    with a timeout; a hang in lookup/reclaim is a failure).

Check for vnode reference leaks / double vput:
  - use the existing ext2fs leak forensics if useful, or watch for
    growth in vfs vnode counts / "vnode leak" style warnings;
  - specifically exercise paths that now return EIO / ESTALE early
    (free-inode lookup, fhtovp pre-screen) and confirm no leaked vnode
    or dangling *vpp.

The test script itself unmounts and cleans up; run it a few times and
under the stress loop if possible.

## 4. Cached-doomed retry under DIAGNOSTIC/WITNESS

Objective: determine whether the single retry in ext2_vget() can
actually encounter a DIFFERENT vnode, or whether hash/reclaim
synchronization already guarantees the retry yields the same outcome
(so the retry/fall-through/ESTALE residual is moot or should be
simplified).

What to observe:
  - Does a cached VNON/doomed vnode at the first vfs_hash_get() actually
    occur in practice, and does the subsequent vfs_hash_get() return a
    live vnode (retry succeeded) or NULL (fall through to allocate) or
    the same VNON/doomed (residual ESTALE)?
  - With WITNESS, check for lock-order/assertions introduced by the
    vput(vp) + re-vfs_hash_get() sequence (re-entering the hash while
    holding/dropping references; any WITNESS lock-order warning).
  - Confirm no livelock: the retry is exactly one iteration, bounded.

How: enable DIAGNOSTIC/WITNESS, reproduce with concurrent lookup and
reclaim (e.g. parallel lookups of the same name while unlinking/reclaiming,
or the stress loop), and inspect dmesg/WITNESS output and any added
trace. If the retry is never exercised (no observed cached-doomed
hit), record that: the retry/fall-through is then defensive-only, and
the residual ESTALE path is unreachable in practice — that is useful
evidence for whether to keep or simplify, but do not change policy
without that evidence.

## 5. ext2_fhtovp bitmap pre-screen: locking and race assumptions (scrutiny)

The pre-screen reads the inode bitmap (ext2_inode_bitmap_allocated_ino)
immediately before and possibly after VFS_VGET(). This is a SECOND
observation of allocation state around the vnode lookup. Document and
verify the assumptions:

- What locks does the bitmap read take? It is a plain bread() of the
  group inode bitmap (no EXT2_LOCK, no um_lock) in the current helper.
  Consequence: the allocation state observed is a snapshot, not
  pinned. If the inode is freed (bitmap bit cleared, i_mode zeroed) or
  reallocated (bit set, new gen) between the pre-screen and VGET (or
  between VGET and the post-failure re-screen), the pre-screen result
  and the VGET result can disagree.
- Enumerate the interleavings and the resulting errno:
  * pre-screen clear (ESTALE) but inode reallocated+gen-matched before
    VGET: we return ESTALE prematurely (false stale). Acceptable? A
    genuinely stale handle racing a reallocation is inherently ambiguous;
    but note we now short-circuit before VGET, so we may return ESTALE
    even though the number was reused. Document this as a known
    benign-ish race (stale-handle path only; the handle would be
    ambiguous anyway).
  * pre-screen allocated (1) but inode freed before VGET: VGET returns
    EIO (free inode), post-failure re-screen now clear -> we return
    ESTALE. Good (recovers ESTALE for a now-unallocated handle).
  * pre-screen allocated, VGET succeeds but inode freed/realloc'd after
    VGET returned the vnode: the post-VGET check (i_mode==0/gen/nlink)
    on the returned vnode decides; if it was freed and zeroed, mode 0 ->
    ESTALE; if reallocated with matching gen but different inode content,
    the vnode we hold is the old one — but VGET returned the vnode for
    that ino; the gen check uses the in-core inode, which for a reused
    number would have a new gen -> ESTALE if gen mismatch. Reasonable.
  * bitmap read error (-> EIO): genuine I/O; propagates. Ensure this is
    not conflated with ESTALE.
- Verify with WITNESS/DIAGNOSTIC that the extra bread() in fhtovp
  does not introduce a lock-order problem (it takes buffer locks
  briefly, no EXT2_LOCK held across it in the current code — confirm
  ext2_fhtovp does not hold EXT2_LOCK/um_lock around the bitmap read;
  if it does, that could be a deadlock/order issue and must be fixed).
- Confirm the helper does not assume it is called with any particular
  lock and that bread(ump->um_devvp, ...) is safe at that point in the
  NFS fhtovp context (it is in the existing reclaim helper, but fhtovp
  context may differ; verify no assertion).

This is the point the reviewer flagged: document these explicitly and
let runtime/WITNESS evidence confirm or refute each interleaving. If a
real race yields a wrong errno (e.g. premature ESTALE on reallocation),
that is a finding — the narrowest fix would be to drop the pre-screen
and instead classify the VGET error by re-reading the inode/bimap only
on failure (one observation, on the error path), but do NOT change
without evidence.

## 6. Outstanding / NOT covered (keep explicit)

- NFS stale-file-handle ESTALE for unallocated/gen-mismatch/nlink<=0:
  not exercised by the script (needs NFS fhtovp). Code inspection only.
- Inode-table I/O error not converted to ESTALE: not exercised (needs
  fault injection). Code inspection only.
- Cached-doomed retry behavior under concurrency: to be observed in
  step 4; not asserted by the script.
- Repeated lookup/reclaim livelock: to be observed in step 3/4.
- The residual cached-doomed ESTALE: left as-is per instruction; do not
  change without runtime evidence.

## 7. Reporting back

Provide:
  - build result + config (DIAGNOSTIC/WITNESS on/off) + first error if fail;
  - test output (exact PASS/FAIL lines) and whether errno was EIO;
  - dmesg for panics/WITNESS/hangs during steps 3-4;
  - step 4 observation: did the retry see a different vnode / succeed /
    fall through / residual ESTALE? any WITNESS lock-order hits?
  - step 5 findings on the fhtovp bitmap pre-screen (locks held,
    interleavings observed, any wrong-errno race);
  - any fixes, committed separately with hashes.

If the build fails or the test does not show EIO, STOP and report with
the error/errno rather than proceeding to runtime or refining policy.