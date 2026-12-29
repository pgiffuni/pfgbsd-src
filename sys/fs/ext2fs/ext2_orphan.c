/*
 * Copyright (c) 2026 Pedro Giffuni
 *
 * SPDX-License-Identifier: BSD-2-Clause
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
#include <sys/lock.h>
#include <sys/sx.h>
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
 *  orphan_drain_stop: stopping inode, reason, error, stage.
 *                  Reasons: 1=range, 2=busy, 3=unreadable,
 *                  4=self-link, 5=bad successor, 6=release failed.
 *                  Error is the associated errno (0 if none).
 *                  Stage is 2 (stopped before reaching chain end).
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
SDT_PROBE_DEFINE3(ext2fs, ext2fs, ext2_orphan_add, orphan_add,
    "ino_t", "uint32_t", "uint32_t");
SDT_PROBE_DEFINE3(ext2fs, ext2fs, ext2_orphan_add, orphan_add_failed,
    "ino_t", "uint32_t", "int");
SDT_PROBE_DEFINE3(ext2fs, ext2fs, ext2_orphan_unlink, orphan_unlink,
    "ino_t", "uint32_t", "uint32_t");
SDT_PROBE_DEFINE3(ext2fs, ext2fs, ext2_orphan_release, orphan_release,
    "ino_t", "uint32_t", "uint16_t");
SDT_PROBE_DEFINE3(ext2fs, ext2fs, ext2_orphan_release, orphan_release_failed,
    "ino_t", "int", "uint32_t");
SDT_PROBE_DEFINE4(ext2fs, ext2fs, ext2_orphan_drain, orphan_drain_stop,
    "ino_t", "int", "int", "int");

/*
 * Hard ceiling on the number of entries walked before a chain is declared
 * corrupt.  A well-formed list cannot be longer than the inode table, so
 * anything at or above this is a symptom rather than a filesystem state.
 */
#define	EXT2_ORPHAN_WALK_MAX	1048576

/*
 * Orphan drain stop reasons for the orphan_drain_stop SDT probe.
 * These describe why the drain walk stopped before reaching the end
 * of the chain (ino == 0).  Normal completion is not probed.
 */
