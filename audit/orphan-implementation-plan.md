ext2fs orphan management: prioritized implementation plan
=========================================================

Scope: a planning document only.  NO production code is changed by this
deliverable.  It organizes the documented findings into three categories
(Correctness fixes / Defensive improvements / Optional enhancements) and
maps them to the review's priority table, requiring for each proposed
change: affected source functions, the invariant protected, the failure
scenario, a test strategy, and regression risk.  The current evidence
supports RETAINING the existing implementation until a concrete
correctness defect is established.

Priorities (per review)
-----------------------
  1  Pre-detach orphan recovery ...... existing behavior recoverable; no change yet
  2  Post-detach stranded number ..... narrow space-leak possibility; no demonstrated need for a sweep
  3  Reclaim last-chance handling .... preserve unless a specific error path violates an invariant
  4  Drain traversal / busy handling . preserve integrity/deferrals; no redesign
  5  Diagnostics ..................... remove temporary kernel instrumentation; keep offline parser/tests
  6  Additional recovery mechanisms .. optional only, needs frequency/operational evidence

Correctness fixes (only proven invariant violations)
----------------------------------------------------
None are established by the current evidence.  For each, the bar is a
demonstrated violation of a filesystem/vnode/crash-consistency invariant,
not a documented gap.  Candidate areas that would qualify ONLY IF proven:

C-0 (no current item).  Pre-detach recovery (priority 1): the drain and
     inactive retry handle listed, pre-detach inodes; the 6c instrumented
     run showed a clean traversal (2456 entries, 0 dups, 0 breaks,
     terminates at 0) and the analysis found pre-detach release failures
     leave the inode listed and recoverable on a later mount.  No change
     justified.  Revisit only with a demonstrated case where a listed,
     pre-detach inode is not recovered on the next mount/umount.

  If such a case were shown, a candidate fix would target whichever of
  ext2_orphan_drain (stop-vs-continue), ext2_inactive (retry condition),
  or ext2_reclaim (last-chance coverage) failed to recover it, with the
  invariant being "a listed, pre-detach, unreferenced inode is eventually
  reclaimed without double-free".  Test: instrumented workload producing
  that exact state; offline forensics confirming recovery and no leak.
  Regression risk: must not alter crash ordering (inode-first add,
  detach-before-dtime, slot-before-vfree).

Defensive improvements (hardening with a demonstrated failure mode, not
correctness prerequisites)
---------------------------------------------------------
D-1. Reclaim last-chance error reporting / no-behavior-change (priority 3).
     Current: on last-chance release failure, reclaim drops the in-core
     vnode and logs "inode number will be lost" though it does NOT free
     the number (the on-disk allocation persists; pre-detach is listed
     and recoverable, post-detach is the G1 stranded case).  The message
     is imprecise, not a correctness bug.
     Proposed (defensive, optional): correct the log to distinguish
     "in-core vnode dropped; on-disk allocation persists (pre-detach
     recoverable / post-detach stranded-G1)" rather than "will be lost",
     and/or record the failing stage.  Invariant: accurate diagnostics
     (not a filesystem invariant).  Failure scenario: a last-chance
     release failure where the misleading message could mislead an
     operator into thinking the number was freed.  Test: force a
     last-chance failure (fault injection or a crafted state) and check
     the corrected message and that no allocation behavior changed.
     Regression risk: low (message only); must not change control flow
     or freeing behavior.  Source: ext2_reclaim (ext2_inode.c ~700),
     ext2_orphan_release (ext2_orphan.c ~489).
     NOTE: not authorized to implement; listed as a candidate defensive
     improvement only.

D-2. (none established)  Busy-vnode handling (priority 4) already skips
     and continues (drain: "still open, leaving it listed" then
     ino=next; continue) and preserves the chain on release failure
     (failed=1; break, chain intact).  No hardening justified without a
     demonstrated failure (e.g., a deferred entry that never retries).

Optional enhancements (only with frequency/operational evidence)
---------------------------------------------------------
O-1. Post-detach stranded-number sweep / discovery (priority 2, item 6).
     Residual: a narrow stranded ALLOCATED NUMBER (data+slot already
     cleared, bitmap bit set, off-list) after a release that survives
     detach and fails/crashes before vfree with no subsequent vget.
     This is a space leak, not data loss, and is partly self-healing:
     ext2_vget(n)->vgone(n)->reclaim last-chance can free the number if
     looked up.  There is NO general mechanism to discover unreferenced
     stranded inodes (drain walks the list; vflush acts on existing
     vnodes).  A sweep (or an unmount/next-mount scan for off-list
     zeroed-but-allocated inodes) would recover them, but:
       - complexity: a new pass with its own locking, vnode lifetime,
         and crash-consistency considerations;
       - operational justification: REQUIRED only if the leak is shown
         frequent or operationally significant (e.g., measurable
         allocation drift under stress).  Current evidence: one 6a
         observation (unverified instrumented) and a narrow window; the
         6c run was clean.  Not demonstrated significant.
     Not proposed for implementation now.  If later justified: source
     candidates would be a mount/unmount-time scan or a reclaim-time
     sweep; invariant protected = allocator eventually reclaims all
     allocated numbers; failure scenario = stranded-number accumulation;
     test = instrumented stress with allocation-counter forensics before
    /after, plus e2fsck; regression risk = must not touch live inodes,
     must be crash-safe (idempotent), and must not treat busy/listed
     inodes as free.  Cross-reference audit/orphan-g1g2-review.md and
     audit/orphan-recovery-guarantees.md (G1/G2).

