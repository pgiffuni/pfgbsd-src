/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026, Pedro Giffuni
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
/*
 * ext2 orphan list.
 *
 * When the last link to a file goes away while the file is still open,
 * the inode cannot be freed: the file is still being read and written
 * through, and its blocks are still its own.  The inode is put on an
 * orphan list instead, so that if the system crashes before the file is
 * closed and the inode reclaimed, the blocks and the inode can be found
 * again without scanning the whole inode table.
 *
 * The list is the one ext2 already provides for this purpose and uses no
 * storage of its own:
 *
 *	s_last_orphan	(superblock)	first inode on the list
 *	i_dtime		(inode)		the previous entry, 0 at the tail
 *
 * Each orphan is therefore reachable from the superblock through the
 * inodes it links.  Nothing else is recorded, and nothing needs to be:
 * a crash mid-unlink leaves exactly this structure behind, because the
 * inode write and the superblock write are ordered so that the head is
 * never published before the inode that carries the linkage.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/sdt.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <sys/endian.h>

#include <fs/ext2fs/fs.h>
#include <fs/ext2fs/inode.h>
#include <fs/ext2fs/ext2_mount.h>
#include <fs/ext2fs/ext2fs.h>
#include <fs/ext2fs/ext2_dinode.h>
#include <fs/ext2fs/ext2_extattr.h>
#include <fs/ext2fs/ext2_extern.h>
#include <fs/ext2fs/ext2_softdep.h>

SDT_PROVIDER_DECLARE(ext2fs);

/*
 * SDT probes for the orphan list: state transitions only, no
 * arbitrary sites, stable arguments (ino_t, not pointers).
 * Fired outside the EXT2_LOCK critical sections that mutate the
 * list wherever the transition is already complete, so a probe
 * failure cannot affect correctness; if a probe must sit inside
 * a critical section to report a consistent chain, that is
 * documented at the call site.  Observational only: nothing in
 * the code path depends on them being enabled.
 *
 *  orphan_add:      inode, predecessor, successor (the new head)
 *  orphan_unlink:   inode, predecessor, successor; fired after the
 *                  chain splice is written, i.e. the inode has been
 *                  detached from the chain
 *  orphan_release:  inode, mode, links; fired after ext2_vfree()
 *                  completes, i.e. after the chain detach AND the
 *                  bitmap free, so it is the END of a release, not
 *                  its start -- do not read it as "release began"
 *  orphan_release_failed: inode, error, stage (1=truncate,
 *                  2=slot update, 3=chain unlink, 4=dtime update,
 *                  5=bitmap free)
 *  orphan_drain_stop: stopping inode, error (-1 if a release
 *                  failed, else 0), reason (2=stopped early)
 *
 *  These are completed-operation events, not start events.  Note
 *  the distinct lifecycle transitions they track: detach from the
 *  orphan chain (orphan_unlink), free of the bitmap allocation
 *  (orphan_release, after ext2_vfree), and vnode reclamation
 *  (inode:reclaim, in ext2_inode.c) are three separate events; a
 *  given inode may be detached and have its number freed without
 *  the vnode ever being reclaimed, or reclaimed without a clean
 *  release, so consumers must not infer one from another.
 */
SDT_PROBE_DEFINE3(ext2fs, , orphan, orphan_add,
    "ino_t", "uint32_t", "uint32_t");
SDT_PROBE_DEFINE3(ext2fs, , orphan, orphan_unlink,
    "ino_t", "uint32_t", "uint32_t");
SDT_PROBE_DEFINE3(ext2fs, , orphan, orphan_release,
    "ino_t", "uint32_t", "uint16_t");
SDT_PROBE_DEFINE3(ext2fs, , orphan, orphan_release_failed,
    "ino_t", "int", "uint32_t");
SDT_PROBE_DEFINE3(ext2fs, , orphan, orphan_drain_stop,
    "ino_t", "int", "uint32_t");

