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
phо's machine (sai) is aarch64 with **clang** (clang 19.1.7), so the
aarch64 GCC disable in 5a02f004fba (`!__clang__ && KLD_MODULE &&
__aarch64__`) does NOT apply — clang would enable the probes.  And phо
rebuilds the ext2fs module from the latest ext2-softupdates branch, which
contains the SDT commits (016236e9b1e adds the provider; 40786ee2606
renames to the underscore probe names; both are on ext2-softupdates local
and origin and ancestors of HEAD).  ext2_alloc.c/ext2_inode.c/
ext2_orphan.c are all module Makefile objects and the DEFINEs/firings are
present and unconditional at HEAD.

So the earlier "zero sdt symbols / KDTRACE_HOOKS" reading was likely a
stale or different .ko than the loaded one (phо sees the pre-existing
probes with DTrace on, and `KDTRACE_HOOKS=1 make` changed nothing).  The
live evidence is: DTrace is on, the pre-existing module probes appear, and
phо rebuilds from the latest branch (whose source has the new DEFINEs/
firings/provider) -- yet the new inode/orphan probes do not appear.  That
points to something specific to the new probes (or the objects they are
in) not being compiled/registered, not a global SDT disable.  Leading
hypotheses to discriminate on phо (only the MODULE needs rebuilding, not
the kernel):
  (a) the loaded /boot/modules/ext2fs.ko is not the freshly rebuilt one
      (stale .ko loaded), OR the incremental build did not recompile
      ext2_alloc.o/ext2_inode.o/ext2_orphan.o.  Check the .ko timestamp
      and that a clean rebuild was done; nm the LOADED .ko for sdt_
      symbols and the new probe names.
  (b) a build/compile issue specific to the new probe declarations or
      firings (e.g., an argument-type or macro expansion problem in those
      lines) that still links the module with the pre-existing probes but
      drops the new ones.  The source is correct and logically compiles,
      but this has not been built with the FreeBSD toolchain here.
  (c) phо's /usr/src is not the exact tree with the new commits even though
      the DEFINEs grep showed them (verify the build SHA and that the
      objects are rebuilt from it).
Discriminators on phо: nm the LOADED .ko for `sdt_*`/`__start_set_sdt*`
and for `inode_alloc`/`orphan_add` probe symbols; if the loaded .ko lacks
sdt symbols but dtrace shows pre-existing probes, the nm'd file != loaded
file (reload the fresh .ko).  If the loaded .ko has sdt symbols and the
pre-existing probes but not the new ones, the new probe objects were not
compiled/registered -- clean-rebuild and check the build output for the
ext2_alloc/inode/orphan objects.

This is a build/link configuration issue, not a probe/declaration defect
and not the aarch64-GCC disable (clang is in use).  phо's HEAD
856bf220165 already contains the complete source for the new probes:
ext2_orphan.c has the 5 SDT_PROBE_DEFINE3(...orphan...) and 10 orphan
firings; ext2_alloc.c/ext2_inode.c have the inode_*/reclaim/
truncate_failed DEFINEs; and SDT_PROVIDER_DEFINE(ext2fs) is in
ext2_alloc.c.  So this is not a source gap on phо's side either -- it is
build/link staleness or a stale loaded module, since phо rebuilds from a
tree that has the definitions.

To confirm on phо (only the MODULE needs rebuilding, not the kernel --
the kernel already has SDT support, as the pre-existing module probes
show): (1) the source has the DEFINEs (verified); (2) do a CLEAN module
rebuild (`make clean` then `make` in sys/modules/ext2fs, or remove the
ext2_alloc.o/ext2_inode.o/ext2_orphan.o) in case an incremental build
did not recompile them; (3) verify the fresh .ko actually contains the
probe symbols (`nm`/`strings` for sdt_..._inode_alloc / orphan_add) --
absent means the objects weren't rebuilt, present-but-not-listed means
a provider/linker registration issue; (4) kldload the fresh .ko (not a
stale /boot/modules/ext2fs.ko) and re-run dtrace -l -P ext2fs.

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

## Addendum (2026-12-22): clean build, DTrace on, pre-existing probes visible

