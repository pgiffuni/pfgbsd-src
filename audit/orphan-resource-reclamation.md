ext2fs resource reclamation under stress2 ext2fs6c — accounting report
======================================================================

Status: OFFLINE ANALYSIS / methodology + partial reconciliation.  No
production code changed.  This report establishes what the reported
"free block" figures actually measure and reconciles what can be
reconciled from available artifacts; the matched pristine-vs-modified
reproduction and the task-specific modified/pristine images are NOT
available (see "What remains needed"), so the 175,651 figure is not yet
attributed to a cause.

Central question: why does the modified branch appear to leave ~175,651
fewer "free blocks" than pristine HEAD after ext2fs6c.sh?
Working hypothesis from the data: the reported "free blocks" column is
mislabeled and is actually FREE INODES (or crossed df fields), and the
measurement is taken on a MOUNTED, BUSY filesystem — so the "block
discrepancy" may be a measurement artifact, not a block leak.

1. What the script measures (and the field/label problem)
---------------------------------------------------------
ext2fs6c.sh (the pho-modified version at /tmp/ext2fs6c.sh) measures:

    set `df -ik $mntpoint | tail -1 | awk '{print $4,$7}'`
    i1=$1 # "Initial free inodes"
    b1=$2 # "Initial free blocks"
    ... workload ...
    set `df -ik $mntpoint | tail -1 | awk '{print $4,$7}'`
    i2=$1; b2=$2
    [ $i1 -ne $i2 ] && echo "Free inodes changed from $i1 to $i2, lost $((i1-i2))"
    [ $b1 -ne $b2 ] && echo "Free blocks changed from $b1 to $b2, lost $((b1-b2))"

FreeBSD `df -ik` columns (documented order):
    $1 Filesystem  $2 1024-blocks  $3 Used  $4 Available  $5 iused
    $6 ifree       $7 %iused       $8 Mounted-on

So the awk emits:
    $1 = $4 = Available 1K-blocks   (labeled "free inodes"  <-- WRONG label)
    $2 = $7 = %iused (a percentage) (labeled "free blocks"  <-- WRONG label + wrong field)

Problems:
  a. Labels are swapped: "free inodes" is actually Available blocks;
     "free blocks" is actually %iused (a percent), not a count.
  b. $7 (percent) is not a block/inode count at all, so a literal
     `$4,$7` run could not produce the 262,133 / 86,482 figures seen.
     Those look like IFREE ($6) values (~0..262,144).  Therefore the
     runs that produced the reported numbers used a DIFFERENT field
     (likely $6, ifree) than the current script text, OR the values
     were post-processed/swapped.  The exact script revision used for
     the reported runs must be pinned down.

2. Measurement timing (mounts/busy, not quiescent)
-------------------------------------------------
The second df is taken immediately after the workload, BEFORE the
umount loop and before fsck.ext2 -fn.  So the figures reflect a
MOUNTED, potentially ACTIVE filesystem (soft-updates may still be
pending, vnodes open, etc.), not a quiescent/unmounted state.  This
alone can make "free blocks" (whichever counter) differ from the
clean-unmounted reality.  The clean/unmounted measurement is the
post-umount fsck.ext2 -fn and the final image counters, not this df.

3. Reconciliation from the available clean 6c artifact
-----------------------------------------------------
Artifact: /tmp/e6c.img (clean 6c run, 3 loops, kernel n293041) and its
console (/tmp/console6c.txt).  Final image counters (authoritative,
three-way agree via forensics.py):
    free inodes: superblock=262130 group-sum=262130 bitmap-popcount=262130
    free blocks: superblock=1030056 group-sum=1030056 bitmap-popcount=1030056
    geometry: 4096B blocks, 1,048,576 total blocks, 262,144 total inodes
  e2fsck -fn: clean (14 files, 18,520 blocks); orphan chain empty
  (s_last_orphan=0, zero leaks).

  The clean 6c console's own lines:
    "Free inodes changed from 3910552 to 3910512, lost 40"   -> 3,910,552
        = Available 1K-blocks ($4), NOT free inodes (a 4GiB/4K fs has
        ~3.9M 1K-blocks available; inodes total only 262,144).
    "Free blocks changed from 262133 to 259674, lost 2459"   -> 262,133
        = IFREE ($6, ~0..262,144), NOT free blocks (free blocks are
        ~1,030,056 per the final image; 262,133 is not a block count).

  => Even in the clean run, the two printed "Free inodes/Free blocks"
     numbers are AVAILABLE-BLOCKS and IFREE respectively — the labels
     and fields are crossed.  The clean run's actual final on-disk state
     (post-unmount image) has ~1.03M FREE BLOCKS and ~262k free inodes,
     i.e. NO block shortage.  The "lost 2459" on the "Free blocks" line
     is 2,459 fewer FREE INODES, not blocks.