/*
 * Runtime toggle for the per-entry orphan drain trace
 * ([EXT2-ORPHAN-DRAIN-ENTRY]).  Default off; enable for a short
 * reproduction to record the drain's exact traversal sequence (entry,
 * inode, successor or VGET error) to correlate with the
 * [EXT2-ORPHAN-RELEASE] head trace.  No effect on behavior when 0.
 */
static int orphan_diag = 0;
SYSCTL_DECL(_vfs_ext2fs);
SYSCTL_INT(_vfs_ext2fs, OID_AUTO, orphan_diag, CTLFLAG_RW, &orphan_diag, 0,
    "Trace each orphan-drain entry/inode/successor");

/*
 * Diagnostic-only state for the [EXT2-ORPHAN-RELEASE] head trace: is a
 * drain currently running, and what is its local cursor?  Set/cleared by
 * ext2_orphan_drain() around its release loop, read by
 * ext2_orphan_unlink() when it updates the head.  Not part of the
 * algorithm; no behavior depends on these values.
 */
static int	diag_in_drain;
static uint32_t diag_drain_cursor;

/*
 * Hard ceiling on the number of entries walked before a chain is declared
 * corrupt.  A well-formed list cannot be longer than the inode table, so
 * anything at or above this is a symptom rather than a filesystem state.
 */
#define	EXT2_ORPHAN_WALK_MAX	1048576

static uint64_t ext2_orphan_ninodes(struct m_ext2fs *fs);
static int ext2_orphan_valid(struct m_ext2fs *fs, uint32_t ino);
static int ext2_orphan_unlink(struct inode *ip, uint32_t next);
void ext2_orphan_drain(struct ext2mount *ump, const char *context);
void ext2_orphan_recovery(struct ext2mount *ump);

/*
 * Total number of inode slots in the filesystem.  Used both to bound the
 * walk and to reject inode numbers that cannot exist.
 */
static uint64_t
ext2_orphan_ninodes(struct m_ext2fs *fs)
{

	return ((uint64_t)fs->e2fs_ipg * fs->e2fs_gcount);
}

/*
 * Whether an inode number can appear in the chain.  Zero is the list
 * terminator and is checked separately by callers.
 */
static int
ext2_orphan_valid(struct m_ext2fs *fs, uint32_t ino)
{
	uint64_t max = ext2_orphan_ninodes(fs);

	if (ino < EXT2_ROOTINO || (uint64_t)ino > max)
		return (0);
	if (ino < EXT2_FIRST_INO(fs) && ino != EXT2_ROOTINO)
		return (0);
	return (1);
}

/*
 * Add an inode to the orphan list.
 *
 * The inode keeps its blocks and its link count of zero; it is simply no
 * longer reachable from a directory, which is what makes it an orphan and
 * what this list records.
 *
 * Called with the vnode locked for write.  Returns 0 on success.
 */
int
ext2_orphan_add(struct inode *ip)
{
	struct m_ext2fs *fs;
	struct ext2mount *ump;
	uint32_t prev;
	int error;

	fs = ip->i_e2fs;
	ump = ip->i_ump;

	if (fs->e2fs_ronly)
		return (0);
	if (ip->i_nlink > 0)
		return (0);

	EXT2_CRASH(EXT2_CRASH_IN_ORPHAN_ADD);
	EXT2_LOCK(ump);
	prev = le32toh(fs->e2fs->e3fs_last_orphan);
	EXT2_UNLOCK(ump);
	if (prev == ip->i_number)
		return (0);
	if (prev != 0 && !ext2_orphan_valid(fs, prev)) {
		/*
		 * Publishing onto a chain we cannot trust would extend
		 * garbage.  Leave the filesystem as it is; the inode stays
		 * allocated, which costs space rather than correctness.
		 */
		return (EINVAL);
	}

	EXT2_LOCK(ump);
	ip->i_dtime = prev;
	ip->i_flag |= IN_CHANGE;
	fs->e2fs->e3fs_last_orphan = htole32(ip->i_number);
	EXT2_UNLOCK(ump);

	/*
	 * The linkage lives in the inode, the head lives in the superblock.
	 * Write the inode first: the reverse order would publish a head
	 * pointing at an inode whose predecessor has not reached the disk,
	 * and recovery would follow a link that is not there yet.  This way
	 * an interruption leaves an inode that is allocated and orphaned
	 * but not yet listed, which fsck reclaims.
	 */
	error = ext2_update(ip->i_vnode, 1);
	if (error)
		return (error);

	error = ext2_sbupdate(ump, MNT_WAIT);
	EXT2_CRASH(EXT2_CRASH_AFTER_ORPHAN_ADD);
	SDT_PROBE3(ext2fs, , orphan, orphan_add,
	    ip->i_number, prev, ip->i_number);
	return (error);
}

