# UFS SDT provider: example D scripts and verification

Requires a DTrace-enabled FreeBSD system with the UFS provider available
(FFS built in, or the `ffs` module loaded). The provider is named `ufs` and
every probe has an **empty module field**, so its DTrace identity is
`ufs::<function>:<probe>` (four components, note the double colon after
`ufs`). A three-component form such as `ufs:ffs_alloc:alloc` names a
non-existent module and will not match.

All examples use **positional** DTrace arguments (`arg0`, `arg1`, ...). The
provider does not define translators or named fields, so `args->ino`-style
named access is not available. Probe argument types/order are listed in
`audit/ufs-sdt-source-audit.md` and confirmed with `dtrace -lv` below.

## 0. Locate a UFS test directory (do not assume /tmp)

`/tmp` may be tmpfs or another filesystem on a given system. Verify before
relying on it:

```sh
fstype=$(df -T /tmp 2>/dev/null | awk 'NR==2{print $2}')
echo " /tmp fstype: $fstype"     # UFS/UFS2 is what we want
```

If `/tmp` is not UFS, create a disposable UFS filesystem (e.g. on a file or
loop device) and use its mount point, or use any existing UFS directory such
as a UFS `/home` or `/u` if present. All examples below use `$TESTDIR`; set it
to a verified UFS directory:

```sh
export TESTDIR=/path/to/verified/ufs/dir
```

Do not fill a root/producer filesystem to test ENOSPC. For failure testing,
use a small disposable UFS filesystem.

## 1. List probes and inspect argument metadata

```sh
dtrace -l  -P ufs
dtrace -lv -P ufs
```

`dtrace -l` lists probe ids; `dtrace -lv` shows argument types and the
probe's `argN` descriptions. Use this to confirm the exact names/arity before
running any script.

## 2. Allocation attempt vs success vs failure (ffs_alloc)

`alloc` fires at entry (attempt). `alloc-success` fires only after a physical
allocation succeeds (with the physical block). `alloc-fail` fires on a terminal
ENOSPC/ENXIO. These are mutually exclusive per request (attempt once, then
success or a single terminal failure).

```
dtrace -q -P ufs -n '
ufs::ffs_alloc:alloc {
	@attempts[arg0] = count();
}
ufs::ffs_alloc:alloc-success {
	@success[arg0] = count();
	@last_pblk[arg0] = arg2;
}
ufs::ffs_alloc:alloc-fail {
	@failures[arg0] = count();
	@fail_err[arg0, arg4] = count();
}
' -c "mkdir -p $TESTDIR/alloc && dd if=/dev/zero of=$TESTDIR/alloc/f bs=1k count=500 && sync"
```

Expected: `@attempts` and `@success` both non-zero; `@failures` typically zero
on a roomy filesystem. `arg4` is the errno (28 = ENOSPC, 5 = EIO).

Note: `alloc` and `alloc-success` are different events (attempt vs result), not
duplicates; `alloc` does not fire again on success.

## 3. Reallocation failure (ffs_realloccg)

`realloccg-fail` covers terminal failures of fragment/block reallocation
(extend-in-place or move). It is separate from `alloc-fail` because
`ffs_realloccg` is a distinct operation and its propagated bread()/chkdq()
errors are not allocation-space failures. Internal retries are not reported.

```
dtrace -q -P ufs -n '
ufs::ffs_realloccg:realloccg-fail {
	@realloc_fail[arg0, arg5] = count();
}
' -c "mkdir -p $TESTDIR/realloc && dd if=/dev/zero of=$TESTDIR/realloc/f bs=1k count=1000"
```

Expected: this probe may not fire in a normal workload; its absence is not an
error. It is a failure-only probe.

## 4. Inode allocation and freeing

`inode-alloc` fires after an inode number is granted (before vnode
materialization). `inode-alloc-fail` fires on terminal ENOSPC/ENXIO.
`inode-free` fires after the inode's in-core free-map bit is cleared (logical
free), before any deferred softdep free or writeback. `free` is the request
entering `ffs_vfree()` and is separate from the actual free-map update.

