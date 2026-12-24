# ext2fs SDT Provider Build & Portability Report

## Build Requirements

The ext2fs SDT probes require the `KDTRACE_HOOKS` kernel build option. Without this option, all SDT macros expand to no-ops and no probes are available.

### Kernel Build

```bash
cd /usr/src
make KERN_OPTS="... MKDTRACE_HOOKS ..." buildkernel
```

Or add to kernel config:

```
options KDTRACE_HOOKS
```

### Module Build

```bash
cd /usr/src/sys/modules/ext2fs
make KERN_OPTS="... MKDTRACE_HOOKS .."
```

The `sys/modules/ext2fs/Makefile` includes `opt_ext2fs_failpoints.h` which requires the `EXT2FS_FAILPOINTS` option to be defined in `sys/conf/options`.

## Platform Compatibility

| Architecture | Compiler | Build Type | Probes Available | Notes |
|--------------|----------|------------|------------------|-------|
| amd64 | clang | kernel | Yes | Full support |
| amd64 | clang | module | Yes | Full support |
| aarch64 | clang | kernel | Yes | Full support |
| aarch64 | clang | module | Yes | Full support |
| aarch64 | GCC | kernel | Yes | Full support |
| aarch64 | GCC | module | **No** | GCC cannot compile SDT probes in kernel modules (see `sys/sys/sdt.h:215-219`) |

## Build Configuration

### Required Options

- `KDTRACE_HOOKS` - Required for SDT probes to function

### Optional Options

- `MKDTRACE_HOOKS` - Kbuild variable that enables `KDTRACE_HOOKS`
- `EXT2FS_FAILPOINTS` - Required for test/fault-injection probes

## Verification

### Check Probe Availability

```bash
# After building and booting with KDTRACE_HOOKS:
dtrace -l -P ext2fs
```

### Verify Module Symbols

```bash
# Check that ext2fs module exports SDT symbols
nm -g /boot/modules/ext2fs.ko | grep sdt_
```

### Check dmesg for Probe Registration

```bash
dmesg | grep -i sdt
```

## Files Modified

| File | Change |
|------|--------|
| `sys/conf/options` | Added `EXT2FS_FAILPOINTS` option |
| `sys/conf/NOTES` | Documented `EXT2FS_FAILPOINTS` option |
| `sys/fs/ext2fs/ext2fs_opts.h` | New file - includes opt header |
| `sys/fs/ext2fs/ext2fs_failpoint.h` | New file - fail point definitions |
| `sys/fs/ext2fs/ext2_softdep.h` | Includes ext2fs_failpoint.h |
| `sys/fs/ext2fs/ext2_softdep.c` | Added SDT probes for dep lifecycle |
| `sys/fs/ext2fs/ext2_balloc.c` | Anchored all SDT probes |
| `sys/fs/ext2fs/ext2_csum.c` | Anchored all SDT probes |
| `sys/fs/ext2fs/ext2_extattr.c` | Anchored all SDT probes |
| `sys/fs/ext2fs/ext2_extents.c` | Anchored all SDT probes |
| `sys/fs/ext2fs/ext2_hash.c` | Anchored SDT probe |
| `sys/fs/ext2fs/ext2_htree.c` | Anchored SDT probe |
| `sys/fs/ext2fs/ext2_inode_cnv.c` | Anchored all SDT probes |
| `sys/fs/ext2fs/ext2_lookup.c` | Anchored all SDT probes |
| `sys/fs/ext2fs/ext2_vfsops.c` | Anchored all SDT probes |
| `sys/fs/ext2fs/ext2_vnops.c` | Anchored SDT probe |
| `sys/modules/ext2fs/Makefile` | Added opt_ext2fs_failpoints.h |

## Test Script

Run `tests/sys/fs/ext2fs/ext2fs-orphan-sdt-test.sh` to verify probe functionality:

```bash
./tests/sys/fs/ext2fs/ext2fs-orphan-sdt-test.sh <ext2-image> [mountpoint]
```

Requires a kernel built with `KDTRACE_HOOKS` and DTrace support.