/*
 * Record an inode that has just lost its last link while still open.
 *
 * Every path that drops a link count routes through here, so that
 * unlink, rename replacing a name, and rename moving a directory out of
 * another one all leave the same record behind.  Inodes that are not
 * open are ignored: they are about to be reclaimed through
 * ext2_inactive(), which frees them in the normal course of events.
 */
void
ext2_orphan_maybe_add(struct inode *ip)
{
	int error;

	if (ip->i_nlink != 0 || ip->i_vnode == NULL)
		return;
	if (ip->i_vnode->v_usecount == 0)
		return;

	error = ext2_orphan_add(ip);
	if (error != 0) {
		/*
		 * The name is already gone, so this cannot be reported as a
		 * failed operation.  The inode stays allocated and
		 * unreachable, which costs space rather than correctness.
		 */
		printf("ext2fs: %s: could not add unlinked inode %lu to "
		    "the orphan list (%d)\n", ip->i_e2fs->e2fs_fsmnt,
		    (u_long)ip->i_number, error);
	}
}

/*
 * Detach an inode from the orphan chain, splicing 'next' into the slot
 * the inode occupied.
 *
 * The chain is updated before the caller's own i_dtime is cleared.  If the
 * clear were durable first, a crash would leave the chain terminating at
 * this inode and everything behind it unreachable.
 */