```
dtrace -q -P ufs -n '
ufs::ffs_valloc:inode-alloc {
	@inode_alloc[arg1] = count();
}
ufs::ffs_valloc:inode-alloc-fail {
	@inode_alloc_fail[arg0, arg1] = count();
}
ufs::ffs_freefile:inode-free {
	@inode_free[arg1] = count();
}
ufs::ffs_vfree:free {
	@free_req[arg1] = count();
}
' -c "mkdir -p $TESTDIR/inodes && for i in 1 2 3 4 5; do echo x > $TESTDIR/inodes/f\$i; done && rm -f $TESTDIR/inodes/f*"
```

Expected: `@inode_alloc` and `@inode_free` non-zero; `@free_req` non-zero and
roughly equal to allocations; `@inode_alloc_fail` typically zero. Here `arg1`
is the `mode` argument (not the inode number) for these probes — read the
argument table for exact positions. `inode-free` and `free` are different
lifecycle points (free-map update vs request); both may fire for one unlink.

## 5. Block mapping (bmap) — lookups, high-frequency

`bmap` reports every logical-to-physical mapping resolution, including reads
and unmapped holes (`arg2 == -1`). It is high-frequency; filter/aggregate.

```
dtrace -q -P ufs -n '
ufs::ufs_bmaparray:bmap /arg2 > 0/ {
	@mapped[arg0] = count();
}
ufs::ufs_bmaparray:bmap /arg2 == -1/ {
	@holes[arg0] = count();
}
' -c "cat $TESTDIR/alloc/f > /dev/null"
```

Expected: `@mapped` non-zero; `@holes` may be non-zero if the file has
unwritten/hole regions. `bmap` is a lookup, not an allocation; it can fire for
reads and does not imply a new block was allocated.

## 6. Indirect block allocation (indir-update)

`indir-update` fires when an indirect block is allocated and installed into the
inode's `di_ib` (single-level indirect in the UFS2 path). It is **not** complete
coverage of all indirect-block activity (see audit limitations). A file large
enough to need indirect blocks triggers it.

```
dtrace -q -P ufs -n '
ufs::ffs_balloc_ufs2:indir-update {
	@indir_level[arg3] = count();
}
' -c "dd if=/dev/zero of=$TESTDIR/big bs=1k count=300000"
```

Expected: `@indir_level` non-zero (level 1 for single indirect) once the file
exceeds the direct-block range. A small file will not fire it.

## 7. Inode metadata updates (inode-update) — entry, not completion

`inode-update` fires on entry to `ffs_update` when the inode is dirty.
`arg1` (`waitfor`) is non-zero for a synchronous update request. It does **not**
indicate I/O completion or stable storage.

```
dtrace -q -P ufs -n '
ufs::ffs_update:inode-update /arg1 != 0/ { @update_sync = count(); }
ufs::ffs_update:inode-update /arg1 == 0/ { @update_lazy = count(); }
' -c "sync; echo more >> $TESTDIR/alloc/f; sync"
```

Expected: both counters may be non-zero. Neither proves durable completion.

## 8. Soft Updates dependency creation and map-write completion

Requires a UFS filesystem mounted with soft updates (default on UFS2; verify
with `fstabs`/`tunefs -p` or the mount options). These are creation/completion
events, not I/O completion.

Creation (from the softdep setup functions):

```
dtrace -q -P ufs -n '
ufs::softdep_setup_inomapdep:dep-inomap { @dep_inomap[arg1] = count(); }
ufs::softdep_setup_blkmapdep:dep-blkmap { @dep_blkmap[arg1] = count(); }
ufs::softdep_setup_inofree:dep-inofree { @dep_inofree[arg1] = count(); }
ufs::softdep_setup_blkfree:dep-blkfree { @dep_blkfree[arg1] = count(); }
' -c "touch $TESTDIR/sd1 && echo hi > $TESTDIR/sd1 && rm $TESTDIR/sd1"
```

