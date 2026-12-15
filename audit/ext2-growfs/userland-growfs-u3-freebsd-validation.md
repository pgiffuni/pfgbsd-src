# Phase U.3.7 (preparation) — FreeBSD transfer and acceptance package

Status: **prepared on Linux; no FreeBSD execution performed yet.**
This document is the transfer package for the FreeBSD host. Every
FreeBSD-side row below is **NOT RUN** until executed there; Linux
results are listed only as the expected baseline.

## 1. Package under transfer

| Commit | Contents |
|---|---|
| `2ad5fad0f67` | Kernel: MNT_RELOAD safe for filesystem growth (Phase K) |
| `99ed7345d52` | U.3.0 baseline + U.3.1 libext2fs integration audit (gate) |
| `27cd8d31b7d` | U.3.2 portable architecture |
| `2efe45c0f86` | Portable backend `sbin/growfs/ext2_growfs.{c,h}` + Linux test driver/script |
| `ebff62d6782` | U.3.3–U.3.6 implementation/crash/format-edge report |
| *(this commit)* | Repeated-growth regression (REP/REL sequences) + this transfer report |

Experiment images: `/tmp/kilo/u2/images/` on the WSL host (SHA-256 in
U.2 report §8) — regenerate on FreeBSD with the commands in §4 rather
than transferring binaries. Linux results in `ebff62d6782` §8/U.3.5 are
the expected baseline for every row.

## 2. FreeBSD-side prerequisites (in order, separate commits)

1. **Merge libext2fs** (`realchonk/freebsd-src@00350bf779b` or its
   successor) into this tree with the U.3.1 reconciliation:
   pure checksum functions taken over; kernel ext2_csum.c wrappers keep
   Phase-K `ext2_gd_load()` + bounds checks + allocator EXT2_LOCK
   bracketing. The U.3.1 harness (`/tmp/kilo/u3/`, algorithms) becomes a
   kernel regression check: after merge, recompute checksums under the
   merged kernel build via mount/reload tests below — do not weaken any
   Phase-K synchronization in the merge.
2. **Wire into growfs:** `sbin/growfs/Makefile` add `ext2_growfs.c`,
   `LIBADD=ext2fs`; `main()` probe dispatch (ext2 magic at byte 1080)
   before `sbget()`; platform layer implementing `eg_io` with
   `DIOCGMEDIASIZE`, plus mount-state gate (device unmounted, or mounted
   `ext2fs` RO; refuse RW-mounted like the kernel reload contract);
   ext2 reload helper (new `chkdoreload` variant with `fstype=ext2fs` —
   do not change the ffs-hardcoded `lib/libutil/mntopts.c` behavior);
   man page section in `growfs.8`.
3. **Build:** `make -C sbin/growfs` (and kernel `make buildkernel`
   after step 1); record compiler/build results verbatim.

## 3. Acceptance matrix (FreeBSD host — all rows NOT RUN)

For every generated image: mount is **not** sufficient. Required per
image: mount RO → grow externally (zvol resize + growfs, or growfs on
the RO-mounted device followed by reload) → verify geometry via
`mount`/`df` → remount RW if applicable → create files until inodes
land in newly added groups → create/delete/rename/directory ops →
clean unmount → independent check (`fsck_ext2fs` if merged, else
e2fsprogs `e2fsck -fn` from ports) clean.

