# UFS SDT provider: example D scripts and verification

Requires a DTrace-enabled FreeBSD kernel/module with the UFS provider loaded
(FFS built in, or `ffs` loaded). The provider is named `ufs`.

## Probe naming (empty module)

Every probe is defined with an empty module field, e.g.

```c
SDT_PROBE_DEFINE4(ufs, , ffs_alloc, alloc, ...);
```

so the DTrace identity is `provider::function:probe` — note the **empty
module** between the provider and the function, i.e. `ufs::` (two colons),
not `ufs:`. A three-component `ufs:ffs_alloc:alloc` would be read as an
explicit (but non-existent) module named `ffs_alloc` and will not match.
Use the four-component forms below.

List probes and their argument types:

```sh
kldload dtraceall
dtrace -l  -P ufs
dtrace -lv -P ufs
```

## 1. Block allocation and freeing (create/write/truncate)

Tracks allocation attempts and failures for a single filesystem, showing the
inode, logical block, size and flags.

```
#pragma D script_cleanup

ufs::ffs_alloc:alloc
/pid == $target/
{
	@alloc[args->ino, args->lbn] = count();
}

ufs::ffs_alloc:alloc__fail
/pid == $target/
{
	@fail[args->ino] = count();
}
```

Run under a workload, e.g.:

```sh
dtrace -q -P ufs -n '
ufs::ffs_alloc:alloc { @alloc[args->ino] = count(); }
ufs::ffs_alloc:alloc__fail { @fail[args->ino] = count(); }
' -c 'dd if=/dev/zero of=/tmp/uftest bs=1k count=2000'
```

## 2. Inode allocation and reclamation

```
dtrace -q -P ufs -n '
ufs::ffs_valloc:inode__alloc { @inodes[args->mode] = count(); }
ufs::ffs_freefile:inode__free { @freed[args->mode] = count(); }
' -c 'touch /tmp/a /tmp/b /tmp/c && rm -f /tmp/a /tmp/b /tmp/c'
```

`mode` is the inode mode/type (`IFREG`, `IFDIR`, ...); low bits are the file
type. Compare `@inodes` and `@freed` to see churn.

## 3. Block mapping (logical -> physical)

```
dtrace -q -P ufs -n '
ufs::ufs_bmaparray:bmap /args->pbn > 0/ {
	@maps[args->ino] = count();
}
' -c 'cat /etc/hosts > /dev/null'
```

`pbn` is the physical block; `-1` means not yet allocated (hole). Filtering
`pbn > 0` shows only mapped data blocks.

## 4. Indirect block allocation (extent/indirect growth)

```
dtrace -q -P ufs -n '
ufs::ffs_balloc_ufs2:indir__update {
	@indir[args->level] = count();
}
' -c 'dd if=/dev/zero of=/tmp/big bs=1k count=300000'
```

A file larger than the direct-block range (12 direct blocks) creates indirect
blocks; `level` is the indirection level (1 for single indirect). `@indir[1]`
should become non-zero.

## 5. Cylinder group block allocation/release

```
dtrace -q -P ufs -n '
ufs::ffs_alloccgblk:cg__alloc { @cgalloc[args->cg] = count(); }
ufs::ffs_blkfree_cg:cg__free   { @cgfreed[args->cg] = count(); }
' -c 'dd if=/dev/zero of=/tmp/g bs=1k count=50000'
```

## 6. Inode updates (metadata writes)

```
dtrace -q -P ufs -n '
ufs::ffs_update:inode__update { @sync = args->waitfor != 0; }
'
```

`waitfor` is non-zero for a synchronous inode write. Counting by
`args->waitfor` separates synchronous from lazy writes.

## 7. Soft updates dependency creation (separate stage)

Only fires on filesystems mounted with soft updates (`softdep`). The dependency
probes are emitted from the `softdep_setup_*` functions, so their function field
is that function (the provider is still `ufs`, module empty):

```
dtrace -q -P ufs -n '
ufs::softdep_setup_inomapdep:dep__inomap  { @dep_inomap[args->type] = count(); }
ufs::softdep_setup_blkmapdep:dep__blkmap  { @dep_blkmap[args->type] = count(); }
ufs::softdep_setup_inofree:dep__inofree   { @dep_inofree[args->type] = count(); }
ufs::softdep_setup_blkfree:dep__blkfree   { @dep_blkfree[args->type] = count(); }
' -c 'touch /tmp/s1 && echo hi > /tmp/s1 && rm /tmp/s1'
```

`type` is `UFS_DDTYPE_INODEMAP` (1), `UFS_DDTYPE_BLKMAP` (2),
`UFS_DDTYPE_INOFREE` (3) or `UFS_DDTYPE_BLKFREE` (4). These are creation
events only.

## 8. Combined smoke script

```
dtrace -q -P ufs -n '
ufs::ffs_alloc:alloc           { @a = count(); }
ufs::ffs_alloc:alloc__fail     { @f = count(); }
ufs::ffs_valloc:inode__alloc   { @ia = count(); }
ufs::ffs_freefile:inode__free  { @ifr = count(); }
ufs::ufs_bmaparray:bmap        { @bm = count(); }
ufs::ffs_update:inode__update  { @iu = count(); }
END { print(@a); print(@f); print(@ia); print(@ifr); print(@bm); print(@iu); }
' -c 'mkdir -p /tmp/ud && echo hello > /tmp/ud/f && sync && rm -rf /tmp/ud'
```

Expected: `@a`, `@ia`, `@bm`, `@iu` non-zero; `@f` typically zero on a
roomy filesystem.

## Limitations / notes

- Probes fire at the in-core state-change point, before the eventual buffer
  writeback, so counts reflect logical operations, not disk I/O completions
  (those are covered by the generic `io` provider).
- `bmap` fires for every mapping lookup, including reads; it is
  high-frequency. Use aggregations/filters as above.
- The softdep probes require a soft-updates-enabled mount; on a
  non-softdep UFS they will not fire.
- `alloc-fail` reports `ENOSPC` for the current `ffs_alloc` failure path;
  `ffs_realloccg` failures are not separately reported in this stage.