static int
ext2_orphan_unlink(struct inode *ip, uint32_t next)
{
	struct m_ext2fs *fs;
	struct ext2mount *ump;
	struct vnode *pvp;
	struct inode *pip;
	uint64_t bound;
	uint32_t cur;
	int error;

	fs = ip->i_e2fs;
	ump = ip->i_ump;

	/*
	 * Guard against recursive entry via vput_final() -> ext2_inactive()
	 * -> ext2_orphan_release() -> ext2_orphan_unlink().  The orphan list
	 * unlink must not be re-entered for the same inode.
	 */
	if (ip->i_flag & IN_ORPHAN_UNLINK)
		return (0);
	ip->i_flag |= IN_ORPHAN_UNLINK;

	EXT2_LOCK(ump);
	cur = le32toh(fs->e2fs->e3fs_last_orphan);
	EXT2_UNLOCK(ump);

	if (cur == 0) {
		ip->i_flag &= ~IN_ORPHAN_UNLINK;
		return (ENOENT);
	}

	/*
	 * If this inode is the head, the superblock holds the linkage and
	 * no inode has to be searched.
	 */
	if (cur == ip->i_number) {
		EXT2_LOCK(ump);
		fs->e2fs->e3fs_last_orphan = htole32(next);
		EXT2_UNLOCK(ump);
		/*
		 * Diagnostic-only: log every head-changing release, tagged
		 * with the drain context when the unlink happens during a
		 * drain and the released inode is (or relates to) the
		 * drain's cursor, so releases can be correlated with the
		 * drain's entry sequence.
		 */
		if (diag_in_drain && (ip->i_number == diag_drain_cursor ||
		    next == diag_drain_cursor))
			printf("[EXT2-ORPHAN-RELEASE] ino=%u next=%u "
			    "head_before=%u is_head=1 head_after=%u "
			    "drain=1 cursor=%u\n",
			    (uint32_t)ip->i_number, next, cur, next,
			    diag_drain_cursor);
		else
			printf("[EXT2-ORPHAN-RELEASE] ino=%u next=%u "
			    "head_before=%u is_head=1 head_after=%u "
			    "drain=0\n",
			    (uint32_t)ip->i_number, next, cur, next);
		ip->i_flag &= ~IN_ORPHAN_UNLINK;
		error = ext2_sbupdate(ump, MNT_WAIT);
		if (error == 0)
			SDT_PROBE3(ext2fs, , orphan, orphan_unlink,
			    ip->i_number, next, 0);
		return (error);
	}

	if (!ext2_orphan_valid(fs, cur)) {
		ip->i_flag &= ~IN_ORPHAN_UNLINK;
		return (ENOENT);
	}

	/*
	 * Otherwise some earlier inode names this one, and that inode has
	 * to be found and rewritten.  Walk from the head.  The list is
	 * short in practice and this is not a hot path, so the walk is
	 * bounded by the inode table rather than maintained incrementally.
	 */
	bound = ext2_orphan_ninodes(fs);
	if (bound > EXT2_ORPHAN_WALK_MAX)
		bound = EXT2_ORPHAN_WALK_MAX;

	error = VFS_VGET(ump->um_mountp, cur, LK_EXCLUSIVE | LK_NOWAIT, &pvp);
	if (error) {
		ip->i_flag &= ~IN_ORPHAN_UNLINK;
		return (error);
	}
	/*
	 * Mark the vnode as being processed to suppress recursive
	 * orphan cleanup via ext2_inactive().
	 */
	VTOI(pvp)->i_flag |= IN_ORPHAN_UNLINK;
	pip = VTOI(pvp);

	error = ENOENT;
	for (uint64_t i = 0; i < bound && pvp != NULL; i++) {
		uint32_t nxt = pip->i_dtime;

		if (nxt == ip->i_number) {
			pip->i_dtime = next;
			pip->i_flag |= IN_CHANGE;
			error = ext2_update(pvp, 1);
			if (error == 0)
				SDT_PROBE3(ext2fs, , orphan, orphan_unlink,
				    ip->i_number, nxt, next);
			break;
		}
		if (nxt == 0 || !ext2_orphan_valid(fs, nxt))
			break;

		cur = nxt;
		/*
		 * Release current vnode.  The IN_ORPHAN_UNLINK flag on the
		 * inode prevents ext2_inactive() from recursively invoking
		 * ext2_orphan_unlink().  ext2_inactive() will clear the flag
		 * when it checks for it.
		 */
		vput(pvp);
		pvp = NULL;
		/*
		 * Use LK_NOWAIT to avoid blocking on a vnode we might already
		 * hold locked (e.g., due to a cycle in the orphan chain or
		 * because we're re-locking a directory from ext2_rmdir()).
		 * If the vnode is busy, the chain is corrupt or we're
		 * re-entering; return an error rather than silently skipping.
		 */
		error = VFS_VGET(ump->um_mountp, cur, LK_EXCLUSIVE | LK_NOWAIT, &pvp);
		if (error == EBUSY) {
			/*
			 * The vnode is already locked by us (recursion on a
			 * cycle or concurrent re-lock).  Cannot proceed safely;
			 * return an error rather than silently skipping.
			 */
			error = EBUSY;
			break;
		}
		if (error)
			break;
		/*
		 * Mark the vnode as being processed to suppress recursive
		 * orphan cleanup via ext2_inactive().
		 */
		VTOI(pvp)->i_flag |= IN_ORPHAN_UNLINK;
		pip = VTOI(pvp);
	}
	if (pvp != NULL) {
		/*
		 * The IN_ORPHAN_UNLINK flag on the final traversal vnode must
		 * remain set when we call vput().  ext2_inactive() will see
		 * the flag, suppress recursive orphan cleanup, and clear it
		 * before returning.  Do NOT clear it here.
		 */
		vput(pvp);
	}

	ip->i_flag &= ~IN_ORPHAN_UNLINK;
	return (error);
}

