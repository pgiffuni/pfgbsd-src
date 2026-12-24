# ext2fs SDT Provider Documentation

## Provider Overview

**Provider Name**: `ext2fs`

**Purpose**: Provides DTrace probes for monitoring ext2fs filesystem operations including inode lifecycle, orphan management, soft updates dependency tracking, allocation events, and error conditions.

## Probe Naming Conventions

- Provider name: `ext2fs`
- Module name: `ext2fs` (matches provider)
- Function names: Real C function names where the probe fires
- Probe names: Descriptive, lowercase with underscores; no redundant `ext2_` prefix (provider name provides namespace)
- Diagnostic probes: Use `trace` correlator with descriptive suffix
- Operational probes: Descriptive names describing the event

## Probe Catalogue

See `audit/ext2fs-sdt-provider-audit.md` for the complete probe catalogue with arguments and types.

## Using the Probes

### Listing Available Probes

```bash
dtrace -l -P ext2fs
```

### Listing with Details

```bash
dtrace -lv -P ext2fs
```

### Example: Trace Inode Allocations

```bash
dtrace -n 'ext2fs:::inode_alloc { printf("inode_alloc: ino=%d mode=%o\n", arg0, arg1); }'
```

### Example: Track Orphan Lifecycle

```bash
dtrace -qn '
ext2fs:::orphan_add { @add[args[0]] = count(); }
ext2fs:::orphan_release { @release[args[0]] = count(); }
END {
    printa("Orphan add counts:\n", @add);
    printa("Orphan release counts:\n", @release);
}
'
```

### Example: Monitor Allocation Failures

```bash
dtrace -qn '
ext2fs:::ext2_blkfree_bad_block /arg1 != 0/ {
    printf("Bad block free: ino=%d blk=%d\n", arg0, arg1);
}
'
```

## Building with SDT Probes

The ext2fs SDT probes require the `KDTRACE_HOOKS` kernel build option:

```bash
# Kernel build
make KERN_OPTS="... MKDTRACE_HOOKS ..."

# Or add to kernel config:
options KDTRACE_HOOKS

# Module build
cd sys/modules/ext2fs
make KERN_OPTS="... MKDTRACE_HOOKS .."
```

## Platform Limitations

- **ARM64 + GCC**: SDT probes are not compiled into kernel modules built with GCC on aarch64 due to a GCC limitation (see `sys/sys/sdt.h` comment). Use clang or build into the kernel instead of as a module.
- **KDTRACE_HOOKS required**: Without this option, all SDT macros expand to no-ops and no probes are available.

## Test Script

Run `tests/sys/fs/ext2fs/ext2fs-orphan-sdt-test.sh` to exercise the orphan/inode SDT probes:

```bash
./tests/sys/fs/ext2fs/ext2fs-orphan-sdt-test.sh <ext2-image> [mountpoint]
```

The test:
1. Mounts an ext2fs image
2. Verifies SDT probes are available
3. Runs a workload that creates and deletes files while open (triggering orphan add/release)
4. Uses DTrace to count probe firings
5. Verifies key probes fired during the workload