Map-write completion (from `handle_written_bmsafemap`), when the cylinder-group
map buffer is written successfully:

```
dtrace -q -P ufs -n '
ufs::handle_written_bmsafemap:dep-complete {
	@dep_complete_cg[arg0] = count();
}
' -c "sync"
```

`arg1` on the creation probes is the dependency type (1=inode map,
2=block map, 3=inode free, 4=block free). `dep-complete` fires only on a
successful map write (`WRITESUCCEEDED`); it reports map-write completion, not
completion of every individual dependency nor durable storage of all metadata.
Dependency completion/cancellation beyond the map-write point is intentionally
not instrumented (see audit limitations).

## 9. Compact smoke test

Set `TESTDIR` to a verified UFS directory first (see section 0). This exercises
allocation, inode activity, mapping, and an update in one run. Soft Updates
probes are only included for a soft-updates-enabled filesystem.

```sh
#!/bin/sh
set -e
: "${TESTDIR:?set TESTDIR to a verified UFS directory}"
mkdir -p "$TESTDIR/smoke"
dd if=/dev/zero of="$TESTDIR/smoke/f" bs=1k count=2000 status=none
sync
echo appended >> "$TESTDIR/smoke/f"
sync
rm -f "$TESTDIR/smoke/f"
sync
```

Run with:

```
dtrace -q -P ufs -n '
ufs::ffs_alloc:alloc           { @a = count(); }
ufs::ffs_alloc:alloc-success   { @s = count(); }
ufs::ffs_valloc:inode-alloc    { @ia = count(); }
ufs::ffs_freefile:inode-free   { @ifr = count(); }
ufs::ufs_bmaparray:bmap        { @bm = count(); }
ufs::ffs_update:inode-update   { @iu = count(); }
END { print(@a); print(@s); print(@ia); print(@ifr); print(@bm); print(@iu); }
' -c "mkdir -p $TESTDIR/smoke && dd if=/dev/zero of=$TESTDIR/smoke/f bs=1k count=2000 && sync && echo x >> $TESTDIR/smoke/f && sync && rm -f $TESTDIR/smoke/f && sync"
```

Expected: `@a`, `@s`, `@ia`, `@bm`, `@iu` non-zero; `@ifr` non-zero after the
delete. `@a` should be >= `@s` (attempts include any that later fail, though
on a roomy FS they should match closely). Do not assume every probe fires for
every workload; failure probes (`alloc-fail`, `realloccg-fail`,
`inode-alloc-fail`) are expected to be absent in normal operation.

## 10. Why a probe might not fire

- The filesystem is not UFS/FFS (e.g. tmpfs, ZFS, NFS) — no FFS code runs.
- The operation took a path that does not call the probed function (e.g. a
  block already mapped, so no `bmap`-then-allocate; or `bmap` fires on lookups
  but not every allocation).
- Soft Updates is not enabled — `dep-*` probes do not fire.
- The workload is too small to need indirect blocks (`indir-update` absent).
- Failure probes are failure-only and normally do not fire; ENOSPC must be
  tested on a disposable full filesystem, not by filling a production one.
- `bmap` is high-frequency and may be filtered/aggregated; use counts, not
  per-event prints.

## Limitations (see audit for detail)

- Probes report in-core/logical events, not physical I/O completion or stable
  storage. Use the generic `io` provider for I/O start/completion.
- `inode-update` is entry to the update path, not write completion.
- `bmap` is a lookup (reads included), not an allocation.
- `indir-update` covers the single-level indirect allocation in the UFS2
  `ffs_balloc_ufs2` path, not every indirect-block operation.
- Soft Updates instrumentation covers dependency creation and the cylinder-
  group map-write completion; completion/cancellation of individual
  dependencies and free eligibility are not instrumented (documented in the
  audit).