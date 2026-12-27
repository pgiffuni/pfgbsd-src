# ext2fs Orphan Lifecycle — Minimal Remediation Audit

**Status:** Source audit and revised minimal-remediation plan. No kernel source changes.
**Branch:** `ext2-softupdates`
**Audited source baseline:** `ddb2e720dbf7a82dd87e8874742f2101049958e9`
**Plan revision:** incorporates external review findings on stale recursion flags, orphan membership, tail inode decoding, and `EBUSY` progress.
**Scope:** Existing on-disk orphan chain and its add, unlink, release, inactive, reclaim, and unmount paths. This is not yet a proposal to replace the chain.

## 1. Direction

Keep the existing ext2 orphan representation:

- superblock `e3fs_last_orphan` is the head;
- each inode's `i_dtime` names the next entry;
- no in-core mirror, entry objects, vnode holds, or new recovery subsystem.

The governing safety rule remains: **do not return an inode number to the allocator while the persistent chain may still reference it.**

The most valuable simplification is to avoid making an inode zero-mode while it is still on the chain. That removes the reason a normal `VFS_VGET()` cannot reconstruct an orphan predecessor. This change is promising, but must be paired with retry-safe chain updates and correct error classification; it is not sufficient by itself.

## 2. Source findings

### 2.1 Add: the write ordering is only partially implemented

`ext2_orphan_add()` (`ext2_orphan.c:163-217`):

1. Reads the current head under `EXT2_LOCK` (`180-182`).
2. Sets the new inode's `i_dtime` and changes the in-memory superblock head under the lock (`194-198`).
3. Writes the inode synchronously (`208-210`).
4. Writes the superblock synchronously (`212-216`).

The on-disk write order is inode then superblock, which is the correct crash order. But the in-memory head is published before the inode write, and the lock is released before either I/O operation.

Consequences:

- Two concurrent additions can read the same previous head and publish competing heads. The last superblock write can orphan the other addition from the chain.
- A failed inode write leaves the new head installed in memory. A later superblock update can publish a head whose predecessor link was not successfully written.
- The `prev == ip->i_number` fast path (`183-184`) reports success without ensuring that the inode link and superblock head were successfully written by an earlier attempt.

**Minimal direction:** serialize the add transaction, write the inode link before publishing the in-memory superblock head, then write the superblock. The retry path for an already-current head must ensure the intended superblock state is actually written. Do not simply roll back state after an ambiguous superblock write.

### 2.2 Unlink: failed writes leave the in-memory chain changed

`ext2_orphan_unlink()` (`ext2_orphan.c:259-397`):

- Head removal changes `e3fs_last_orphan` under `EXT2_LOCK` (`295-298`) and only then calls `ext2_sbupdate()` (`300`).
- Non-head removal changes the predecessor's `i_dtime` (`338-341`) and then calls `ext2_update()`.

Neither path restores or otherwise reconciles the in-memory link if the write reports an error. The caller, `ext2_orphan_release()`, returns on such an error (`581-586`), but a later retry traverses the already-modified in-memory chain. It can fail to find the inode and mistake it for an inode that was never listed.

There are two additional error-classification problems:

- The recursion guard returns success when `IN_ORPHAN_UNLINK` is already set (`278-280`). The release caller interprets success as permission to continue clearing the inode and freeing its number. The guard must not make an uncompleted detach look successful.
- `ENOENT` is used both for a genuinely empty chain (`286-289`) and for invalid or incomplete traversal outcomes (`307-310`, and the initial `ENOENT` result at `334`). Release treats every `ENOENT` as proof that the inode was never listed (`578-586`). A corrupt or untraversable non-empty chain must not be treated as a successful absence check.

**Minimal direction:** distinguish “chain is empty / complete valid traversal proves absence” from “chain could not be trusted or traversed.” Only the former may permit release to continue without a detach. A recursion/busy condition must not be reported as successful detach.

There is a separate lifecycle defect: the walk sets `IN_ORPHAN_UNLINK` on predecessor inodes (`331`, `382`), while `ext2_inactive()` skips release when that flag is present (`ext2_inode.c:647-649`). Changing the guard's return value at `278-280` does not clear flags already left on predecessors and does not prevent those inodes from being silently skipped later. Audit every set/test/clear path and every early return. The recursion-prevention mechanism must not suppress a predecessor's eventual release; the fix must also ensure that an inactive attempt skipped during an active walk is not lost permanently.

### 2.3 Concurrent non-head unlink needs revalidation

The non-head walk obtains predecessor vnodes with `VFS_VGET(LK_NOWAIT)`, reads their `i_dtime`, and drops each vnode before obtaining the next (`322-383`). This avoids holding multiple vnode locks, but means the chain can change while the walk is in progress.

A concrete race is possible when one unlink removes a predecessor after the other walk has read its old successor. The second walk can then visit a detached/reused inode number and conclude that its target is absent even though the target remains reachable through the updated chain.

A mount-wide sleepable lock cannot simply be held across this walk: it would be held while acquiring vnode locks, contrary to the vnode-to-mount-lock order used by the callers.