| # | Image / operation | Linux baseline | FreeBSD result |
|---|---|---|---|
| 1 | Basic growth 16M→24M (metadata_csum) | e2fsck clean | **NOT RUN** |
| 2 | Within-last-group (+1 block) | clean | **NOT RUN** |
| 3 | GDT boundary 264M (reserved 63→62) | clean | **NOT RUN** |
| 4 | Repeated growth 24→264→520→776M, resize inode each step | clean all steps | **NOT RUN** |
| 5 | Beyond-reserved relocation (crafted reserve=1: 264→520→776M) | clean all steps | **NOT RUN** |
| 6 | flex_bg growth across flex boundary | clean, placements match resize2fs | **NOT RUN** |
| 7 | sparse_super2 append-flex growth | clean | **NOT RUN** |
| 8 | Legacy gdt_csum growth | clean, crc16 verified | **NOT RUN** |
| 9 | 4K multi-group growth | clean | **NOT RUN** |
| 10 | 4K beyond-reserved relocation spot-check | **not imaged on Linux** | **NOT RUN** |
| 11 | Data preservation (200KB file across 33-group growth) | sha256 identical | **NOT RUN** |
| 12 | meta_bg / 64bit / shrink / combo rejection, device unchanged | reject pre-write | **NOT RUN** |
| 13 | Fault injection mid-execute / pre-commit / sync-fail | old geometry recoverable / committed-unconfirmed | **NOT RUN** |
| 14 | RO-mount + reload (`mount -u` reload path) after external growth | n/a (offline only) | **NOT RUN** |
| 15 | RW remount: file create/delete/rename, inode allocation in new groups, clean unmount | n/a | **NOT RUN** |
| 16 | Lazy-itable input image growth | not producible with local mke2fs | **NOT RUN** |

## 4. Reproduction commands (generate fixtures anywhere e2fsprogs exists)

```
truncate -s 16M base.img
mke2fs -q -t ext4 -b 1024 -I 256 -O "resize_inode,metadata_csum,^64bit,^has_journal,^flex_bg" base.img
# flex:        mke2fs ... -G 4 -O "...,flex_bg" flex.img   (64M)
# legacy:      -O "resize_inode,uninit_bg,^metadata_csum,^metadata_csum_seed,^64bit,^has_journal,^flex_bg"
# sparse2:     -O "sparse_super2,^64bit,^has_journal"      (16M)
# 4K:          -b 4096                                      (64M)
# crafted small-reserved (relocation): tests/craft_small_reserved.py base.img
zvol:  zfs create -s -V 16M tank/testvol; dd/mke2fs onto /dev/zvol/tank/testvol
grow:  zfs set volsize=<larger> tank/testvol   (or truncate the image file)
test:  sh sbin/growfs/tests/ext2_growfs_test.sh   (Linux; builds driver in mktemp)
```

FreeBSD-side per-image script (to be run after §2 wiring):

```
newfs_ext2fs /dev/zvol/tank/testvol        # or mke2fs-created image preloaded
mount -t ext2fs -o ro /dev/zvol/tank/testvol /mnt
zfs set volsize=24M tank/testvol           # external growth
sbin/growfs/growfs /dev/zvol/tank/testvol  # or growfs /mnt (RO reload path)
mount -u -r /mnt                            # exercise MNT_RELOAD if not done by growfs
mount -u -w /mnt
touch /mnt/newfile; mkdir /mnt/newdir; mv /mnt/newfile /mnt/newdir/
python3 -c "create files until inode >= old_inodes; stat them"   # new-group allocation
umount /mnt
fsck_ext2fs -fn /dev/zvol/tank/testvol      # or e2fsck -fn from ports
```

Record per row: exact commands, kernel messages (`dmesg`), e2fsck/fsck
output, and PASS/FAIL. Any FreeBSD-only failure (e.g. kernel
`ext2_cg_validate` rejecting a relocated layout) is a U.3.7 finding to
fix in the backend or kernel — not to paper over by relaxing kernel
validation.

## 5. Known limitations carried into U.3.7

- flex_bg + beyond-reserved relocation: planner rejects (needs
  relocation in flex-head terms; not implemented).
- Relocation displacing inode-table blocks: planner rejects.
- 64bit / meta_bg / has_journal / needs_recovery filesystems: rejected.
- Resize-inode indirection for descriptor location: never used/generated;
  contiguity + relocation is the only mechanism (matches kernel).
- No atomicity claim: single-block SB pwrite + fsync barriers only;
  torn-SB recovery relies on backups + checksums as documented.
- Lazy-itable input images: untested (see U.3.6).

## 6. Acceptance boundary

```
U.3 Linux implementation: complete (this package, repeated-growth included)
FreeBSD acceptance:         PENDING — execute §2-§4 on a FreeBSD host and
                            fill §3 with verbatim results before claiming
                            end-to-end growfs support.
```