O-2. Retry queue / background worker / deferred-cleanup mechanism
     (priority 6, and explicitly not yet).  Current deferral = remain on
     disk, retry next mount/umount; that is sufficient by the audit.
     A queue/worker would add locking, lifetime, and crash-ordering
     surface without demonstrated need.  Not proposed.  If ever
     justified, it would need a demonstrated case where "retry next
     mount" is insufficient (e.g., an inode that must be reclaimed
     within the same mount for correctness, not just space).

O-3. Additional/production diagnostics (priority 5, optional side).
     Remove temporary kernel instrumentation (per-entry trace, broad
     head-release trace, drain summary, diag file-static state, and any
     diagnostic sysctl) once the audit has extracted what is needed;
     retain the offline parser (ext2fs-orphan-drain-trace.py) and its
     regression test/sample for archived logs.  This is cleanup, not a
     recovery mechanism; see the diagnostic-cleanup commit plan.

Diagnostics (priority 5) — cleanup, separate commit, no behavior change
---------------------------------------------------------
The temporary kernel instrumentation ([EXT2-ORPHAN-DRAIN-ENTRY] behind
vfs.ext2fs.orphan_diag, [EXT2-ORPHAN-RELEASE] head trace, the
[EXT2-ORPHAN-DRAIN] summary, and the file-static diag_in_drain /
diag_drain_cursor correlation state) is temporary.  Plan (separate
commit, after this plan is accepted, no production semantics change):
  - remove the per-entry trace and its sysctl, the broad head-release
    text trace, and the drain summary; OR reduce to a compact
    mount-scoped recovery summary if justified (per the instrumentation
    assessment);
  - remove diagnostic-only global state (diag_in_drain,
    diag_drain_cursor) and any sysctl tied to temp traces;
  - retain the offline parser + regression test + 6c sample for
    archived logs, and the forensic reports/evidence.
  The three audit documents (lifecycle, guarantees, g1g2 review) and
  this plan are preserved.

Explicitly NOT proposed now (per constraints): no retry queue, no
inode-table sweep, no drain-traversal redesign, no changes to locking
or vnode reference semantics, no production logic change in this
phase.  The current implementation is retained; the 6c clean run and
the analysis (pre-detach recoverable; G1 a narrow stranded number,
partly self-healing via vget->reclaim; reclaim does not lose the
number) support that stance.

Decision summary
---------------------------------------------------------
  - No correctness fix is established; retain current behavior.
  - Defensive: at most a diagnostic-message clarification (D-1), optional,
    not for correctness.
  - Optional: any sweep/retry/mechanism requires demonstrated frequency
    or operational significance; not justified by current evidence.
  - Next concrete actions are non-production and are INDEPENDENT
    evidence streams, not a combined pass/fail gate:
      (a) Instrumented 6a reproduction: investigate the historical
          ESTALE.  Key question: was it a valid orphan-chain entry whose
          vnode acquisition failed (rather than chain corruption)?  Capture
          enough lifecycle information (per-entry trace + release trace)
          to distinguish a valid entry with failed vnode acquisition from
          a genuinely invalid/corrupt chain.  This does not gate anything;
          it explains the historical observation.
      (b) Corrected 6c run: verify the accounting script independently
          against filesystem counters and preserve the header-bearing
          console output.  The prior 6c traversal/filesystem checks already
          provide strong evidence; this run improves accounting provenance
          (the df field mapping / header), not a re-validation gate.
    Afterward, reassess O-1/O-2 only if the evidence shows a recurring or
    operationally significant stranded-allocation problem.  A clean 6c or
    a single 6a does not by itself justify a mechanism; changes should be
    driven by a reproducible failure, not by the existence of a narrow
    theoretical window.

  Diagnostics cleanup (separate, later): remove temporary kernel
  instrumentation no longer needed, retaining the offline parser and
  regression test.  This is independent of the O-1/O-2 decision and of
  the two runtime runs.