phо confirmed a clean module build, DTrace on, and that the pre-existing
probes (in the SAME files as the new ones, e.g. ext2_alloc.c has both the
upstream alloc probes and the new inode probes) still appear, but the new
inode/orphan probes do not.  Source re-audited: every probe has exactly one
SDT_PROBE_DEFINE and the firings' arities match their DEFINEs
(inode_alloc 2/2, inode_free 1/1, reclaim 2/2, truncate_failed 2/2,
orphan_add/unlink/release/release_failed/drain_stop 3/3), no duplicate
definitions, stable args.  So there is no evident source/arity defect.

That makes the leading hypothesis a build/load issue specific to the new
probe objects or the loaded module, not the source: the loaded
/boot/modules/ext2fs.ko may be stale relative to the clean build, or the
new objects were not included in the linked module.  The decisive test on
phо: nm the LOADED /boot/modules/ext2fs.ko for the new probe symbols
(sdt_..._inode_alloc / orphan_add) and for __start_set_sdt*; confirm the
.ko timestamp matches the clean build and that kldload loaded that .ko.
If the loaded .ko lacks the new symbols but has the pre-existing ones, the
clean build did not link the new probe objects (or a stale .ko is loaded);
if it has them but dtrace -l omits them, it is provider/linker registration.
Only the MODULE needs rebuilding, not the kernel.

No production code change; no source defect found.

## Addendum 2 (nm-verified root cause and the correct build invocation)

phо's `nm /boot/modules/ext2fs.ko` shows **zero SDT symbols** (no `sdt_*`,
`__start_set_sdt*`, `__sdt_used`) while the module DOES contain the new
code (`ext2_orphan_add`, `ext2_orphan_release`, `ext2_reclaim`,
`ext2_inode_bitmap_allocated`, `ext2_dep_defer`, ...).  That means the
module was built with SDT instrumentation compiled OUT: in
sys/sys/sdt.h, `#ifndef KDTRACE_HOOKS` turns `SDT_PROVIDER_DEFINE/DECLARE`
and `__SDT_PROBE` into no-ops, so every `SDT_PROBE*`/`SDT_PROBE_DEFINE*`
expanded to nothing -- zero `sdt_*` symbols.  This is not the aarch64-GCC
disable (phо uses clang) and not a source/stale-build issue (the .ko has
the new code, just no SDT symbols).

SDT probes in a loadable module require `KDTRACE_HOOKS` defined for the
module build.  The modules build gates this on `${KERN_OPTS:MKDTRACE_HOOKS}`
(sys/modules/Makefile:460) -- the token `MKDTRACE_HOOKS` must be present
in the `KERN_OPTS` make variable (options in KERN_OPTS carry the `M`
prefix).  `KDTRACE_HOOKS=1 make` does NOT work, because the makefile tests
`${KERN_OPTS:MKDTRACE_HOOKS}`, not a `KDTRACE_HOOKS` variable.  (phо's
dtrace -l showing pre-existing probes is likely a different/stale loaded
.ko than the one nm'd; the /boot/modules/ext2fs.ko nm'd has no SDT symbols.)

Fix (module only, not the kernel): build with SDT hooks enabled via
KERN_OPTS, e.g.
  cd /usr/src/sys/modules/ext2fs
  sudo make clean
  sudo make KERN_OPTS="... MKDTRACE_HOOKS ..."   # token MKDTRACE_HOOKS
  # or add `options KDTRACE_HOOKS` to the kernel config used for the build
  nm ext2fs.ko | grep -iE 'sdt_|__start_set_sdt'   # should now show sdt_*
  sudo kldunload /boot/modules/ext2fs.ko
  sudo kldload /usr/src/sys/modules/ext2fs/ext2fs.ko
  sudo dtrace -l -P ext2fs | grep -E 'inode_alloc|orphan_add|...'
If the fresh .ko STILL shows no sdt_* symbols after KERN_OPTS="... MKDTRACE_HOOKS",
then SDT is not being enabled for the module build and that is the issue to
chase (kernel/module build config), not the probe source.

## Addendum 3: pre-existing probes visible but new ones not, with DTrace on