**Minimal direction:** use a short serialized commit with revalidation, not a lock held across `VFS_VGET()`. A small per-mount chain generation (or equivalent retry token) can be sampled before traversal and checked again while holding the serialization lock and the predecessor vnode at the splice point. If it changed, restart the walk. Every successful chain mutation must advance the generation. The precise lock and retry protocol still needs a focused design before implementation.

A generation check does not solve `VFS_VGET(LK_NOWAIT)` returning `EBUSY` for a locked predecessor. The current behavior can still abort release and leave the orphan outstanding. Treat `EBUSY` as a transient inability to inspect that vnode, not as proof of absence or corruption. The proposed first approach is a bounded drop-and-restart of the whole traversal, with no chain lock held while waiting/retrying. Exhaustion must leave the inode allocated and recoverable and must arrange a later retry; it must never be converted to successful unlink. This is a bounded-progress mitigation, not a guarantee under sustained contention.

### 2.4 Release: zero-mode is written before detach

`ext2_orphan_release()` (`ext2_orphan.c:475-626`):

- Truncates the inode (`492-531`).
- Frees extended attributes (`534-539`).
- Saves the mode and sets `i_mode = 0` (`541-552`).
- Writes the inode while it is still linked (`563-568`).
- Detaches it from the chain (`581-587`).
- Clears `i_dtime`, writes again, then frees the inode number (`589-613`).

This creates the zero-mode-on-chain state. A later predecessor walk can encounter the zero-mode inode, and `VFS_VGET()` cannot reconstruct it as a normal inode.

**Promising minimal correction:** after truncation and successful xattr handling, write the emptied inode while retaining its original nonzero mode and its chain link. Detach it. Only after detach succeeds should the code clear the mode and `i_dtime`, write the final slot, and call `ext2_vfree()`.

**Important tail exception:** this ordering alone does not make every linked inode reconstructible. For the tail, both `i_nlink` and `i_dtime` can be zero. `ext2_ei2i()` then decodes the inode mode as zero regardless of the nonzero `i_mode` written to disk. Thus the first crash-state row below is not valid for that tail case until inode loading is fixed. Before relying on the reordered release, inspect the raw inode decode and `ext2_vget()` path and add a safe way to distinguish an allocated orphan inode from a genuinely free inode. An inode-bitmap check is a candidate, but it must use the filesystem's allocation synchronization and must not accept a concurrently freed or reused inode as an orphan. Update the recovery table and tests for both non-tail and tail entries.

Crash-state rationale (valid only after the tail-loading correction):

| Interruption point | Persistent state | Recovery consequence |
|---|---|---|
| Before detach | Empty, allocated, nonzero-mode inode still on chain | Ordinary orphan recovery can obtain it |
| After detach, before final slot clear | Empty, allocated, nonzero-mode inode no longer on chain | fsck can reclaim an unreferenced allocated inode |
| After final zero-mode slot write, before bitmap free | Zero-mode, allocated, detached inode | fsck can reclaim it; it is no longer a chain blocker |
| After bitmap free | Empty slot and free inode bit | Normal completed release |

This removes the zero-mode predecessor problem without a separate zero-mode entry representation. It does **not** excuse unsafe handling of detach errors or uncertain writes.

### 2.5 Extended-attribute errors are currently mishandled

The return from `ext2_extattr_free()` is assigned to `error` at `534`, but only `ENXIO` is logged; all errors are then ignored and release continues.

The helper at `ext2_extattr.c:1226-1285` can return errors from reading/validating the xattr block and from updating the inode. In particular, a non-`ENXIO` failure can leave `i_facl` or the xattr allocation in an incomplete state while release proceeds toward freeing the inode number.

**Minimal direction:** classify every return from `ext2_extattr_free()`. Do not continue to detach/free the inode after an error unless the helper's documented partial-completion state is proven safe and retryable. This should be handled as part of release correctness, not hidden by the zero-mode change.

### 2.6 Inactive, reclaim, and unmount

- `ext2_inactive()` (`ext2_inode.c:635-703`) retains a zero-link vnode after release failure and avoids recycling an unreleased zero-mode inode.
- `ext2_reclaim()` (`ext2_inode.c:710-786`) makes a last-chance release attempt, but discards the in-core inode even if that attempt fails. This is survivable only if the on-disk inode remains reconstructible or is already detached and safely left for fsck. Keeping the mode nonzero until detach materially improves that property.
- `ext2_unmount()` drains the chain before `ext2_flushfiles()` (`ext2_vfsops.c:1019-1045`). A drain failure is logged and the unmount currently proceeds toward flushing and marking the filesystem clean. That policy deserves a separate check: a non-empty chain after a failed drain must not be silently represented as a clean filesystem.
- The previous Phase A.8 concern about `vlrureclaim()` holding `vnode_list_mtx` through `vgonel()` was incorrect for this source. `vlrureclaim()` drops `vnode_list_mtx` at `vfs_subr.c:1318` before calling `vgonel()` at `1341`; `VOP_RECLAIM()` is later called by `vgonel()` at `4514`. Do not build lock restrictions on the earlier mistaken premise.