#define	EORPHAN_STOP_DONE	0	/* not used; normal completion */
#define	EORPHAN_STOP_RANGE	1	/* inode number out of range */
#define	EORPHAN_STOP_BUSY	2	/* vnode busy (VFS_VGET EBUSY) */
#define	EORPHAN_STOP_UNREADABLE	3	/* vnode inode unreadable */
#define	EORPHAN_STOP_SELF_LINK	4	/* chain self-link (cycle) */
#define	EORPHAN_STOP_BAD_SUCC	5	/* invalid successor */
#define	EORPHAN_STOP_RELEASE	6	/* release failed */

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
	sx_xlock(&ump->um_osx);
	EXT2_LOCK(ump);
	prev = le32toh(fs->e2fs->e3fs_last_orphan);
	EXT2_UNLOCK(ump);
	if (prev == ip->i_number) {
		/* Already the head: the inode is on the chain.  Record
		 * membership even on a retry path so that release knows
		 * to walk the chain rather than assuming absence. */
		ip->i_flag |= IN_ORPHAN_MEMBER;
		sx_unlock(&ump->um_osx);
		return (0);
	}
	if (prev != 0 && !ext2_orphan_valid(fs, prev)) {
		/*
		 * Publishing onto a chain we cannot trust would extend
		 * garbage.  Leave the filesystem as it is; the inode stays
		 * allocated, which costs space rather than correctness.
		 */
		sx_unlock(&ump->um_osx);
		return (EINVAL);
	}

	ip->i_dtime = prev;
	ip->i_flag |= IN_CHANGE;

	/*
	 * The linkage lives in the inode, the head lives in the superblock.
	 * Write the inode first: the reverse order would publish a head
	 * pointing at an inode whose predecessor has not reached the disk,
	 * and recovery would follow a link that is not there yet.  This way
	 * an interruption leaves an inode that is allocated and orphaned
	 * but not yet listed, which fsck reclaims.
	 */
	error = ext2_update(ip->i_vnode, 1);
	if (error) {
		sx_unlock(&ump->um_osx);
		return (error);
	}

	EXT2_LOCK(ump);
	fs->e2fs->e3fs_last_orphan = htole32(ip->i_number);
	EXT2_UNLOCK(ump);

	error = ext2_sbupdate(ump, MNT_WAIT);
	EXT2_CRASH(EXT2_CRASH_AFTER_ORPHAN_ADD);
	/*
	 * A superblock write error is ambiguous: the new head may already
	 * have reached disk.  Record membership conservatively so that a
	 * later release does not skip the chain detach and free a number
	 * still referenced by the persistent chain.
	 */
	ip->i_flag |= IN_ORPHAN_MEMBER;
	if (error == 0) {
		SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_add, orphan_add,
		    ip->i_number, prev, ip->i_number);
	} else {
		SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_add, orphan_add_failed,
		    ip->i_number, prev, error);
	}
	sx_unlock(&ump->um_osx);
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
	 * unlink must not be re-entered for the same inode.  An in-progress
	 * unlink is not a successful detach; report busy so the release
	 * caller retains the inode and retries.
	 */
	if (ip->i_flag & IN_ORPHAN_UNLINK)
		return (EBUSY);
	ip->i_flag |= IN_ORPHAN_UNLINK;

	sx_xlock(&ump->um_osx);
	EXT2_LOCK(ump);
	cur = le32toh(fs->e2fs->e3fs_last_orphan);
	EXT2_UNLOCK(ump);

	if (cur == 0) {
		sx_unlock(&ump->um_osx);
		ip->i_flag &= ~IN_ORPHAN_UNLINK;
		return (ENOENT);
	}

	/*
	 * If this inode is the head, the superblock holds the linkage and
	 * no inode has to be searched.
	 */
	if (cur == ip->i_number) {
		/*
		 * If this inode is the head, the superblock holds the linkage
		 * and no inode has to be searched.  Save the old head so it
		 * can be restored if the superblock write fails with an
		 * ambiguous result (head may or may not have reached disk).
		 * Keep um_osx held through the rollback so another chain
		 * mutation cannot update the head between our restore and
		 * lock release.
		 */
		EXT2_LOCK(ump);
		fs->e2fs->e3fs_last_orphan = htole32(next);
		EXT2_UNLOCK(ump);
		ip->i_flag &= ~IN_ORPHAN_UNLINK;
		error = ext2_sbupdate(ump, MNT_WAIT);
		if (error != 0) {
			/*
			 * Restore the in-memory head so a retry can find
			 * this inode at the chain head again.  The
			 * superblock write may or may not have reached
			 * disk; restoring keeps in-core state consistent
			 * with a not-yet-published head.
			 */
			EXT2_LOCK(ump);
			fs->e2fs->e3fs_last_orphan = htole32(cur);
			EXT2_UNLOCK(ump);
			ip->i_flag |= IN_ORPHAN_UNLINK;
		}
		sx_unlock(&ump->um_osx);
		if (error == 0)
			SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_unlink, orphan_unlink,
			    ip->i_number, next, 0);
		return (error);
	}

	if (!ext2_orphan_valid(fs, cur)) {
		sx_unlock(&ump->um_osx);
		ip->i_flag &= ~IN_ORPHAN_UNLINK;
		return (ENOENT);
	}

	/*
	 * Release the chain serialization lock before walking with
	 * VFS_VGET(): the walk acquires vnode locks, and holding um_osx
	 * across vnode acquisition could invert the lock order.  Re-acquire
	 * it for the splice below.
	 */
	sx_unlock(&ump->um_osx);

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
	 * The predecessor is not marked IN_ORPHAN_UNLINK here; marking is
	 * deferred until immediately before each vput() below.  This keeps
	 * the flag's lifetime tightly bounded to the reference-drop window
	 * and prevents ext2_inactive() from re-entering ext2_orphan_unlink()
	 * when a traversal vnode's last reference is released.
	 */
	pip = VTOI(pvp);

	error = ENOENT;
	for (uint64_t i = 0; i < bound && pvp != NULL; i++) {
		uint32_t nxt = pip->i_dtime;

		if (nxt == ip->i_number) {
			/*
			 * Re-acquire the chain serialization lock for the
			 * splice.  Re-validate that the predecessor still
			 * points to our target: another thread may have
			 * changed the chain while we walked without the lock.
			 */
			sx_xlock(&ump->um_osx);
			if (pip->i_dtime != ip->i_number) {
				/*
				 * The chain no longer references this inode
				 * at this position.  It was either already
				 * detached by another path or the chain was
				 * modified out from under us.  ENOENT means
				 * proven absence from the current chain state;
				 * release can proceed to free the number.
				 */
				sx_unlock(&ump->um_osx);
				error = ENOENT;
				break;
			}
			pip->i_dtime = next;
			pip->i_flag |= IN_CHANGE;
			error = ext2_update(pvp, 1);
			if (error != 0) {
				/*
				 * Restore the predecessor's i_dtime so a
				 * retry can find our target at this chain
				 * position.  The superblock/inode write may
				 * or may not have reached disk.
				 */
				pip->i_dtime = ip->i_number;
				ip->i_flag &= ~IN_ORPHAN_UNLINK;
			}
			sx_unlock(&ump->um_osx);
			if (error != 0)
				return (error);
			if (error == 0)
				SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_unlink, orphan_unlink,
				    ip->i_number, nxt, next);
			break;
		}
		if (nxt == 0 || !ext2_orphan_valid(fs, nxt))
			break;

		cur = nxt;
		/*
		 * Mark the predecessor with IN_ORPHAN_UNLINK before dropping
		 * its vnode reference.  If vput() drops the last reference,
		 * ext2_inactive() sees the flag and skips the orphan release,
		 * preventing a recursive ext2_orphan_unlink() from the
		 * traversal cleanup path.  ext2_inactive() clears the flag and
		 * defers the release; the next inactive (or the mount drain)
		 * retries it.  No release is lost.
		 */
		pip->i_flag |= IN_ORPHAN_UNLINK;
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
		pip = VTOI(pvp);
	}
	if (pvp != NULL) {
		/*
		 * Release the final traversal vnode.  Mark it with
		 * IN_ORPHAN_UNLINK first so that ext2_inactive() cannot
		 * recursively invoke ext2_orphan_unlink() if vput()
		 * drops the last reference.
		 */
		pip->i_flag |= IN_ORPHAN_UNLINK;
		vput(pvp);
	}

	ip->i_flag &= ~IN_ORPHAN_UNLINK;
	return (error);
}