/*
 * Whether the inode bitmap still marks this inode allocated.
 * Returns 1 if allocated, 0 if free, -1 on read error.  A
 * zero-mode inode reached through ext2_vget (ESTALE) normally has
 * its bit clear already; a retained inode whose release failed
 * part-way (see ext2_inactive) has it set, and freeing the in-core
 * inode without freeing the number strands the allocation.
 */
int
ext2_inode_bitmap_allocated(struct inode *ip)
{
	struct m_ext2fs *fs;
	struct buf *bp;
	int cg, error;

	fs = ip->i_e2fs;
	if (fs == NULL || ip->i_number == 0)
		return (-1);
	cg = ino_to_cg(fs, ip->i_number);
	error = bread(ip->i_devvp,
	    fsbtodb(fs, e2fs_gd_get_i_bitmap(&fs->e2fs_gd[cg])),
	    (int)fs->e2fs_bsize, NOCRED, &bp);
	if (error != 0)
		return (-1);
	error = !isclr((char *)bp->b_data,
	    (ip->i_number - 1) % fs->e2fs_ipg);
	brelse(bp);
	return (error);
}

/*
 * Release an inode whose last link is gone.
 *
 * The inode is truncated, detached from the orphan list if it is on it,
 * and its number returned to the allocator.  Called with the vnode locked
 * for write; on success the inode may not be referenced again.
 *
 * Ordering, all of it synchronous:
 *
 *	truncate			blocks go back to the bitmap
 *	write the emptied inode		the directory can no longer reach it
 *	rewrite chain or superblock	no on-disk record names it
 *	ext2_vfree()			the number may be reused
 *
 * Freeing the number before the emptied inode is on disk would let a crash
 * hand the number to a new inode while the old one's blocks are still
 * described by the old contents of that slot.
 */
