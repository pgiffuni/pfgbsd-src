ext2fs orphan-drain analysis: 6c (instrumented) vs 6a (ESTALE, uninstrumented)
=================================================================================

Scope / safeguard
-----------------
This is an offline analysis of captured runtime artifacts (console +
disk image).  It does NOT modify the kernel and does NOT declare any
fix necessary.  An offline finding is reported only after establishing
(i) reproducibility and (ii) whether it is real on-disk corruption.
The only code changes in this effort are diagnostic instrumentation
and a test parser; no reclaim/drain logic change.

Artifacts used
--------------
6c (clean, instrumented):
  - console.txt.xz  -> console6c.txt, 45271 lines, kernel
    main-n293041-eaa132fe51cf-dirty (Dec 21 10:18 CET), script
    ext2fs6c.sh, 42488 instrumentation lines, 0 ESTALE/stop lines.
  - ext2fs6c.diskimage.xz (679052 bytes, complete) -> e6c.img 4GiB.

6a (ESTALE, uninstrumented): the earlier console showed the drain
stopping (inode 232453, ESTALE 70, entry 1012, head 0).  No
instrumented 6a console is available yet, so the per-entry trace for
the 6a ESTALE case is PENDING (needs pho to run 6a on the
instrumented build).

1. 6c runtime (instrumented) -- parser result
---------------------------------------------
Command: ext2fs-orphan-drain-trace.py console6c.txt
  drain entries (after-vget): 2456
  drain entries (pre-vget):   2456
  drain vget errors:          0
  head-changing releases:     37575 (drain=2456, workload=35119)
  OK no duplicate inodes across entries
  OK successor continuity (next == next entry ino)
  OK terminates at successor 0 (entry 2455)
  OK no vget errors in trace
  RESULT: CONSISTENT

Independent re-verification (separate code path, not the parser):
  entries=2456 errors=0 duplicate inodes=0 successor breaks=0
  last entry=(98308,0) terminates at 0: True
  releases drain=2456 workload=35119 total=37575
  ESTALE(70) in console=0   'stopped after'=0
  INDEPENDENT RESULT: CONSISTENT

Interpretation:
  - The 6c unmount drain traversed 2456 entries with a valid,
    acyclic, contiguous successor sequence (every entry's next equals
    the next entry's inode; no duplicates; last next==0).
  - 2456 drain=1 head-changing releases match the 2456 drained entries.
  - The 37575 head-changing releases include 35119 workload ones
    (ordinary mkfifo create/unlink orphan heads) plus 2456 drain ones.
  - No ESTALE, no busy, no stop: this run's drain COMPLETED cleanly
    (the summary line is absent because clean completion takes the
    `if (ino == 0) return` early path by design).
  - The 6a ESTALE-stop scenario did NOT reproduce in 6c.

2. 6c final on-disk image (forensics + e2fsck)
----------------------------------------------
Image: e6c.img (4GiB, from the complete 679052-byte .xz)
  - superblock magic 0xEF53 (valid ext2)
  - s_last_orphan = 0; chain length 0 (terminates at end, no dupes)
  - free inodes: superblock=262130 group-sum=262130 bitmap-popcount=262130
  - free blocks: superblock=1030056 group-sum=1030056 bitmap-popcount=1030056
  - directories: group-sum=4 bitmap-derived=4
  - allocated zero-mode inodes beyond reserved: 0
  - allocated live-mode zero-link inodes beyond reserved: 0
  - e2fsck -fn: all 5 passes clean (14 files, 18520 blocks)
  - key inodes from the trace (99578, 100916, 98308, 211466, 9756,
    211487) are all mode=0/links=0/dtime=0 (released, slots zeroed).

=> Final on-disk filesystem is consistent and clean: no orphan leak,
   no counter disagreement, no zero-mode/live zero-link leaks.

3. Runtime failures vs final on-disk consistency (distinguished)
----------------------------------------------------------------
Runtime (this 6c run):
  - 2455 retained-vnode EBUSY(16) messages (ordinary workload retentions,
    all healed; none at the drain).
  - 0 ESTALE(70), 0 drain stops, 0 at-reclaim failures.
  => Runtime showed a clean drain plus benign workload retentions.

Final on-disk (this 6c image):
  - consistent counters, empty chain, zero leaks, e2fsck clean.
  => No on-disk inconsistency attributable to the drain.

So for 6c: runtime "failures" (EBUSY retentions) are benign and the
final image is consistent — no corruption, no leak.

4. The 6a ESTALE case (discriminating test) -- PENDING
------------------------------------------------------
The earlier uninstrumented 6a console showed the drain stopping on
ESTALE (inode 232453, entry 1012, head 0) with many retained EBUSY.
No instrumented 6a console is available yet, so it is NOT known
whether that ESTALE arose from:
  (a) an invalid/stale successor in the chain, or
  (b) vnode lifecycle behavior (a valid chain whose vnode was
      momentarily unavailable), or
  (c) something else.
The per-entry trace ([EXT2-ORPHAN-DRAIN-ENTRY]) on 6a is required to
distinguish these.  Until then the 6a ESTALE is UNVERIFIED, not
evidence of a broken chain (and 6c shows the traversal can be clean).

5. Accounting (df) -- still unresolved
--------------------------------------
The 6c console still shows the OLD labels/fields:
  "Free inodes changed from 3910552 to 3910512, lost 40"
  "Free blocks changed from 262133 to 259674, lost 2459"
and contains no `df -ik` header row, and no 6c console with the
corrected $6,$4 fields.  So the field mapping is NOT settled by this
artifact; the authoritative on-disk counters are the forensics values
above (262130 inodes / 1030056 blocks).  Needs a run with the
corrected script and the header preserved.

Reproduce / regression
----------------------
  tests/sys/fs/ext2fs/ext2fs-orphan-drain-trace.py <console>
  tests/sys/fs/ext2fs/artifacts/orphan-drain-trace6c.sample.txt
(the parser + a trimmed sample of the 6c drain entries/drain releases).

Next steps (runtime only, no logic change):
  - pho: run 6a on the instrumented build to capture the per-entry
    trace for the ESTALE case (the discriminating test).
  - pho: run 6c with the corrected accounting script (preserve the
    df -ik header) to settle the field mapping.
  - then investigate the EBUSY retention backlog.
