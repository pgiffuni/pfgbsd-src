# ext2fs test/fault-injection hooks: EXT2FS_FAILPOINTS refactor

Refactor of the ext2fs test-only injection hooks behind a single kernel option,
following the ICE driver's DRIVER_FAILPOINTS / sys/fail.h conventions.  Focused
infrastructure change; no Soft Updates design change, no journaling.

## Before (removed)
- Custom globals: `ext2_crash_point`, `ext2_crash_enabled`,
  `ext2_dep_fault_point`, `ext2_dep_fault_enabled` (plain ints, off by default, no
  userland/boot wiring, no sysctl).
- `EXT2_CRASH(n)` macro + numeric crash-point constants (including a duplicate: 19 was
  both `EXT2_CRASH_BEFORE_DEP_LINK` and `EXT2_CRASH_AFTER_ORPHAN_REMOVE`).
- `EXT2_DEP_FAULT_CREATE_FAIL`/`EXT2_DEP_FAULT_LINK_FAIL` + inline checks in
  `ext2_dep_create`/`ext2_dep_link`.
- All lived unconditionally in production builds (globals present, hooks compiled in,
  reachable only by external poking).

## After
- One kernel option: `options EXT2FS_FAILPOINTS` (sys/conf/options; documented in
  sys/conf/NOTES next to DRIVER_FAILPOINTS).  Generates `opt_ext2fs_failpoints.h`.
- New `sys/fs/ext2fs/ext2fs_opts.h` (includes `opt_ext2fs_failpoints.h`, mirroring
  ice_opts.h) and `sys/fs/ext2fs/ext2fs_failpoint.h` (mirrors ice_fault.h):
    * with the option: real KFAIL_POINT_DEFINE fail points under
      `debug.fail_point.ext2fs` (parent node created in ext2_softdep.c), plus
      EXT2FS_CRASH(name) -> panic and EXT2FS_DEP_CREATE_FAULT()/LINK_FAULT() ->
      return NULL/EIO.
    * without the option: no-op macros (arguments not evaluated, do{}while(0));
      no globals, no sysctls, no panic paths, no injection branches in the
      execution path.
- Module build: `sys/modules/ext2fs/Makefile` SRCS adds `opt_ext2fs_failpoints.h`
  (like ice adds opt_driver_failpoints.h) so the module build gets the header.
- The production error-handling/rollback logic in ext2_balloc.c (commits
  ba0aed589c3 / 19139253bfe) is UNCHANGED and compiles unconditionally; the fail
  points only inject test faults.

## Retained fail points (names; config via debug.fail_point.ext2fs.<name>)
Dependency error injection:
  dep_create_fail  -> ext2_dep_create() returns NULL (test rollback/error path)
  dep_link_fail    -> ext2_dep_link() returns EIO
Crash injection (panic at the named boundary):
  after_alloc, after_bitmap_alloc, after_group_count, after_inode_init,
  before_indir_write, after_indir_write, before_parent, after_parent,
  before_inode_update, after_inode_update, before_direntry, after_direntry,
  in_orphan_add, after_orphan_add, in_orphan_trunc, before_bfree, after_bfree,
  in_orphan_remove, after_orphan_remove, before_dep_link, after_dep_rollback

Numeric identifiers are gone; the former duplicate (19) is resolved by naming.

## Enablement
  # in a test kernel config:
  options EXT2FS_FAILPOINTS
  build/boot, then configure via the standard fail-point interface:
  debug.fail_point.ext2fs.<name> = <count>;  (see sys/fail.h / debug.fail_point)
  e.g. set dep_link_fail to 1 to force the next ext2_dep_link() to fail, or
  before_dep_link to 1 to panic there (crash-consistency test under a snapshot).

## Production behavior
With the option off: no ext2fs fail-point definitions/sysctls/globals/panics;
the EXT2FS_CRASH/EXT2FS_DEP_*_FAULT macros are no-ops (args not evaluated).  The
Soft Updates error handling and rollback (including the ba0aed589c3 /
19139253bfe fixes) are unchanged and active.  This phase does not claim UFS-equivalent
crash consistency or stable-storage durability.

## Build validation status
Linux dev host cannot build the FreeBSD kernel; performed source-level and balance
checks (no leftovers, brace/paren balance, all EXT2FS_CRASH names defined, module
Makefile opt header added).  A real FreeBSD kernel build (option off and on) and the
fault-injection/crash tests remain outstanding and are the validation step.

