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

#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/sdt.h>

#include <ufs/ffs/ffs_sdt.h>

SDT_PROVIDER_DEFINE(ufs);

/*
 * Allocation
 */
SDT_PROBE_DEFINE4(ufs, , ffs_alloc, alloc,
    "ino_t", "uint64_t", "uint32_t", "uint32_t");
SDT_PROBE_DEFINE5(ufs, , ffs_alloc, alloc__success,
    "ino_t", "uint64_t", "uint64_t", "uint32_t", "uint32_t");
SDT_PROBE_DEFINE5(ufs, , ffs_alloc, alloc__fail,
    "ino_t", "uint64_t", "uint32_t", "uint32_t", "int");
SDT_PROBE_DEFINE5(ufs, , ffs_realloccg, realloccg__fail,
    "ino_t", "uint64_t", "uint32_t", "uint32_t", "int");

/*
 * Inode and block free
 */
SDT_PROBE_DEFINE2(ufs, , ffs_vfree, free,
    "ino_t", "uint32_t");
SDT_PROBE_DEFINE2(ufs, , ffs_freefile, inode__free,
    "ino_t", "uint32_t");

/*
 * Inode allocation
 */
SDT_PROBE_DEFINE2(ufs, , ffs_valloc, inode__alloc,
    "ino_t", "uint32_t");
SDT_PROBE_DEFINE2(ufs, , ffs_valloc, inode__alloc__fail,
    "uint32_t", "int");

/*
 * Cylinder group block allocation/release
 */
SDT_PROBE_DEFINE3(ufs, , ffs_alloccgblk, cg__alloc,
    "uint64_t", "uint64_t", "uint32_t");
SDT_PROBE_DEFINE3(ufs, , ffs_blkfree_cg, cg__free,
    "uint64_t", "uint64_t", "uint32_t");

/*
 * Block mapping
 */
SDT_PROBE_DEFINE3(ufs, , ufs_bmaparray, bmap,
    "ino_t", "int64_t", "int64_t");
SDT_PROBE_DEFINE4(ufs, , ffs_balloc_ufs2, indir__update,
    "ino_t", "int64_t", "int64_t", "int");

/*
 * Metadata
 */
SDT_PROBE_DEFINE2(ufs, , ffs_update, inode__update,
    "ino_t", "int");

/*
 * Soft updates (separate stage)
 */
SDT_PROBE_DEFINE2(ufs, , softdep_setup_inomapdep, dep__inomap,
    "ino_t", "uint32_t");
SDT_PROBE_DEFINE2(ufs, , softdep_setup_blkmapdep, dep__blkmap,
    "uint64_t", "uint32_t");
SDT_PROBE_DEFINE2(ufs, , softdep_setup_inofree, dep__inofree,
    "ino_t", "uint32_t");
SDT_PROBE_DEFINE2(ufs, , softdep_setup_blkfree, dep__blkfree,
    "uint64_t", "uint32_t");

/*
 * Soft updates lifecycle (separate stage)
 */
SDT_PROBE_DEFINE2(ufs, , handle_written_bmsafemap, dep__complete,
    "uint64_t", "uint32_t");
