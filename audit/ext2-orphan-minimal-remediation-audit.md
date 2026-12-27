# ext2fs Orphan Lifecycle — Minimal Remediation Audit

**Status:** Read-only source audit. No source changes.
**Branch:** `ext2-softupdates`
**Audited HEAD:** `ddb2e720dbf7a82dd87e8874742f2101049958e9`
**Scope:** Existing on-disk orphan chain and its add, unlink, release, inactive, reclaim, and unmount paths. This is not a proposal to replace the chain.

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

**Minimal direction:** distinguish “chain is empty / complete valid traversal proves absence” from “chain could not be trusted or traversed.” Only the former may permit release to continue without a detach. A recursion/busy condition must be an error, not success.

### 2.3 Concurrent non-head unlink needs revalidation

The non-head walk obtains predecessor vnodes with `VFS_VGET(LK_NOWAIT)`, reads their `i_dtime`, and drops each vnode before obtaining the next (`322-383`). This avoids holding multiple vnode locks, but means the chain can change while the walk is in progress.

A concrete race is possible when one unlink removes a predecessor after the other walk has read its old successor. The second walk can then visit a detached/reused inode number and conclude that its target is absent even though the target remains reachable through the updated chain.

A mount-wide sleepable lock cannot simply be held across this walk: it would be held while acquiring vnode locks, contrary to the vnode-to-mount-lock order used by the callers.

**Minimal direction:** use a short serialized commit with revalidation, not a lock held across `VFS_VGET()`. A small per-mount chain generation (or equivalent retry token) can be sampled before traversal and checked again while holding the serialization lock and the predecessor vnode at the splice point. If it changed, restart the walk. Every successful chain mutation must advance the generation. The precise lock and retry protocol still needs a focused design before implementation.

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

Crash-state rationale:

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

## 3. Minimal remediation sequence

1. **Fix release ordering first.** Keep `i_mode` nonzero until chain detach succeeds. Preserve the existing synchronous inode update and inode-number-free ordering.
2. **Fix release error handling.** Propagate unsafe xattr errors. Ensure only a proven empty chain or a complete valid traversal proving absence maps to `ENOENT`. A recursion/busy condition must not return success.
3. **Make add serialization and publication order correct.** Serialize competing adds; persist the inode's successor link before publishing the new head. Define idempotent retry behavior after each write error.
4. **Make unlink commits retry-safe.** Revalidate the predecessor/head at the splice point and detect a chain mutation that occurred during the unlocked traversal. Do not hold a sleepable chain lock across `VFS_VGET()`.
5. **Revisit unmount clean-state policy.** If the drain stops with a non-empty chain, do not silently mark the filesystem clean without a deliberate, verified recovery policy.

No new in-core orphan list or generic transaction manager is proposed.

## 4. Explicit non-goals

- No in-core TAILQ or orphan-entry allocation.
- No vnode holds or stored vnode pointers.
- No new on-disk format.
- No asynchronous write enablement.
- No unrelated ext2 allocator, extent, or directory refactoring.

## 5. Validation required after implementation

Static review must cover:
- concurrent additions;
- head and non-head detach;
- concurrent detach of adjacent entries;
- failed inode write, failed superblock write, and failed predecessor write;
- retry after each partial release stage;
- a zero-link inode that was never added to the chain;
- rmdir and rename-over-directory;
- reclaim after inactive failure;
- unmount with an orphan that cannot be released.

Runtime validation remains a separate phase on FreeBSD with DIAGNOSTIC and witness enabled. This audit makes no build or runtime claim.