### 2.7 rmdir

`ext2_rmdir()` removes the directory entry, sets the target link count to zero, and calls `ext2_truncate(..., IO_SYNC, ...)` (`ext2_vnops.c:1491-1509`). It does not explicitly call `ext2_orphan_maybe_add()` for the target directory.

The inspected path does not by itself prove a leak: unlike an open, unlinked regular file, the directory is synchronously truncated as part of rmdir. Keep this as a caller/lifetime verification item, not an assumed defect or a reason to add another orphan-list mechanism.

## 3. Revised minimal remediation sequence

Implement and validate these stages in order. Do not combine them into one large change; each stage has a correctness gate.

1. **Fix the `IN_ORPHAN_UNLINK` lifecycle and recursion handling.** Audit all predecessor flag set/test/clear paths and error exits. A stale predecessor flag must not make `ext2_inactive()` skip release indefinitely. Prevent recursive unlink without treating an in-progress unlink as successful detach. Verify that an inactive attempt deferred during traversal has a guaranteed retry path.
2. **Add explicit in-core orphan membership.** Introduce a minimal per-inode membership flag (not a list or entry object). Set it when an inode is successfully added to the persistent chain; reconstruct/set it for each successfully traversed member during mount-time drain; clear it only after successful detach. An inode not marked as a member must not walk the chain during release. Define how add failures and ambiguous writes reconcile the flag with the in-memory and on-disk head; do not publish membership prematurely. Verify that the flag is initialized correctly for newly allocated/reused inodes and cannot survive inode reuse.
3. **Fix tail inode loading, then reorder release.** Correct the `i_nlink == 0 && i_dtime == 0` tail case so an allocated orphan can be reconstructed, using a synchronized allocation-state test or another source-proven discriminator. Then retain nonzero `i_mode` until detach succeeds, clear mode/link metadata only afterward, and free the inode number last. Rebuild the crash-state table for head, non-head, and tail cases.
4. **Serialize add and unlink, with failure-aware publication.** Serialize competing chain mutations. Persist an inode's successor link before publishing the new head. Make head and predecessor splice updates retry-safe, and distinguish definite failure from ambiguous synchronous-write outcomes. Do not blindly roll back in-memory state when a write may have reached disk.
5. **Handle `EBUSY` with bounded drop-and-restart.** On a busy predecessor, release all vnode/chain locks, restart traversal from the head, and bound retries. Revalidate the generation/chain state at the splice point. Retry exhaustion must leave the target allocated and recoverable and must lead to a later retry, never false success. Measure whether this remains viable under stress; if `(16)` messages persist after membership filtering and bounded retries, stop and reassess the predecessor-walk design rather than expanding retry counts indefinitely.
6. **Revisit unmount clean-state policy.** If drain stops with a non-empty chain, do not silently mark the filesystem clean without a deliberate, verified recovery policy.

No in-core TAILQ, stored vnode pointers, vnode holds, or generic transaction manager is proposed by this minimal plan. The membership flag is only a per-inode indication that the existing on-disk chain contains that inode.

## 4. Explicit non-goals

- No in-core TAILQ or orphan-entry allocation.
- No vnode holds or stored vnode pointers.
- No new on-disk format.
- No asynchronous write enablement.
- No unrelated ext2 allocator, extent, or directory refactoring.

## 5. Validation required after implementation

Static review must cover:
- every `IN_ORPHAN_UNLINK` set/test/clear and all predecessor-walk exits; prove no stale flag can permanently suppress inactive release;
- membership flag initialization, add publication, drain reconstruction, successful detach clearing, inode reuse, and failure/ambiguous-write paths;
- concurrent additions;
- head, non-head, and tail detach, including the tail with both `i_nlink == 0` and `i_dtime == 0`;
- raw inode decode and `ext2_vget()` behavior for allocated versus free zero-link/zero-dtime inodes;
- concurrent detach of adjacent entries;
- failed inode write, failed superblock write, failed predecessor write, and xattr helper partial-completion errors;
- `VFS_VGET(LK_NOWAIT)` returning `EBUSY`, bounded restart, retry exhaustion, and later retry;
- retry after each partial release stage;
- ordinary zero-link files and `rmdir` targets that were never added to the chain (they must not perform a chain walk solely to establish absence);
- `rm a; rm b` as a focused consecutive-deletion regression test;
- rmdir and rename-over-directory;
- reclaim after inactive failure;
- unmount with an orphan that cannot be released.

Runtime validation remains a separate phase on FreeBSD with DIAGNOSTIC and witness enabled. Add an `ext2fs.sh` run with `df -i` logging before/after each test and after cleanup, alongside block-space (`df`) logging. Exercise the focused `rm a; rm b` case and the relevant ext2fs stress tests under concurrent activity. Record inode and block counts so inode leaks are visible even when block counts look normal. Static review alone is not acceptance. This audit makes no build or runtime claim.