4. Reconciling the reported modified/pristine figures
-----------------------------------------------------
Reported (per the task):
  modified:   "free inodes" 3,910,552 -> 3,910,264 (288 fewer)
              "free blocks" 262,133   -> 86,482    (175,651 fewer)
  pristine:   "free inodes" 3,910,552 -> 3,910,128 (424 fewer)
              "free blocks" 262,133   -> 262,129    (4 fewer)

Under the field-crossing finding:
  - The "free inodes" column (3,910,552) is AVAILABLE 1K-BLOCKS.
  - The "free blocks" column (262,133) is FREE INODES (ifree).
  So the striking "175,651 fewer free blocks" is, by the labels,
  175,651 fewer FREE INODES (262,133 -> 86,482), OR the runs measured
  different quantities/fields than the labels claim.  It is NOT
  established as 175,651 fewer free BLOCKS.

  Consistency check: 86,482 free inodes after the modified workload
  would mean ~175,662 inodes in use — extreme for mkfifo/dirrename and
  inconsistent with the clean 6c (262,130 free inodes after 3 loops).
  Either the modified run consumed/held far more inodes (retained
  vnodes/inodes, plausible if the workload or a leak differs), or the
  86,482 is a different field/state (e.g., available blocks at a
  busy moment, or a different measurement point).  This MUST be
  resolved with the actual modified final image + superblock/bitmap
  counters before any block-leak conclusion.

  The pristine 4-fewer (262,133->262,129) is consistent with ifree
  changing by 4 across its loops — small, as expected for a clean run.

  Workload mismatch (already flagged): modified = 1 loop (mkfifo 5,
  dirrename 7 incarnations); pristine = 3 loops (mkfifo 3+8+3,
  dirrename 5+3+10).  Different total work and different measurement
  points, so the raw deltas are not comparable per-operation.

5. What is needed to complete the reconciliation (section 2 items)
------------------------------------------------------------------
For BOTH pristine and modified, at a QUIESCED/UNMOUNTED state, with the
exact script/kernel revisions:
  a. Initial and final ext2 superblock free-blocks and free-inodes
     counters (s_free_blocks, s_free_inodes).
  b. Initial and final block and inode bitmap allocation counts
     (bitmap popcounts vs superblock vs group sums).
  c. `df -ik` output INCLUDING its header, at the same quiescent point
     used for the superblock read (not a busy mounted mid-run df), so
     the column mapping is explicit.
  d. e2fsck -fn after clean unmount (clean/error, block/inode counts).
  e. Geometry and block size (confirm 4096/1Mi etc., total blocks,
     reserved blocks, overhead clusters).
  f. Any fs errors/inconsistencies during the test.
  Then reconcile superblock vs bitmap vs df, and only then compare
  modified-vs-pristine per completed incarnation (section 3).  The
  task-specific modified image (the 86,482 run) and a pristine run
  image/console are needed; none are currently available (404s).

6. Differential source analysis (deferred writes) — and closing the
   original comparison as unrecoverable
-------------------------------------------------------
6.1 The original 175,651 comparison is CLOSED AS UNRECOVERABLE.  The
    modified/pristine figures come from runs with (a) incorrect df field
    selection (labels crossed: "free blocks" is actually ifree) and
    (b) a mounted/busy pre-unmount reading.  The artifacts (task-specific
    modified and pristine images/consoles) are not recoverable (404s).
    The 175,651 is therefore recorded as an UNVERIFIED OBSERVATION, not
    a demonstrated block leak, and is NOT attributed to soft updates.

