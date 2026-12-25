/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The FreeBSD Foundation
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer
 *    in this position and unchanged.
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
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef _FFS_SDT_H_
#define	_FFS_SDT_H_

#include <sys/types.h>
#include <sys/sdt.h>

/*
 * UFS SDT provider declarations and probe call-site helpers.
 *
 * The provider is defined once in ffs_sdt.c.  Hyphens in probe names are
 * written as double underscores, e.g. the alloc-fail probe is named
 * "alloc__fail".  Probe argument types are declared in the SDT_PROBE_DEFINE*
 * macros in ffs_sdt.c; the declarations here use the four-argument form.
 */

/*
 * Call-site helpers.  The first two arguments are the defining C function
 * and the probe name; they are passed in the func and name slots of the
 * SDT_PROBE* macros so that the emitted symbol matches the SDT_PROBE_DEFINE*
 * in ffs_sdt.c (e.g. ffs_alloc/alloc -> sdt_ufs__ffs_alloc_alloc).
 */
#define	FFS_SDT_PROBE1(func, name, arg0)				\
	SDT_PROBE1(ufs, , func, name, arg0)
#define	FFS_SDT_PROBE2(func, name, arg0, arg1)			\
	SDT_PROBE2(ufs, , func, name, arg0, arg1)
#define	FFS_SDT_PROBE3(func, name, arg0, arg1, arg2)			\
	SDT_PROBE3(ufs, , func, name, arg0, arg1, arg2)
#define	FFS_SDT_PROBE4(func, name, arg0, arg1, arg2, arg3)		\
	SDT_PROBE4(ufs, , func, name, arg0, arg1, arg2, arg3)
#define	FFS_SDT_PROBE5(func, name, arg0, arg1, arg2, arg3, arg4)	\
	SDT_PROBE5(ufs, , func, name, arg0, arg1, arg2, arg3, arg4)

/* Declare the UFS provider */
SDT_PROVIDER_DECLARE(ufs);

/*
 * Allocation
 *
 * ffs_alloc(): allocate block(s) for logical block lbn.
 *   alloc (ino_t ino, uint64_t lbn, uint32_t size, uint32_t flags)
 *       Compatibility event emitted at ffs_alloc() entry. It represents an
 *       ATTEMPT, not a successful allocation. Retained as the stable
 *       attempt event; do not also emit a separate "attempt" probe.
 *   alloc-success (ino_t ino, uint64_t lbn, uint64_t pblk, uint32_t size,
 *       uint32_t flags)
 *       Emitted only after the allocation succeeded and the physical block
 *       is known (ffs_alloc returns 0).
 *   alloc-fail (ino_t ino, uint64_t lbn, uint32_t size, uint32_t flags,
 *       int error)
 *       Terminal failure of ffs_alloc with its error (ENOSPC or ENXIO).
 *       Not emitted for intermediate quota/retry conditions.
 * ffs_realloccg(): reallocate a fragment/block (extend in place or move).
 *   realloccg-fail (ino_t ino, uint64_t lbprev, uint32_t osize,
 *       uint32_t nsize, int error)
 *       Terminal failure of ffs_realloccg (ENOSPC/ENXIO). Propagated
 *       bread()/chkdq() errors from subordinate operations are NOT reported
 *       here; the internal retry/cleanup attempt is not a failure.
 */
SDT_PROBE_DECLARE(ufs, , ffs_alloc, alloc);
SDT_PROBE_DECLARE(ufs, , ffs_alloc, alloc__success);
SDT_PROBE_DECLARE(ufs, , ffs_alloc, alloc__fail);
SDT_PROBE_DECLARE(ufs, , ffs_realloccg, realloccg__fail);

/*
 * ffs_freefile(): free an inode and its blocks.
 *   free (ino_t ino, uint32_t mode)          -- from ffs_vfree()
 *   inode-free (ino_t ino, uint32_t mode)    -- from ffs_freefile()
 */