int
ext2_orphan_release(struct inode *ip)
{
	struct m_ext2fs *fs;
	struct vnode *vp;
	uint32_t next;
	int mode, error;

	fs = ip->i_e2fs;
	vp = ip->i_vnode;
	next = ip->i_dtime;

	if (ip->i_nlink > 0)
		return (0);
	if (fs->e2fs_ronly)
		return (0);

	EXT2_CRASH(EXT2_CRASH_IN_ORPHAN_TRUNC);
	error = ext2_truncate(vp, 0, 0, NOCRED, curthread);
	if (error == ENXIO) {
		/*
		 * The vnode's buffers are already invalidated (dead
		 * bufobj): release reached us from reclaim, which
		 * vgonel invokes after vinvalbuf.  File block buffers
		 * can no longer be bread, so the blocks cannot be
		 * freed here -- but the device-vnode steps below
		 * (slot update, chain detach, number free) still
		 * work, and recovering the inode number beats
		 * leaking the inode with its blocks.  The leaked
		 * block bits are consistent (superblock, group and
		 * bitmap agree) and fsck-reclaimable.  ext2fs6a
		 * inode 219080 died exactly here: 70k blocks512
		 * still allocated, mode intact, release aborted.
		 * A genuinely dead device fails the steps below
		 * instead, so this tolerance cannot mask it.
		 *
		 * Scoping: the tolerance applies only to this
		 * truncate step, never to the device-vnode steps
		 * below (both ext2_update calls, chain unlink and
		 * ext2_vfree all still return their errors,
		 * ENXIO included, aborting the release with the
		 * number still allocated).  ENXIO here has one
		 * realistic source -- a dead file bufobj, i.e.
		 * reclaim after vgonel -- because with a live
		 * vnode a truncate bread failure is a device
		 * error, surfaced as EIO, which still aborts.
		 * (BO_DEAD would say the same thing but is
		 * documented as maintained only with INVARIANTS,
		 * so it must not gate this.)
		 */
		printf("ext2fs: %s: inode %ju: cannot free blocks "
		    "at release (ENXIO, buffers gone); blocks "
		    "will leak\n", fs->e2fs_fsmnt,
		    (uintmax_t)ip->i_number);
	} else if (error) {
		SDT_PROBE3(ext2fs, , orphan, orphan_release_failed,
		    ip->i_number, error, 1);	/* truncate */
		return (error);
	}

	error = ext2_extattr_free(ip);
	if (error == ENXIO)
		printf("ext2fs: %s: inode %ju: cannot free xattr "
		    "blocks at release (ENXIO, buffers gone); "
		    "blocks will leak\n", fs->e2fs_fsmnt,
		    (uintmax_t)ip->i_number);

	ip->i_rdev = 0;
	mode = ip->i_mode;
	/*
	 * On a retry after a part-way failure, ip->i_mode was already
	 * zeroed by the first attempt; recover the type from the
	 * retained vnode so ext2_vfree still accounts a directory
	 * inode correctly.
	 */
	if (mode == 0)
		mode = VTTOIF(vp->v_type);
	ip->i_mode = 0;
	ip->i_flag |= IN_CHANGE | IN_UPDATE;

	/*
	 * The emptied inode must reach the disk before its number is
	 * returned to the allocator.  The other order lets a crash hand
	 * the number to a new inode while the old slot still describes
	 * blocks that have already been freed.
	 *
	 * i_dtime is deliberately left alone for now, so that the inode is
	 * still recognisable as the list entry until it is detached.
	 */
	error = ext2_update(vp, 1);
	if (error) {
		SDT_PROBE3(ext2fs, , orphan, orphan_release_failed,
		    ip->i_number, error, 2);	/* slot update */
		return (error);
	}

	/*
	 * Detach before clearing i_dtime.  Clearing it first would, on a
	 * crash, leave the head pointing at an inode whose successor has
	 * just become zero, stranding every orphan behind it.  Detaching
	 * first means an interruption leaves this inode listed but already
	 * empty, which the next pass reclaims without freeing anything
	 * twice.
	 *
	 * ENOENT means the inode was not on the list at all, which is the
	 * normal case for an unlinked-but-never-orphaned inode.
	 */
	error = ext2_orphan_unlink(ip, next);
	EXT2_CRASH(EXT2_CRASH_IN_ORPHAN_REMOVE);
	if (error != 0 && error != ENOENT) {
		SDT_PROBE3(ext2fs, , orphan, orphan_release_failed,
		    ip->i_number, error, 3);	/* chain unlink */
		return (error);
	}

	ip->i_dtime = 0;
	ip->i_flag |= IN_CHANGE;
	error = ext2_update(vp, 1);
	if (error) {
		SDT_PROBE3(ext2fs, , orphan, orphan_release_failed,
		    ip->i_number, error, 4);	/* dtime update */
		return (error);
	}

	/*
	 * The number may already be free: a stale chain successor
	 * naming a long-released inode reaches here through the
	 * ext2_vget error path (fresh zero-mode ip, vgone ->
	 * ext2_inactive retry).  ext2_vfree checks the bit
	 * atomically under its bitmap buffer and returns ENOENT
	 * for an already-free number; treat that as a completed
	 * release.  Any other error (unreadable bitmap) fails the
	 * release so the caller retains and retries.
	 */
	error = ext2_vfree(vp, ip->i_number, mode);
	if (error != 0 && error != ENOENT) {
		SDT_PROBE3(ext2fs, , orphan, orphan_release_failed,
		    ip->i_number, error, 5);	/* bitmap free */
		return (error);
	}
	/*
	 * The inode number is back with the allocator.  Record that
	 * the release completed: a zero-mode inode without this flag
	 * is one whose release failed part-way (see ext2_inactive),
	 * and must be retained and retried rather than recycled --
	 * recycling it makes the on-disk zero-mode inode unreachable
	 * through ext2_vget (ESTALE), stranding the allocation.
	 */
	ip->i_flag |= IN_ORPHAN_RELEASED;
	EXT2_CRASH(EXT2_CRASH_AFTER_ORPHAN_REMOVE);
	SDT_PROBE3(ext2fs, , orphan, orphan_release,
	    ip->i_number, mode, (uint16_t)ip->i_nlink);
	return (0);
}

