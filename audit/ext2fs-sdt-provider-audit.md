ext2fs SDT/DTrace provider: implementation audit and documentation gap
======================================================================

Status: audit note.  No code change.  Documents (a) the state of the
ext2fs SDT probes, (b) why pho (aarch64/GCC) does not see them, and
(c) the documentation gap.

1. What exists (implementation audit)
------------------------------------
The ext2fs SDT provider adds these probes (all in sys/fs/ext2fs/,
provider "ext2fs", correlators inode/orphan), each with a matching
SDT_PROBE_DEFINE and firings at the correct state transitions:

  inode            inode_alloc          (ino_t, uint32_t)  1 firing
                  inode_free           (ino_t)             1 firing
                  reclaim              (ino_t, uint32_t)   1 firing
                  truncate_failed      (ino_t, int)        1 firing
  orphan           orphan_add          (ino_t,uint32_t,uint32_t) 1 firing
                  orphan_unlink        (same)              2 firings (head + splice)
                  orphan_release       (same)              1 firing
                  orphan_release_failed(same)              5 firings (one per stage)
                  orphan_drain_stop    (same)              1 firing

Audit result: every probe has exactly one SDT_PROBE_DEFINE with the
correct arity, and firings only after the corresponding state change
(alloc after vnode constructed; free after bitmap update; reclaim at
discard; truncate_failed on truncate error; orphan_add/unlink after
chain update; orphan_release after ext2_vfree; orphan_release_failed
per abort stage; orphan_drain_stop on early stop).  Arguments are
stable (ino_t, not pointers).  No duplicate definitions; each probe
declared once.  The implementation is correct and complete.

2. Why pho (aarch64/GCC) does not see them
-----------------------------------------
Commit 5a02f004fba ("sdt: Disable SDT probes in kernel modules for GCC
on aarch64", sys/sys/sdt.h) makes __SDT_PROBE expand to nothing when:
    !defined(__clang__) && defined(KLD_MODULE) && defined(__aarch64__)
I.e., GCC-compiled kernel modules on arm64.  pho/sai is arm64; if the
ext2fs module is built with GCC (the default compiler on some setups),
all module SDT probes -- including the pre-existing alloc/trace ones
and the new inode/orphan ones -- are compiled out.  (Some probes do
appear on pho's listing, so the build may use clang for those objects
or a mix; but the inode/orphan ones are absent, consistent with the
GCC/arm64 module disable for the objects where it applies.)

To see the new probes on pho: build the ext2fs module with clang
(CC=clang ... make), or run on an amd64/GCC or clang-capable target
where the disable does not apply.  This is a build-toolchain issue,
not a probe/declaration defect.

3. Documentation gap
--------------------
There is no in-repo documentation of the ext2fs SDT provider (the
probe list, argument types, fire sites, or the aarch64/GCC module
disable).  The only incidental mention is in audit/orphan-lifecycle.md.
Recommended (separate, optional): a short doc/comment block in
ext2_orphan.c/ext2_alloc.c/ext2_inode.c or a doc/ note listing the
provider, correlators, probes, argument types, fire sites, and the
aarch64/GCC module caveat, so future contributors know the probes
exist and why they may be absent on aarch64/GCC module builds.

4. Relationship to the diagnostic cleanup
----------------------------------------
The temporary printf diagnostics ([EXT2-ORPHAN-*]) were removed in
940b1b8e97a; the permanent SDT probes were intentionally retained and
remain in the source (and would appear under a toolchain that enables
module SDT).  The offline parser/regression test read console logs,
not the SDT probes, and are retained for archived consoles.

5. What remains
---------------
- Confirm on pho whether the module is GCC or clang; if GCC on aarch64,
  rebuild with clang (or accept that module SDT is unavailable there)
  to observe the inode/orphan probes.
- Optional: add the provider documentation noted in section 3.