SDT_PROBE_DECLARE(ufs, , ffs_vfree, free);
SDT_PROBE_DECLARE(ufs, , ffs_freefile, inode__free);

/*
 * ffs_valloc(): allocate a new inode.
 *   inode-alloc (ino_t ino, uint32_t mode)
 *       Emitted after an inode number has been granted (before vnode
 *       materialization). Represents a successful inode allocation.
 *   inode-alloc-fail (uint32_t mode, int error)
 *       Terminal failure of ffs_valloc (ENXIO/ENOSPC). Does not include
 *       the internal retry/cleanup attempt.
 */
SDT_PROBE_DECLARE(ufs, , ffs_valloc, inode__alloc);
SDT_PROBE_DECLARE(ufs, , ffs_valloc, inode__alloc__fail);

/*
 * Block allocation within a cylinder group.
 *   cg-alloc (uint64_t cg, uint64_t blkno, uint32_t size)
 *   cg-free  (uint64_t cg, uint64_t blkno, uint32_t size)
 */
SDT_PROBE_DECLARE(ufs, , ffs_alloccgblk, cg__alloc);
SDT_PROBE_DECLARE(ufs, , ffs_blkfree_cg, cg__free);

/*
 * Block mapping
 *   bmap (ino_t ino, int64_t lbn, int64_t pbn)
 *   indir-update (ino_t ino, int64_t lbn, int64_t metalbn, int level)
 */
SDT_PROBE_DECLARE(ufs, , ufs_bmaparray, bmap);
SDT_PROBE_DECLARE(ufs, , ffs_balloc_ufs2, indir__update);

/*
 * Metadata
 *   inode-update (ino_t ino, int waitfor)
 */
SDT_PROBE_DECLARE(ufs, , ffs_update, inode__update);

/*
 * Soft updates (separate stage)
 *
 * Dependency creation in softdep_setup_inomapdep()/softdep_setup_blkmapdep()
 * and the deferred free in softdep_setup_inofree()/softdep_setup_blkfree().
 *   dep-inomap (ino_t ino, uint32_t type)
 *   dep-blkmap (uint64_t blkno, uint32_t type)
 *   dep-inofree (ino_t ino, uint32_t type)
 *   dep-blkfree (uint64_t blkno, uint32_t type)
 * type is UFS_DDTYPE_INODEMAP (1), UFS_DDTYPE_BLKMAP (2),
 * UFS_DDTYPE_INOFREE (3) or UFS_DDTYPE_BLKFREE (4).  These are creation
 * events; dependency completion, cancellation and metadata flush are not
 * instrumented in this stage (see audit/ufs-sdt-source-audit.md).
 */
#define	UFS_DDTYPE_INODEMAP	1
#define	UFS_DDTYPE_BLKMAP	2
#define	UFS_DDTYPE_INOFREE	3
#define	UFS_DDTYPE_BLKFREE	4

SDT_PROBE_DECLARE(ufs, , softdep_setup_inomapdep, dep__inomap);
SDT_PROBE_DECLARE(ufs, , softdep_setup_blkmapdep, dep__blkmap);
SDT_PROBE_DECLARE(ufs, , softdep_setup_inofree, dep__inofree);
SDT_PROBE_DECLARE(ufs, , softdep_setup_blkfree, dep__blkfree);
/*
 * Dependency lifecycle (separate stage).
 *
 * dep-complete (uint64_t cg, uint32_t flags) is emitted from
 * handle_written_bmsafemap() when a cylinder-group map buffer is written
 * successfully; flags carries the WRITESUCCEEDED (and other) work flag.
 * It reports that the cylinder group map write completed, so the
 * dependencies tracked by that bmsafemap have their map update complete.
 * This is a completion transition for the map write, not for every
 * individual dependency and not proof of stable storage for all metadata.
 */
SDT_PROBE_DECLARE(ufs, , handle_written_bmsafemap, dep__complete);

#endif /* _FFS_SDT_H_ */