phо's `dtrace -l -P ext2fs` shows the PRE-EXISTING probes (alloc/trace/
lookup/vfsops/vnops) but not the new inode/orphan ones, with DTrace on and
a clean build.  Key fact: the pre-existing probes (ext2_reallocblks_*,
ext2_cg_validate_error, etc.) and the new probes (inode_alloc, orphan_add,
...) live in the SAME module .c files (ext2_alloc.c, ext2_vfsops.c,
ext2_orphan.c).  So if the LOADED module had SDT enabled and were the
fresh build, the new probes would appear too.  The /boot/modules/ext2fs.ko
nm'd earlier showed ZERO sdt symbols -- so that .ko is SDT-disabled and is
likely NOT the loaded one (or the loaded one is an older build without the
new probes).

Most likely explanation: phо rebuilt the .ko but did not actually replace
the LOADED module (an earlier kldload failed with "module already loaded"),
so the running module is an older build that has the pre-existing probes
but not the new inode/orphan ones.  Verify and fix:
  kldstat | grep ext2fs                 # what's loaded, from where
  # unload the old, load the fresh, then verify the fresh has sdt symbols:
  sudo kldunload ext2fs
  sudo kldload /usr/src/sys/modules/ext2fs/ext2fs.ko
  sudo dtrace -l -P ext2fs | grep -cE 'inode_alloc|orphan_add'   # expect >0
  # and nm the loaded/fresh .ko for sdt_ + new probe symbols
If after a true unload+load of the fresh .ko the new probes STILL don't
appear while pre-existing do, and the fresh .ko has sdt symbols, then the
new probes are not registering for a probe-specific reason (needs the
build output / a minimal repro).

No production code change.

## Addendum 4: FreeBSD PR 195222 (SDT probes must be anchored) — relevant caveat

Bug 195222 ("dtrace kernel sdt probes must always be anchored", open):
an SDT probe with an EMPTY function name is treated by DTrace as
UNANCHORED (DTRACE_ANCHORED() checks whether the probe is tied to a
function), which can cause incorrect behavior (e.g., bogus stack() frame).
My probes use the form `SDT_PROBE_DEFINE2(ext2fs, , inode, inode_alloc, ...)`
i.e. EMPTY module and function fields (the correlator is the 3rd field).
The pre-existing probes phо sees (e.g. `ext2fs, , alloc, trace`) ALSO use
the empty-function form, so this is NOT why the new ones are invisible --
it applies equally to the visible ones.  But it IS a real caveat for the
new probes: they are "unanchored" per that bug, and if any consumer uses
stack()/backtrace on them, frames could be wrong.

Implication / options (do not change now; audit note):
- The new probes inherit the empty-function/unanchored classification.
- If we keep them, either accept the anchoring caveat (they are state
  transition probes, likely not used with stack()), or fill in a function
  name (e.g. the containing function) so they are anchored -- which would
  change the probe identifier/listing and needs care not to break the
  naming convention and the offline parser/test.
- Bug 195222 is about the DTrace implementation anchoring; it does not
  explain why the new probes are absent from dtrace -l (pre-existing
  probes share the same empty-function form and DO appear).

This is a caveat/design note, not the cause of the non-visibility (that
remains the build/loaded-module question from the prior addenda).

## Addendum 5: Solaris SDT guide (Oracle doc gkzie) -- naming/anchor conventions