/*
 * Whether the inode bitmap still marks the given inode number allocated.
 * Same result as ext2_inode_bitmap_allocated() but keyed on (mp, ino)
 * so it can be used before a vnode exists (e.g. ext2_fhtovp() stale-handle
 * pre-screen).  Returns 1 if allocated, 0 if free, -1 on read error.
 */
int
ext2_inode_bitmap_allocated_ino(struct mount *mp, ino_t ino)
{
	struct m_ext2fs *fs = VFSTOEXT2(mp)->um_e2fs;
	struct ext2mount *ump = VFSTOEXT2(mp);
	struct buf *bp;
	int cg, error;

	if (fs == NULL || ino == 0 || ino > fs->e2fs_gcount * fs->e2fs_ipg)
		return (-1);
	cg = ino_to_cg(fs, ino);
	error = bread(ump->um_devvp,
	    fsbtodb(fs, e2fs_gd_get_i_bitmap(&fs->e2fs_gd[cg])),
	    (int)fs->e2fs_bsize, NOCRED, &bp);
	if (error != 0)
		return (-1);
	error = !isclr((char *)bp->b_data, (ino - 1) % fs->e2fs_ipg);
	brelse(bp);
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

	/* TEMP INSTRUMENT: ext2_orphan_release entry */
	if (ext2_instr_can_log()) {
		ext2_instr_log(ip->i_number);
		printf("EXT2_INSTR_ORPHAN_RELEASE: seq=%ld tid=%d ino=%ju v_type=%d i_mode=0x%x i_nlink=%d i_size=%ju i_blocks=%ju i_db[0..3]=0x%x 0x%x 0x%x 0x%x i_flag=0x%x i_dtime=%u MEMBER=%d UNLINK=%d RELEASED=%d\n",
		    ext2_instr_next_seq(), ext2_instr_thread(),
		    (uintmax_t)ip->i_number, vp->v_type, ip->i_mode,
		    ip->i_nlink, (uintmax_t)ip->i_size,
		    (uintmax_t)ip->i_blocks,
		    ip->i_db[0], ip->i_db[1], ip->i_db[2], ip->i_db[3],
		    ip->i_flag, ip->i_dtime,
		    (ip->i_flag & IN_ORPHAN_MEMBER) != 0,
		    (ip->i_flag & IN_ORPHAN_UNLINK) != 0,
		    (ip->i_flag & IN_ORPHAN_RELEASED) != 0);
		if (ip->i_blocks == 0 &&
		    (ip->i_db[1] != 0 || ip->i_db[2] != 0))
			ext2_instr_watch_add(ip->i_number);
	}

	if (ip->i_nlink > 0)
		return (0);
	if (fs->e2fs_ronly)
		return (0);

	/*
	 * Every release path performs the same ordering:
	 * truncate → xattrs → slot write → [chain detach if member] →
	 * clear mode/dtime → final slot write → ext2_vfree().
	 *
	 * The membership flag only determines whether we walk the chain to
	 * detach.  It must never bypass truncation, xattr release, or
	 * zeroing the inode slot.
	 */

	EXT2_CRASH(EXT2_CRASH_IN_ORPHAN_TRUNC);
	/* TEMP INSTRUMENT: orphan release before truncate */
	if (ext2_instr_can_log()) {
		ext2_instr_log(ip->i_number);
		printf("EXT2_INSTR_ORPHAN_STAGE: seq=%ld tid=%d stage=before_trunc ino=%ju v_type=%d i_mode=0x%x i_nlink=%d i_size=%ju i_blocks=%ju i_db[0..3]=0x%x 0x%x 0x%x 0x%x i_flag=0x%x i_dtime=%u MEMBER=%d UNLINK=%d RELEASED=%d\n",
		    ext2_instr_next_seq(), ext2_instr_thread(),
		    (uintmax_t)ip->i_number, vp->v_type, ip->i_mode,
		    ip->i_nlink, (uintmax_t)ip->i_size,
		    (uintmax_t)ip->i_blocks,
		    ip->i_db[0], ip->i_db[1], ip->i_db[2], ip->i_db[3],
		    ip->i_flag, ip->i_dtime,
		    (ip->i_flag & IN_ORPHAN_MEMBER) != 0,
		    (ip->i_flag & IN_ORPHAN_UNLINK) != 0,
		    (ip->i_flag & IN_ORPHAN_RELEASED) != 0);
	}
	error = ext2_truncate(vp, 0, 0, NOCRED, curthread);
	/* TEMP INSTRUMENT: orphan release after truncate */
	if (ext2_instr_can_log()) {
		ext2_instr_log(ip->i_number);
		printf("EXT2_INSTR_ORPHAN_STAGE: seq=%ld tid=%d stage=after_trunc ino=%ju v_type=%d i_mode=0x%x i_nlink=%d i_size=%ju i_blocks=%ju i_db[0..3]=0x%x 0x%x 0x%x 0x%x i_flag=0x%x i_dtime=%u trunc_err=%d\n",
		    ext2_instr_next_seq(), ext2_instr_thread(),
		    (uintmax_t)ip->i_number, vp->v_type, ip->i_mode,
		    ip->i_nlink, (uintmax_t)ip->i_size,
		    (uintmax_t)ip->i_blocks,
		    ip->i_db[0], ip->i_db[1], ip->i_db[2], ip->i_db[3],
		    ip->i_flag, ip->i_dtime, error);
		if (ip->i_blocks == 0 &&
		    (ip->i_db[1] != 0 || ip->i_db[2] != 0))
			ext2_instr_watch_add(ip->i_number);
	}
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
		SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_release, orphan_release_failed,
		    ip->i_number, error, 1);	/* truncate */
		return (error);
	}

	error = ext2_extattr_free(ip);
	if (error == ENXIO) {
		/*
		 * The external-attribute block's buffers are gone (dead
		 * device).  The allocation cannot be freed here, but the
		 * remaining release steps (slot write, chain detach,
		 * number free) still proceed so the number is not stranded
		 * with an incomplete slot.
		 */
		printf("ext2fs: %s: inode %ju: cannot free xattr "
		    "blocks at release (ENXIO, buffers gone); "
		    "blocks will leak\n", fs->e2fs_fsmnt,
		    (uintmax_t)ip->i_number);
	} else if (error) {
		/*
		 * A non-ENXIO xattr error leaves the i_facl or external
		 * allocation in an incomplete or ambiguous state.  Do not
		 * proceed to detach or free the inode number; retain the
		 * vnode for retry.
		 */
		SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_release,
		    orphan_release_failed, ip->i_number, error, 1);	/* xattr */
		return (error);
	}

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

	/*
	 * Write the emptied inode with its original mode and chain link
	 * intact before any detach.  For chain members, keeping i_mode
	 * nonzero until detach succeeds keeps the inode reconstructible
	 * while it remains on the chain.  Non-members zero mode here.
	 */
	ip->i_flag |= IN_CHANGE | IN_UPDATE;
	error = ext2_update(vp, 1);
	if (error) {
		SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_release,
		    orphan_release_failed, ip->i_number, error, 2);	/* slot update */
		return (error);
	}

	/*
	 * Chain detach: only chain members need it.  Non-members were never
	 * added to the on-disk chain, so there is nothing to unlink.
	 */
	if ((ip->i_flag & IN_ORPHAN_MEMBER) != 0) {
		/* TEMP INSTRUMENT: orphan release before chain detach */
		if (ext2_instr_can_log()) {
			ext2_instr_log(ip->i_number);
			printf("EXT2_INSTR_ORPHAN_STAGE: seq=%ld tid=%d stage=before_detach ino=%ju next=%u chain_head=%u i_flag=0x%x MEMBER=%d UNLINK=%d RELEASED=%d\n",
			    ext2_instr_next_seq(), ext2_instr_thread(),
			    (uintmax_t)ip->i_number, next,
			    (uint32_t)le32toh(fs->e2fs->e3fs_last_orphan),
			    ip->i_flag,
			    (ip->i_flag & IN_ORPHAN_MEMBER) != 0,
			    (ip->i_flag & IN_ORPHAN_UNLINK) != 0,
			    (ip->i_flag & IN_ORPHAN_RELEASED) != 0);
		}
		error = ext2_orphan_unlink(ip, next);
		EXT2_CRASH(EXT2_CRASH_IN_ORPHAN_REMOVE);
		/* TEMP INSTRUMENT: orphan release after chain detach */
		if (ext2_instr_can_log()) {
			ext2_instr_log(ip->i_number);
			printf("EXT2_INSTR_ORPHAN_STAGE: seq=%ld tid=%d stage=after_detach ino=%ju error=%d chain_head=%u i_flag=0x%x MEMBER=%d UNLINK=%d RELEASED=%d\n",
			    ext2_instr_next_seq(), ext2_instr_thread(),
			    (uintmax_t)ip->i_number, error,
			    (uint32_t)le32toh(fs->e2fs->e3fs_last_orphan),
			    ip->i_flag,
			    (ip->i_flag & IN_ORPHAN_MEMBER) != 0,
			    (ip->i_flag & IN_ORPHAN_UNLINK) != 0,
			    (ip->i_flag & IN_ORPHAN_RELEASED) != 0);
		}
		/*
		 * Bounded retry on EBUSY: a predecessor vnode may be
		 * momentarily locked by another thread.  Release all
		 * locks (ext2_orphan_unlink() does this on every return)
		 * and restart the traversal from the head.  Exhaustion
		 * leaves the inode allocated and the chain intact;
		 * the caller retains the vnode for a later retry.
		 */
		for (int retries = 0; error == EBUSY && retries < 3; retries++) {
			error = ext2_orphan_unlink(ip, next);
			EXT2_CRASH(EXT2_CRASH_IN_ORPHAN_REMOVE);
		}
		if (error != 0 && error != ENOENT) {
			SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_release,
			    orphan_release_failed, ip->i_number, error, 3);
			return (error);
		}

		ip->i_mode = 0;
		ip->i_dtime = 0;
		ip->i_flag |= IN_CHANGE | IN_UPDATE;
		error = ext2_update(vp, 1);
		if (error) {
			SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_release,
			    orphan_release_failed, ip->i_number, error, 4);
			return (error);
		}
		ip->i_flag &= ~IN_ORPHAN_MEMBER;
	} else {
		/*
		 * Not a chain member: zero mode and i_dtime now.  No chain
		 * walk is needed, but the slot must still be written so
		 * the inode is cleanly emptied before its number is freed.
		 */
		ip->i_mode = 0;
		ip->i_dtime = 0;
		ip->i_flag |= IN_CHANGE | IN_UPDATE;
		error = ext2_update(vp, 1);
		if (error) {
			SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_release,
			    orphan_release_failed, ip->i_number, error, 4);
			return (error);
		}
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
	/* TEMP INSTRUMENT: orphan release before inode number free */
	if (ext2_instr_can_log()) {
		ext2_instr_log(ip->i_number);
		printf("EXT2_INSTR_ORPHAN_STAGE: seq=%ld tid=%d stage=before_vfree ino=%ju mode=0x%x nlink=%d i_flag=0x%x MEMBER=%d UNLINK=%d RELEASED=%d\n",
		    ext2_instr_next_seq(), ext2_instr_thread(),
		    (uintmax_t)ip->i_number, mode, ip->i_nlink, ip->i_flag,
		    (ip->i_flag & IN_ORPHAN_MEMBER) != 0,
		    (ip->i_flag & IN_ORPHAN_UNLINK) != 0,
		    (ip->i_flag & IN_ORPHAN_RELEASED) != 0);
	}
	error = ext2_vfree(vp, ip->i_number, mode);
	/* TEMP INSTRUMENT: orphan release exit */
	if (ext2_instr_can_log()) {
		ext2_instr_log(ip->i_number);
		printf("EXT2_INSTR_ORPHAN_EXIT: seq=%ld tid=%d ino=%ju error=%d error_is_enoent=%d\n",
		    ext2_instr_next_seq(), ext2_instr_thread(),
		    (uintmax_t)ip->i_number, error, (error == ENOENT));
	}
	if (error != 0 && error != ENOENT) {
		SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_release, orphan_release_failed,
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
	SDT_PROBE3(ext2fs, ext2fs, ext2_orphan_release, orphan_release,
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
	uint32_t ino, next, head_after;
	int error, failed, stop_reason, stop_error;

	fs = ump->um_e2fs;
	mp = ump->um_mountp;

	if (fs->e2fs_ronly)
		return;

	bound = ext2_orphan_ninodes(fs);
	if (bound > EXT2_ORPHAN_WALK_MAX)
		bound = EXT2_ORPHAN_WALK_MAX;

	EXT2_LOCK(ump);
	ino = le32toh(fs->e2fs->e3fs_last_orphan);
	EXT2_UNLOCK(ump);

	failed = 0;
	stop_reason = EORPHAN_STOP_DONE;
	stop_error = 0;
	for (n = 0; ino != 0 && n < bound; n++) {
		if (!ext2_orphan_valid(fs, ino)) {
			printf("ext2fs: %s: orphan inode %u out of range, "
			    "stopping at entry %ju\n", context, ino,
			    (uintmax_t)n);
			stop_reason = EORPHAN_STOP_RANGE;
			stop_error = 0;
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
			stop_reason = EORPHAN_STOP_BUSY;
			stop_error = error;
			break;
		}
		if (error) {
			printf("ext2fs: %s: orphan inode %u unreadable (%d), "
			    "stopping at entry %ju\n", context, ino, error,
			    (uintmax_t)n);
			stop_reason = EORPHAN_STOP_UNREADABLE;
			stop_error = error;
			break;
		}
		ip = VTOI(vp);
		next = ip->i_dtime;

		if (next == ino) {
			printf("ext2fs: %s: orphan inode %u links to itself, "
			    "stopping at entry %ju\n", context, ino,
			    (uintmax_t)n);
			vput(vp);
			stop_reason = EORPHAN_STOP_SELF_LINK;
			stop_error = 0;
			break;
		}
		if (next != 0 && !ext2_orphan_valid(fs, next)) {
			printf("ext2fs: %s: orphan inode %u points at %u, "
			    "stopping at entry %ju\n", context, ino, next,
			    (uintmax_t)n);
			vput(vp);
			stop_reason = EORPHAN_STOP_BAD_SUCC;
			stop_error = 0;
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
		 * Record in-core membership before releasing: the drain is
		 * reconstructing the on-disk chain in memory, and release
		 * requires the flag to proceed with the chain walk.
		 */
		ip->i_flag |= IN_ORPHAN_MEMBER;

		error = ext2_orphan_release(ip);
		vput(vp);
		if (error != 0) {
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
			stop_reason = EORPHAN_STOP_RELEASE;
			stop_error = error;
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
	(void)stop_reason;
	(void)stop_error;
	SDT_PROBE4(ext2fs, ext2fs, ext2_orphan_drain, orphan_drain_stop,
	    ino, stop_reason, stop_error, 2);	/* stage: 2=stopped early */
	printf("ext2fs: %s: stopped after %ju orphan(s), head %u%s\n",
	    context, (uintmax_t)n, head_after,
	    failed ? " (release failed)" : "");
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