6.2 Differential of the deferred-write commits (the concrete reviewable
    differences).  The branch adds soft-updates dependency-graph files
    absent from pristine main and two relevant commits:
      4c2f4582a9c  record metadata write ordering in a dependency graph
      42176dbc78f  defer a new metadata block's write, gated on its
                   dependency (ext2_dep_defer; off by default).
    Key finding: the deferral path is INACTIVE under normal stress2:
      - ext2_dep_defer() is gated on ext2_softdep_async & class != 0 AND
        the buffer having a PENDING prerequisite (ext2_softdep_subr.c:226,
        :259; callers in ext2_balloc.c EXT2_SD_ASYNC_NEWBLK and
        ext2_htree/ext2_lookup EXT2_SD_ASYNC_DIR).
      - ext2_softdep_async is a plain int initialized to 0
        (ext2_softdep.c:59) and has NO assignment/sysctl setter anywhere
        in the tree -- so it stays 0 and the deferral never engages.
      - the "async" MOUNT OPTION is explicitly refused
        (ext2_vfsops.c ~970: mp->mnt_flag &= ~MNT_ASYNC;
         MNTK_NOASYNC), with the rationale that async would turn ext2fs's
         synchronous metadata writes into delayed writes and break the
         block-never-free-while-referenced guarantee.
    Therefore the deferred-write commits are a latent/opt-in mechanism
    (for write-ordering/crash-injection testing), NOT an active cause of
    any historical stress2 block-usage difference.  They do not, by
    default, introduce write deferral or retention under mkfifo/dirrename.

6.3 Dependency completion / writeback interactions (for completeness,
    since the task asked): dependencies are retired when the wrapper
    writes or discards the buffer; ext2_dep_drive forces prerequisites
    before a dependent I/O; ext2_softdep_unmount reports and deliberately
    leaks (rather than hang on) dependencies still pending at unmount
    (ext2_softdep.c:95+).  With the deferral inactive (6.2), these paths
    are not exercised by the standard workload.  fsync/syncer behavior
    with deferral inactive is the normal synchronous path.

7. Preliminary conclusion (what is and is not established)
--------------------------------------------------------
  ESTABLISHED:
    - The script's "free inodes"/"free blocks" labels do not match the
      awk fields ($4=Available blocks, $7=%iused); the printed values
      (3,910,552 / 262,133) are consistent with Available-blocks and
      IFREE respectively, i.e., the labels/fields are crossed and the
      "free blocks" column is not a block count.
    - The df is taken mounted/busy, before unmount/quiesce.
    - The clean 6c final image has ~1.03M free blocks / ~262k free
      inodes (three-way agree), so the clean run shows no block shortage.
  NOT ESTABLISHED (needs artifacts):
    - That the modified run's 175,651 is a block shortage vs a free-
      inode (or busy-moment available-blocks) artifact.
    - Any modified-vs-pristine per-incarnation comparison (workloads
      differ; no matched run; pristine/modified task images unavailable).
    - Any root-cause in block/softdep/orphan/vnode paths (section 4) —
      not attempted yet; the discrepancy is not yet confirmed to be a
      real resource retention at all.

  Therefore: the apparent ~175,651 "free block" gap is, on the
  available evidence, more likely a measurement/labeling artifact
  (free-inode vs free-block, crossed df fields, busy mounted reading)
  than a demonstrated block leak.  This must be confirmed with
  quiescent superblock/bitmap/df/e2fsck data for both variants before
  any reclamation/optimization work (section 7) is pursued.  No
  production change; no orphan-handling cause assumed.

8. Optimization opportunities (only after the cause is confirmed)
-----------------------------------------------------------------
Deferred pending reconciliation.  If a real block retention is shown,
candidate areas (not solutions): soft-updates dependency completion /
deferred block free; orphan/vnode retention delaying reclamation;
mkfifo vs dirrename resource lifecycles (section 4 of the task).  Each
would need source functions, invariant, failure scenario, test, and
regression risk per the implementation-plan format, and would be
evaluated against pristine HEAD with matched workloads (section 3/8).