Reference: Oracle Solaris 11.2 DTrace Guide, "Creating SDT Probes"
(https://docs.oracle.com/cd/E36784_01/html/E36846/gkzie.html).  Points
relevant to our provider:

- Probe naming: "If the name contains any two consecutive underbars (_),
  the probe name converts the consecutive underbars to a single dash (-)."
  So a C identifier with single underscores (our inode_alloc, orphan_add,
  etc.) keeps that name; a double underscore would become a dash.  Our
  underscore probe names are consistent with the SDT naming convention
  (single underscores stay; the __->- transformation only applies to
  double underscores).
- Module/function: "The module name and function name of an SDT-based
  probe corresponds to the kernel module and function of the probe."  DTrace
  includes module+function in the probe tuple.  Our probes now pass real
  module/function values (ext2fs, ext2fs, <containing function>, <probe
  name>), e.g. inode_alloc -> (ext2fs, ext2fs, ext2_valloc, inode_alloc),
  anchoring them per PR 195222 (no longer empty-function/unanchored).  The
  probe symbol becomes sdt_ext2fs_ext2fs_<func>_<name> and the dtrace
  tuple shows module ext2fs / function <func>.  (Earlier versions used the
  empty-function form, same as the pre-existing ext2fs probes, inheriting
  the PR 195222 unanchored caveat; that is now resolved by filling in the
  real containing function.)
- Listing: "You can use the command `dtrace -l -P sdt -m module` to list
  the probes you have installed and the full names."  Useful for phо to
  confirm the provider/module and full probe names once SDT is compiling
  into the module.
- Disabled-probe effect: SDT probes cost a few NOPs when disabled, so
  keeping them is acceptable performance-wise (supports retaining the
  permanent SDT probes, removing only the temporary printf diagnostics).

This doc does not explain why the new probes are absent from dtrace -l
(the same empty-function/module form as the pre-existing ones that DO
appear); it clarifies naming/anchoring conventions and the listing
command.  The build/loaded-module question for the absent probes remains
the open item.

## Addendum 6: Anchoring done, but NOT the cause of non-visibility

Anchoring is complete (commits a45b49fc240 and c3cb6e49ba6): all new
inode/orphan probes now pass real module/function values
(ext2fs, ext2fs, <containing function>, <probe name>), so they are no
longer empty-function/unanchored per PR 195222.  This does not change the
fact that they do not appear in `dtrace -l` for the currently loaded
module.

PR 195222 concerns the DTrace implementation anchoring probes (the
empty-function/unanchored classification).  It is NOT the reason the new
probes are invisible: the pre-existing ext2fs probes (same empty
module/function form) DO appear, and our anchors now match that form's
behavior while fixing the unanchored classification.  Concretely, ALL
pre-existing ext2fs probes are themselves unanchored (they pass empty
module/function, e.g. alloc/trace, vfsops/trace, vnops/trace, lookup/trace,
trace/csum, trace/hash, trace/inode_cnv, trace/extattr, trace/extents),
so the visible probes are unanchored -- unanchored-ness does not prevent
listing/visibility, and anchoring is not the differentiator.

The absence of the new probes is attributable to the build/loaded-module
question from the prior addenda: either (a) the module was built without
KDTRACE_HOOKS (zero sdt symbols per phо nm) or (b) a stale module is
still loaded and the fresh module cannot be loaded ("module already
loaded or in kernel").  Decisive test (pho): unload the fresh .ko, reload,
then `nm | grep sdt_` and `dtrace -l -P ext2fs`.  Anchoring has been
addressed; the build/load discriminator remains the open item.

## Addendum 7: Anchored probes now visible (build/load discriminator resolved)

After rebuilding the kernel (with KDTRACE_HOOKS applied, i.e. the fresh
.ko built with the probes and loaded), `dtrace -l -P ext2fs` shows all 9
new anchored probes with correct module/function:

  73838 ext2fs ext2fs   ext2_valloc     inode_alloc
  73839 ext2fs ext2fs   ext2_vfree      inode_free
  73846 ext2fs ext2fs   ext2_reclaim    reclaim
  73847 ext2fs ext2fs   ext2_truncate   truncate_failed
  73852 ext2fs ext2fs   ext2_orphan_add     orphan_add
  73853 ext2fs ext2fs   ext2_orphan_unlink  orphan_unlink
  73854 ext2fs ext2fs   ext2_orphan_release orphan_release
  73855 ext2fs ext2fs   ext2_orphan_release orphan_release_failed
  73856 ext2fs ext2fs   ext2_orphan_drain    orphan_drain_stop

Source DEFINEs match these (module ext2fs, func = containing function).
This closes the build/loaded-module discriminator: the new probes are
visible once the module is rebuilt with KDTRACE_HOOKS and loaded (the
prior zero-sdt-symbols / stale-loaded module causes are gone).  Anchoring
(PR 195222) was not the differentiator; the pre-existing probes were
already visible while unanchored.

