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

2. Why pho does not see the new probes (corrected)
-------------------------------------------------
phо's machine (sai) is aarch64 but uses **clang** (clang 19.1.7), so the
aarch64 GCC disable in 5a02f004fba (`!__clang__ && KLD_MODULE &&
__aarch64__`) does NOT apply — clang would enable the probes.  So the
cause is not the GCC/aarch64 disable.

The pre-existing probes pho sees (`alloc`, `trace`, `lookup`, `vfsops`,
`vnops` correlators) are **upstream FreeBSD** probes present in pristine
main.  The new `inode`/`orphan` probes (inode_alloc/inode_free/reclaim/
truncate_failed/orphan_add/unlink/release/release_failed/drain_stop)
exist ONLY in my branch (added by 016236e9b1e "add narrow SDT provider"
and 40786ee2606 "fix SDT probe identifiers"); grep confirms none of those
probe names are in pristine main.  ext2_alloc.c/ext2_inode.c/
ext2_orphan.c are all in the module Makefile, and 016236e9b1e is an
ancestor of HEAD, so a FRESH build of this branch would include the new
probes alongside the pre-existing ones in the same files.

Therefore phо is most likely building from a tree/commit that predates
the SDT-provider commits (016236e9b1e / 40786ee2606), or not rebuilding
the module after they were added -- the loaded /boot/modules/ext2fs.ko
or /usr/src lacks the new DEFINEs.  This is a build/refresh issue, not a
probe/declaration defect and not the aarch64-GCC disable (clang is in
use).  To confirm: on phо, check that /usr/src/sys/fs/ext2fs/ext2_orphan.c
contains the SDT_PROBE_DEFINE3(... orphan ...) lines and that the module
was rebuilt (rebuild ext2fs and re-run dtrace -l -P ext2fs).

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
- The new probes are correctly implemented and present in the branch; they
  will appear once phо builds the module from a tree containing
  016236e9b1e/40786ee2606 (or rebuilds the existing module).  The likely
  cause of phо not seeing them is that phо's build/source predates those
  commits, not the aarch64-GCC disable (clang is in use) and not a probe
  defect.
- Optional: add the provider documentation noted in section 3.
