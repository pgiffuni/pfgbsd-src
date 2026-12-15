# Phase U.3.2 — Linux-first userland architecture

Implements the design mandated by U.3.1's gate verdict: growfs-specific
logic (`sbin/growfs/ext2_growfs.{c,h}`, portable core) on top of
libext2fs-shaped interfaces, developed and layout-tested on Linux,
transferred to FreeBSD in U.3.7. Until the libext2fs merge from
`ext2fs-user-tools` lands in this tree, the backend carries its own
on-disk struct definitions and checksum implementations (BSD-licensed,
derived from in-tree kernel sources' *algorithms*, verified bit-exact
against both the kernel-derived Python model and the branch's shared
code in U.3.1). Swapping in libext2fs later is mechanical: SB/GD/block
I/O and the pure checksum functions have identical signatures/semantics.

## Three layers

```
        +---------------------+   read-only    +----------------------+
        |  Layer A: planner   | -------------->|  struct eg_plan      |
        |  ext2_grow_plan()   |  (no writes)  |  geom, GDs, backups, |
        |  ext2_grow_validate |               |  relocations, counts |
        +---------------------+               +----------+-----------+
                                                           |
        +---------------------+   executes    v
        |  Layer B: executor  | ---------->  block writes (itable,
        |  ext2_grow_execute  |               bitmaps, GDTs, backups,
        +---------------------+               relocated metadata)
                                                           |
        +---------------------+   commit      v
        |  Layer C: commit    | ---------->  validate -> SB pwrite
        |  ext2_grow_commit   |               (single) -> sync
        +---------------------+
```

- **A. Planner** — pure computation over a loaded SB+GDT snapshot:
  geometry (§U.2 formulas), reserved-GDT consumption, relocation plan,
  flex placement, backup list, checksum seed. Produces a complete plan;
  performs **zero writes**. All rejection paths (features, overflow,
  capacity, overlap, relocation space) happen here, pre-write.
- **B. Executor** — writes everything except the primary SB, in the
  U.2-proven order: relocated metadata final images → new itables →
  new/updated bitmaps → primary GDT → backup GDTs → backup SBs.
- **C. Commit** — re-validates the in-memory final state (counts ==
  sum of gd counters, all checksums recomputed), writes the primary SB
  with a **single** `pwrite` of the full 1024-byte SB (improving on
  e2fsprogs' field-wise update documented in U.2 §3), then `fsync`.
  Success is reported only after sync succeeds. Ordinary device writes
  are not atomic; a torn SB write is detectable via SB checksum and
  recoverable from backups (U.2 fault-injection evidence).

## Interfaces (portable core, `sbin/growfs/ext2_growfs.h`)

```c
struct eg_io {           /* platform seam: byte-offset I/O */
    void *ctx;
    ssize_t (*pread)(void *, void *, size_t, off_t);
    ssize_t (*pwrite)(void *, const void *, size_t, off_t);
    int     (*sync)(void *);
    int     (*probe)(void *, off_t, size_t); /* last-block check, optional */
};
int ext2_grow_plan(const struct eg_io *, uint64_t target_bytes,
    struct eg_plan **out);            /* Layer A (+load/validate)   */
int ext2_grow_validate(const struct eg_plan *);   /* invariant re-check */
int ext2_grow_execute(struct eg_plan *);          /* Layer B      */
int ext2_grow_commit(struct eg_plan *);           /* Layer C      */
void ext2_grow_plan_free(struct eg_plan *);
```

`struct eg_plan` carries: original SB (raw + decoded geometry), target
geometry, in-memory GD array (host order, 64-bit-ready fields but
32-byte serialization in current scope), per-group block bitmaps for
groups the plan modifies, relocation list `{group, kind, from, to}`,
backup group list, new SB field values, feature-derived checksum mode,
`fail_after_writes` test hook (0 = disabled; used only by tests).

## Portability isolation

| Concern | Linux (this phase) | FreeBSD (U.3.7) |
|---|---|---|
| Device size | `stat` regular file size / `BLKGETSIZE64` ioctl | `DIOCGMEDIASIZE` |
| Mount detection | `/proc/mounts` match (refuse RW-mounted, reload if RO) | `getmntpoint`/`statfs` fstype==ext2fs, RO check |
| Reload | — (Linux tests operate offline; mount afterwards) | new `chkdoreload` variant with `fstype=ext2fs` |
| Flush | `fsync(2)` | `fsync(2)` |
| Exclusive access | `flock(LOCK_EX\|NB)` (advisory, best-effort) | same + GEOM access checks via mount layer |
| Endian | `<endian.h>` `htole*` | `<sys/endian.h>` `htole*` |

The core (`ext2_growfs.c`) uses only POSIX `pread/pwrite`, stdint,
and the `eg_io` vtable — no OS headers beyond types. All platform code
lives in the CLI/test driver (`tests/ext2_growfs_test.c` on Linux;
`growfs.c` integration on FreeBSD).

## Scope of the portable implementation (v1)

Supported: rev1, desc_size==32 (!64bit), frag==block, bpg==bsize*8
(kernel rule), sparse_super and sparse_super2, flex_bg (within-reserved
growth), uninit_bg/gdt_csum/metadata_csum/metadata_csum_seed in kernel-
legal combinations, last-group completion, new groups, backup creation.

Rejected pre-write: 64bit, meta_bg, needs_recovery/errors state,
has_journal/journal_dev, bigalloc, snapshot/exclude, encrypt and other
unknown incompat bits, rocompat outside kernel-supported set,
GDT_CSUM+METADATA_CKSUM combo, sparse_super+sparse_super2 combo,
flex_bg combined with beyond-reserved relocation, relocation that would
need to displace inode-table blocks, shrink/no-growth, overflow,
target > device size.

## Testing strategy (Linux)

Planner unit tests (geometry tables incl. U.2 boundary cases) plus
end-to-end image tests: mkfs fixtures (e2fsprogs, oracle only) → grow
with the prototype → `e2fsck -fn` clean → `dumpe2fs` geometry vs plan →
file-content hashes preserved → Linux loop-mount RO/RW exercise where
permitted → fault injection at each write stage with recovery
classification per U.2 §3.2. FreeBSD acceptance remains U.3.7.

## Gate note

U.3.1's condition — *no growfs production implementation until checksum
and atomic-read decisions are documented* — is satisfied by
`userland-growfs-u3-libext2fs-merge.md` (this commit series). The
prototype in `sbin/growfs/ext2_growfs.{c,h}` is **not** wired into the
FreeBSD `growfs` Makefile or `main()` dispatch yet; that wiring is part
of the U.3.7 transfer, after the libext2fs merge lands.
