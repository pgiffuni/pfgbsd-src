ext2fs orphan diagnostics: assessment and minimal lifecycle-oriented design
============================================================================

This document assesses the existing instrumentation against the
lifecycle-oriented event requirements, proposes a minimal facility, and
plans cleanup.  It does not change production semantics; any instrumentation
change is separate and diagnostic-only.

Existing instrumentation (current branch, rebased SHAs)
-------------------------------------------------------
  1. Drain summary        [EXT2-ORPHAN-DRAIN]  (55dca95cd67)
       head_before, failing entry/inode/err, head_after, head_changed,
       head_before_released, last_released.  Printed only when the walk
       stops early (clean completion returns silently).  Useful for the
       6a/6c forensic reconstruction, but per the new scope it is too
       focused on a presumed stop and is temporary.
  2. Head-changing release [EXT2-ORPHAN-RELEASE] (3663dbf1fa7)
       at the ext2_orphan_unlink head-update point: ino, next, head_before,
       head_after, drain=1/0 + cursor.  Logs EVERY head change (rare but
       not bounded to a recovery), including ordinary workload releases.
  3. Per-entry drain [EXT2-ORPHAN-DRAIN-ENTRY] (4c62a07130c)
       behind runtime sysctl vfs.ext2fs.orphan_diag: pre-vget, after-
       successor, and on-VGET-error per entry.  Detailed, drain-only,
       runtime-toggleable.

Assessment against the required event set
----------------------------------------
Required events:
  - Recovery begins (mount/recovery context + initial head)
  - Entry encountered (inode + current recovery state)
  - Cleanup succeeds (inode + completed operation)
  - Cleanup deferred (inode + precise reason)
  - Cleanup fails (inode, errno, operation)
  - Entry released (inode + whether it was the head)
  - Recovery completes (processed/deferred/failed counts + remaining head)

Mapping:
  - "Recovery begins / completes": NOT currently instrumented.  The
    summary (1) partially covers "completes" only on early stop, not a
    compact success summary (processed/deferred/failed/remaining head).
  - "Entry encountered": the per-entry trace (3) covers this but per-entry
    and by default-off; it is detailed and success-oriented (pre-vget,
    next) rather than a compact state.
  - "Cleanup succeeds/fails/deferred": the SDT orphan_release /
    orphan_release_failed probes (earlier commits, production SDT
    interface) cover success/fail with stage; deferral (busy/open) is
    NOT explicitly labeled distinct from failure in the text output
    (the drain prints "still open, leaving it listed" but there is no
    structured deferred event).
  - "Entry released (inode + was head)": the release trace (2) covers
    head-changing releases but not every release nor a compact
    processed/deferred/failed summary.

Conclusion: the existing diagnostics can be SIMPLIFIED rather than
extended.  The per-entry trace (3) is the most detailed and least
aligned (per-entry success logging by default-off, focused on traversal).
The head-release trace (2) is too broad (every workload head change).
The drain summary (1) is stop-focused.  A smaller facility would emit:
  - one compact recovery summary at start (head) and end
    (processed/deferred/failed/remaining head), and
  - deferred vs failed distinctions with reason, and
  - entry-released-with-was-head,
  while dropping per-entry success logging by default and the
  every-workload-head-release logging.

Proposed minimal facility (do NOT implement yet; audit phase)
-------------------------------------------------------------
Prefer mount-scoped state or an explicit context, not global state that
can conflate concurrent mounts/drains.  The current diag_in_drain /
diag_drain_cursor file-statics are exactly the kind of global state the
requirements warn about (they can associate events across concurrent
mounts/drains).  A minimal design would pass a recovery context struct
through ext2_orphan_drain -> release and emit:
  recovery_begin(head), recovery_end(processed, deferred, failed,
  remaining_head), and per non-success transitions a single line
  (deferred: reason=busy|open; failed: errno, op).  No per-entry success
  logging by default; detailed tracing optional/runtime-toggleable only
  if justified.

Justification per event (kept small):
  - recovery_begin/end: 2 lines per mount/umount recovery; high value.
  - deferred (busy/open) with reason: distinguishes expected deferral
    from failure (required; never label EBUSY as corruption).
  - failed with errno+op: already covered by SDT orphan_release_failed
    (stage) — keep the SDT probe, avoid duplicate text.
  - entry released + was head: the SDT orphan_unlink/orphan_release
    probes already carry this; the text head-release trace is redundant
    and broad -> remove/limit.
  - per-entry success: drop by default; keep only under an opt-in
    detailed trace if ever needed (not for permanent diagnostics).

Recommendation: simplify to a compact recovery summary + deferred/failed
distinction, leverage the existing SDT probes for per-op success/failure,
and REMOVE the temporary per-entry trace, the broad head-release text
trace, and the drain summary (or reduce the summary to the compact
success form).  Do not introduce a new framework.  The file-static
diag_in_drain/diag_drain_cursor should be replaced by mount-scoped or
explicit context if any recovery-summary instrumentation is kept.

Diagnostic cleanup (section 8) — separate commit, after audit
--------------------------------------------------------------
Once the audit has extracted what is needed, remove as a SEPARATE
commit, without altering production orphan handling:
  - remove per-entry trace ([EXT2-ORPHAN-DRAIN-ENTRY]) and the
    orphan_diag sysctl if not justified long-term;
  - remove the broad head-release text trace ([EXT2-ORPHAN-RELEASE]) or
    limit to drain context, replacing with SDT probes where possible;
  - reduce the drain summary ([EXT2-ORPHAN-DRAIN]) to a compact success
    summary or remove if the SDT probes suffice;
  - remove diagnostic-only global state (diag_in_drain,
    diag_drain_cursor) and any sysctl registration tied to temp traces;
  - KEEP the offline parser (ext2fs-orphan-drain-trace.py) and its
    regression test/sample if useful for archived logs, and the forensic
    reports/evidence;
  - do not alter production orphan/reclaim handling during cleanup.