9. Recommended next experiment (corrected harness; original comparison closed)
---------------------------------------------------------------------------
  The original modified-vs-pristine comparison is closed as UNRECOVERABLE
  (unverified observation; wrong df fields + busy-mounted).  Do not
  retrieve old artifacts.  Instead, prepare a CORRECTED ext2fs6c harness
  that (per the review) captures:
    - `df -ik` WITH its header, at mounted / quiesced / post-unmount
      states separately (not a single busy mid-run reading);
    - superblock free-blocks/free-inodes AND block/inode bitmap
      popcounts, recorded separately and at each state;
    - actual mkfifo/dirrename incarnation counts (not nominal runtime);
    - the final disk image and complete console preserved;
    - the exact source commit and test-script checksum identified.
  Then pho runs the corrected ext2fs6c workload on ext2-softupdates AND
  pristine HEAD, matched geometry/script/params/duration, when convenient,
  producing console logs and final disk images (pho produces artifacts; he
  does not run my helper or tests).  I then run the accounting helper
  offline on those images/console to reconcile superblock vs bitmap vs df
  at each state and compare per completed incarnation.  Only if a real
  retention is confirmed, do differential source analysis and evaluate
  optimizations against the acceptance criteria (no consistency
  regressions, no unexpected retained increase, improved
  reclamation/throughput, reproducible, no unverified df assumptions).
  Note: the corrected helper must be integrated into the workload script
  (or invoked by the runner) so the mounted/quiesced/post-unmount states
  and counters are actually captured during pho's run; pho does not invoke
  it directly.
  Meanwhile, the differential source analysis of the deferred-write
  commits (section 6) shows they are inactive by default (no setter for
  ext2_softdep_async; async mount refused) -- preserved conclusion: the
  deferred-write mechanism is NOT an explanation for the observed
  stress2 difference under the current default configuration; it is
  latent functionality, not active behavior in ordinary runs.

  The corrected accounting helper
  (tests/sys/fs/ext2fs/ext2fs6c-resource-accounting.sh) is a permanent
  improvement: it prevents future investigations from confusing free
  inodes with free blocks and gives a reproducible three-way
  (superblock/group-sum/df) accounting method.

  Suggested next steps (when pho is available again), treated as
  INDEPENDENT evidence rather than a combined gate.  pho runs the
  workload and produces console/images; I run the accounting helper
  offline on those artifacts (pho does not run the helper or tests):
    1. pho runs the corrected ext2fs6c workload (with the accounting
       capture integrated) on pristine HEAD and ext2-softupdates;
       I run the helper offline on the resulting images/console.
    2. Capture mounted, quiesced, and post-unmount states.
    3. Compare actual resource counts per completed incarnation.
    4. Only investigate production optimization if a repeatable
       difference remains.

  Scope note (broader than orphan reclamation): the optimization
  objective is improving FreeBSD ext2fs resource management and
  throughput under stress2 workloads generally.  Orphan handling is one
  possible contributor, not the objective itself.  Do not limit future
  work to orphan reclamation.

  For now: leave the branch untouched -- no speculative orphan changes,
  no recovery machinery, no further instrumentation.

  A corrected measurement helper is committed:
  tests/sys/fs/ext2fs/ext2fs6c-resource-accounting.sh -- captures
  `df -ik` WITH header at the caller-chosen state (mounted/quiesced/
  post-unmount; it does not unmount or modify), superblock free
  blocks/inodes and geometry (dumpe2fs -h), per-group free counts with
  a three-way superblock-vs-sum reconcile, and e2fsck -fn.  Validated
  on the clean 6c image (free blocks 1030056 / free inodes 262130,
  group sums match exactly).  pho can use it for the matched
  pristine-vs-modified runs.

10. What remains unproven
-----------------------------------------------------
  - Whether any block leak/retention exists at all (the 175,651 is not
    confirmed as blocks).
  - Modified-vs-pristine per-incarnation reclamation (no matched run,
    no pristine/modified images).
  - Any source-level cause (sections 4A-4D not yet analyzed; the
    discrepancy may be measurement artifact).
  The 6c orphan-chain parser/regression test remains supplementary
  validation only; a clean chain is not an optimization criterion.