## Files
- sys/conf/options, sys/conf/NOTES (option + docs)
- sys/fs/ext2fs/ext2fs_opts.h (new), ext2fs_failpoint.h (new)
- sys/fs/ext2fs/ext2_softdep.h (replace custom block with include), ext2_softdep.c
  (remove custom globals/checks, add fail-point calls + parent sysctl node)
- sys/fs/ext2fs/ext2_balloc.c, ext2_alloc.c, ext2_lookup.c, ext2_orphan.c,
  ext2_inode.c, ext2_vnops.c (EXT2_CRASH -> EXT2FS_CRASH)
- sys/modules/ext2fs/Makefile (add opt_ext2fs_failpoints.h)

---

## Usage (verified against fail(9) / kern_fail.c action-string syntax)

The fail-point sysctls are STRING values: a comma/space-separated list of terms of the
form `<count|*><type>[(<arg>)][[pid <n>]]`, where `<type>` is one of
`off panic return break print sleep pause yield delay` (see `fail_type_strings` in
sys/kern/kern_fail.c and `parse_type`/`parse_failpoint_entry`).  A count (`N*`) or
probability (`N%`) gates how often it fires.  `KFAIL_POINT_CODE`/`KFAIL_POINT_RETURN`
execute their action when the fail point evaluates to RETURN (a `return` action firing).

### Prerequisites / bring-up
1. Kernel configuration: add `options EXT2FS_FAILPOINTS` to a TEST kernel config
   (not a production config).
2. Rebuild and boot that kernel (or rebuild/reload the ext2fs module with the option,
   noting the option must be set at build/kernel-config time for the fail-point
   definitions and the debug.fail_point.ext2fs node to exist).  The node appears under
   debug.fail_point.ext2fs only when the option is enabled.

### Example 1 — dependency link failure (error injection, non-destructive to the fs
if the operation rolls back; still do it on a disposable filesystem)
  # force the next ext2_dep_link() to return EIO (fire once):
  sysctl debug.fail_point.ext2fs.dep_link_fail='1*return(EIO)'
  # trigger an indirect block allocation that creates/links a dependency, e.g. write
  # to a file until an indirect block is allocated, then observe the error/rollback.
  # (Exact triggering operation depends on the workload; the fault fires on the next
  # link attempt.)
  Reset afterwards:
  sysctl debug.fail_point.ext2fs.dep_link_fail=off

(Note: dep_create_fail is a pointer-returning site, so it uses KFAIL_POINT_CODE and is
fired with a `return` action; e.g. '1*return' makes the next ext2_dep_create() return
NULL.  dep_link_fail uses KFAIL_POINT_RETURN and takes the errno in the action arg, e.g.
'1*return(EIO)'.)

### Example 2 — crash point (DESTRUCTIVE: panics the kernel; use only on a disposable
test filesystem / VM snapshot, never on anything you need)
  # panic at the indirect dependency-link boundary (fire once):
  sysctl debug.fail_point.ext2fs.before_dep_link='1*panic'
  # trigger the indirect allocation; the kernel panics at that boundary.  Under a VM
  # snapshot this emulates losing power at that point; on bare metal it is a real panic.
  Reset afterwards (or reboot):
  sysctl debug.fail_point.ext2fs.before_dep_link=off

The other crash boundaries use the same pattern, e.g.:
  sysctl debug.fail_point.ext2fs.after_dep_rollback='1*panic'
  sysctl debug.fail_point.ext2fs.after_alloc='1*panic'
etc. (names: after_alloc, after_bitmap_alloc, after_group_count, after_inode_init,
before_indir_write, after_indir_write, before_parent, after_parent,
before_inode_update, after_inode_update, before_direntry, after_direntry,
in_orphan_add, after_orphan_add, in_orphan_trunc, before_bfree, after_bfree,
in_orphan_remove, after_orphan_remove, before_dep_link, after_dep_rollback).

### Disable / reset
  sysctl debug.fail_point.ext2fs.<name>=off
or reboot.  With EXT2FS_FAILPOINTS off entirely, these sysctls do not exist and the
macros are no-ops; production behavior is unchanged.

Caveats: the exact workload that triggers a given boundary (especially dep_link_fail /
before_dep_link) depends on the operation; these examples show the interface and the
verified action syntax, not a guaranteed single command.  Confirm against a real FreeBSD
build (the fail-point parser/action names above were read from sys/kern/kern_fail.c and
sys/sys/fail.h, but the end-to-end trigger still needs a built kernel and test).
