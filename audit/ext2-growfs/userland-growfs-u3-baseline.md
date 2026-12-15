# Phase U.3.0 — Baseline and environment audit

Date basis: 2026-12-15 (host clock). No production changes in this phase.

## Repository

| Item | Value |
|---|---|
| Repo | `pgiffuni/pfgbsd-src` (origin `git@github.com:pgiffuni/pfgbsd-src.git`) |
| Branch | `ext2-growfs` (tracking `origin/ext2-growfs`) |
| HEAD | `2ad5fad0f67` "ext2fs: make MNT_RELOAD safe for filesystem growth" |
| Parent | `71b565ebc7b` |
| Working tree | clean for tracked files; untracked (pre-existing, preserved): `.kilo/`, `audit/`, `ext2_softupdates_audit/`, `obj/` |

## Audit artifacts present

- `audit/ext2-growfs/userland-growfs-audit.md` — Phase U.1 (growfs trace, execution flow, ext2 compatibility, geometry, write order, test plan).
- `audit/ext2-growfs/userland-growfs-u2.md` — Phase U.2 (empirical reserved-GDT/relocation, write order + fault injection, flex packing, itable_unused/INODE_ZEROED, backup currency).
- U.2 experiment images preserved in `/tmp/kilo/u2/images/` (a16, a16grow,
  a16small, a16small2, big 16GiB sparse, flex/flexgrow, b, fail-*, rec-*,
  currency, legacy, d-*/g-*/sz*/z* variants) with SHA-256 manifest in the
  U.2 report §8; tooling (`parse.py`, `crclib.py`, `wlog.c`) in `/tmp/kilo/u2/`.
  Images are regenerable from the recorded commands.

## Host environment (development)

| Item | Value |
|---|---|
| OS | Ubuntu 26.04.1 LTS (Resolute Raccoon) on WSL2 |
| WSL | version 2.0.5.0, kernel 6.18.58.1-microsoft-standard-WSL2, WSLg 1.0.79 |
| gcc | 15.2.0 (Ubuntu 15.2.0-16ubuntu1) |
| clang | 21.1.8 |
| GNU make | 4.4.1 (not BSD make; FreeBSD kernel/world builds not available here) |
| Python | 3.14.4 |
| e2fsprogs | 1.47.2 (mke2fs/dumpe2fs/e2fsck/resize2fs/debugfs/tune2fs) — test oracle only |
| strace | not installed (LD_PRELOAD shim used instead in U.2) |

Target environment remains FreeBSD 15.x; no FreeBSD build/run was possible
in this environment (no BSD make toolchain / kernel `config` tool), and no
FreeBSD test results are claimed anywhere in U.3.

## Codebase state relevant to U.3

- `sbin/growfs/growfs.c` — UFS-only growfs (U.1 trace). `sbin/growfs/tests/legacy_test.pl` — mdconfig/UFS tests.
- `sys/fs/ext2fs/` kernel at `2ad5fad0f67` includes the Phase-K reload
  work: scratch-state reload, EXT2_LOCK geometry transition, atomic
  descriptor publication, `ext2_gd_load()` (ext2_extern.h:415), bitmap
  verify via `ext2_gd_load` (ext2_csum.c:498,545), EXT2_LOCK bracketing
  of bitmap verification in allocators (ext2_alloc.c), cluster-summary
  helpers, retired-GDT list.
- `lib/libext2fs` does **not** exist in this tree (see U.3.1 audit of the
  external branch). `lib/libufs` + `sys/libkern/gsb_crc32.c`/`crc16.c`
  provide userland crc32c/crc16 primitives.
- External branch audited: `realchonk/freebsd-src` `ext2fs-user-tools`
  @ `00350bf779b23db5ef88b4584d4a6affee507e60`, fetched read-only
  (merge-base with our `main`: `96691152d13`, 2026-11-08).

## Gate status

U.3.1 (libext2fs three-way integration audit) is the mandatory gate before
any growfs production implementation. Its decisions are recorded in
`userland-growfs-u3-libext2fs-merge.md`.