/*
 * Walk the orphan list and release every entry.
 *
 * 'context' names the caller in diagnostics.  The walk is bounded and
 * stops at the first entry that cannot be trusted: an out-of-range number,
 * a self-link, an unreadable inode, or more entries than the inode table
 * could hold.  A corrupt chain must not be able to loop, and must not be
 * followed into arbitrary blocks.
 */
void
ext2_orphan_drain(struct ext2mount *ump, const char *context)
{
	struct m_ext2fs *fs;
	struct mount *mp;
	struct vnode *vp;
	struct inode *ip;
	uint64_t bound, n;
	uint32_t ino, next, head_before, head_after;
	uint32_t fail_ino, fail_next, last_released;
	int error, failed, head_was_released, fail_err;

	fs = ump->um_e2fs;
	mp = ump->um_mountp;

	if (fs->e2fs_ronly)
		return;

	bound = ext2_orphan_ninodes(fs);
	if (bound > EXT2_ORPHAN_WALK_MAX)
		bound = EXT2_ORPHAN_WALK_MAX;

	/*
	 * Diagnostic only ([EXT2-ORPHAN-DRAIN]): capture the on-disk head
	 * before the walk, separately from the local traversal cursor, so a
	 * post-loop head change can be attributed.  No behavior change.
	 */
	EXT2_LOCK(ump);
	head_before = le32toh(fs->e2fs->e3fs_last_orphan);
	ino = head_before;
	EXT2_UNLOCK(ump);

	failed = 0;
	head_was_released = 0;
	last_released = 0;
	fail_ino = 0;
	fail_next = 0;
	fail_err = 0;
	for (n = 0; ino != 0 && n < bound; n++) {
		if (orphan_diag)
			printf("[EXT2-ORPHAN-DRAIN-ENTRY] entry=%ju ino=%u "
			    "(pre-vget)\n", (uintmax_t)n, ino);
		if (!ext2_orphan_valid(fs, ino)) {
			printf("ext2fs: %s: orphan inode %u out of range, "
			    "stopping at entry %ju\n", context, ino,
			    (uintmax_t)n);
			if (orphan_diag)
				printf("[EXT2-ORPHAN-DRAIN-ENTRY] entry=%ju "
				    "ino=%u error=invalid\n",
				    (uintmax_t)n, ino);
			break;
		}
		/*
		 * Use LK_NOWAIT to avoid blocking on a vnode we might already
		 * hold locked (e.g., due to a cycle in the orphan chain).
		 * If the vnode is busy, the chain is corrupt; return error.
		 */
		error = VFS_VGET(mp, ino, LK_EXCLUSIVE | LK_NOWAIT, &vp);
		if (error == EBUSY) {
			printf("ext2fs: %s: orphan inode %u busy (%d), "
			    "stopping at entry %ju\n", context, ino, error,
			    (uintmax_t)n);
			fail_ino = ino;
			fail_err = error;
			break;
		}
		if (error) {
			printf("ext2fs: %s: orphan inode %u unreadable (%d), "
			    "stopping at entry %ju\n", context, ino, error,
			    (uintmax_t)n);
			if (orphan_diag)
				printf("[EXT2-ORPHAN-DRAIN-ENTRY] entry=%ju "
				    "ino=%u error=%d\n",
				    (uintmax_t)n, ino, error);
			fail_ino = ino;
			fail_err = error;
			fail_next = 0;	/* successor not read: VGET failed */
			break;
		}
		ip = VTOI(vp);
		next = ip->i_dtime;
		if (orphan_diag)
			printf("[EXT2-ORPHAN-DRAIN-ENTRY] entry=%ju ino=%u "
			    "next=%u\n", (uintmax_t)n, ino, next);

		if (next == ino) {
			printf("ext2fs: %s: orphan inode %u links to itself, "
			    "stopping at entry %ju\n", context, ino,
			    (uintmax_t)n);
			vput(vp);
			break;
		}
		if (next != 0 && !ext2_orphan_valid(fs, next)) {
			printf("ext2fs: %s: orphan inode %u points at %u, "
			    "stopping at entry %ju\n", context, ino, next,
			    (uintmax_t)n);
			vput(vp);
			break;
		}

		/*
		 * Never reclaim a file that is still open.  Nothing should
		 * be open by the time the list is drained, but truncating
		 * a live inode would discard writes that have not reached
		 * the disk, so leave it listed and say so.
		 *
		 * The vnode was obtained with VFS_VGET above, which always
		 * nets one usecount reference for the caller
		 * (vget_finish_ref), so usecount == 1 here means the drain
		 * itself is the only holder.  Testing > 0 instead made
		 * every entry look still-open and the release below
		 * unreachable.
		 */
		if (ip->i_vnode->v_usecount > 1) {
			printf("ext2fs: %s: orphan inode %u still open, "
			    "leaving it listed\n",
			    context, ino);
			vput(vp);
			ino = next;
			continue;
		}

		/*
		 * Diagnostic: tag this release as part of the drain and
		 * remember the cursor, so ext2_orphan_unlink() can mark
		 * head-changing releases that correlate with this walk.
		 */
		diag_in_drain = 1;
		diag_drain_cursor = ino;
		error = ext2_orphan_release(ip);
		diag_in_drain = 0;
		vput(vp);
		if (error == 0) {
			last_released = ino;
			if (ino == head_before)
				head_was_released = 1;
		} else {
			/*
			 * The entry is still on the list and still owns
			 * blocks; releasing the successor would leave a gap
			 * nothing records.  Stop and let the next pass
			 * retry from the same head.
			 */
			printf("ext2fs: %s: orphan inode %u could not be "
			    "released (%d), stopping at entry %ju\n",
			    context, ino, error, (uintmax_t)n);
			failed = 1;
			break;
		}
		ino = next;
	}

	if (ino == 0)
		return;

	/*
	 * Anything still listed means the walk stopped early.  Report the
	 * head rather than guessing how much is left, and leave the chain
	 * in place: a list we refused to trust is fsck's problem, and
	 * clearing it here would destroy the only record of the blocks
	 * these inodes still hold.
	 */
	EXT2_LOCK(ump);
	head_after = le32toh(fs->e2fs->e3fs_last_orphan);
	EXT2_UNLOCK(ump);
	SDT_PROBE3(ext2fs, , orphan, orphan_drain_stop,
	    ino, failed ? -1 : 0, 2);	/* reason: 2=stopped early */
	printf("ext2fs: %s: stopped after %ju orphan(s), head %u%s\n",
	    context, (uintmax_t)n, head_after,
	    failed ? " (release failed)" : "");
	printf("[EXT2-ORPHAN-DRAIN] context=%s entry=%ju fail_ino=%u "
	    "fail_err=%d fail_next=%u head_before=%u local_ino_at_stop=%u "
	    "head_after=%u head_changed=%d head_before_released=%d "
	    "last_released=%u\n",
	    context, (uintmax_t)n, fail_ino, fail_err, fail_next, head_before,
	    ino, head_after,
	    head_before != head_after, head_was_released, last_released);
}

/*
 * Reclaim orphans left behind by an unclean shutdown.
 *
 * Called once during mount, before the filesystem is handed out.  Runs on
 * a read-only mount too, to the extent that it can: the list is walked and
 * validated so that the condition is reported, but nothing is written,
 * because an inode cannot be unlinked and reclaimed on a read-only mount.
 */
void
ext2_orphan_recovery(struct ext2mount *ump)
{
	struct m_ext2fs *fs;
	uint32_t ino;

	fs = ump->um_e2fs;

	EXT2_LOCK(ump);
	ino = le32toh(fs->e2fs->e3fs_last_orphan);
	EXT2_UNLOCK(ump);

	if (ino == 0)
		return;

	if (fs->e2fs_ronly) {
		printf("ext2fs: %s: orphan list is not empty (head %u); "
		    "nothing reclaimed, filesystem mounted read-only\n",
		    fs->e2fs_fsmnt, ino);
		return;
	}

	ext2_orphan_drain(ump, "recovery");
}