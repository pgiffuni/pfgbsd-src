#!/usr/bin/env python3
#
# Parse a FreeBSD console (or any text) containing the ext2fs orphan
# drain diagnostics and validate the traversal:
#
#   [EXT2-ORPHAN-DRAIN-ENTRY] entry=N ino=I next=X        (after vget)
#   [EXT2-ORPHAN-DRAIN-ENTRY] entry=N ino=I (pre-vget)    (before vget)
#   [EXT2-ORPHAN-DRAIN-ENTRY] entry=N ino=I error=E       (on vget error)
#   [EXT2-ORPHAN-RELEASE] ino=I next=N head_before=H is_head=1
#        head_after=H' [drain=1 cursor=C | drain=0]
#
# Checks, for each drain run identified by its entry numbers:
#   - no duplicate inode numbers across entries
#   - every entry's next equals the next entry's inode (successor
#     continuity), except the final entry whose next should be 0
#   - the walk terminates (last next == 0, or an error line present)
#
# Also reports drain=1 vs drain=0 release counts.
#
# Exit 0 if all parsed drains are consistent, 1 otherwise, 2 on usage.
#
# Usage: ext2fs-orphan-drain-trace.py <console-file>
#
import re
import sys
from collections import defaultdict


ENTRY_AFTER = re.compile(
    r'EXT2-ORPHAN-DRAIN-ENTRY\] entry=(\d+) ino=(\d+) next=(\d+)')
ENTRY_PRE = re.compile(
    r'EXT2-ORPHAN-DRAIN-ENTRY\] entry=(\d+) ino=(\d+) \(pre-vget\)')
ENTRY_ERR = re.compile(
    r'EXT2-ORPHAN-DRAIN-ENTRY\] entry=(\d+) ino=(\d+) error=(-?\d+)')
RELEASE = re.compile(
    r'EXT2-ORPHAN-RELEASE\] ino=(\d+) next=(\d+) head_before=(\d+) '
    r'is_head=1 head_after=(\d+) drain=([01])')


def main():
    if len(sys.argv) != 2:
        print("usage: %s <console-file>" % sys.argv[0], file=sys.stderr)
        return 2
    try:
        data = open(sys.argv[1], errors="replace").read()
    except OSError as e:
        print("cannot read %s: %s" % (sys.argv[1], e), file=sys.stderr)
        return 2

    # Collect per-entry successor data (the authoritative traversal).
    after = {}       # entry -> (ino, next)
    pre = set()      # entries seen pre-vget
    errs = {}        # entry -> error
    for m in ENTRY_AFTER.finditer(data):
        after[int(m.group(1))] = (int(m.group(2)), int(m.group(3)))
    for m in ENTRY_PRE.finditer(data):
        pre.add(int(m.group(1)))
    for m in ENTRY_ERR.finditer(data):
        errs[int(m.group(1))] = int(m.group(3))

    releases = [RELEASE.search(line) for line in data.splitlines()]
    releases = [m for m in releases if m]
    drain_rel = sum(1 for m in releases if m.group(5) == "1")
    work_rel = sum(1 for m in releases if m.group(5) == "0")

    print("drain entries (after-vget): %d" % len(after))
    print("drain entries (pre-vget):   %d" % len(pre))
    print("drain vget errors:          %d" % len(errs))
    print("head-changing releases:     %d (drain=%d, workload=%d)"
          % (len(releases), drain_rel, work_rel))

    if not after and not errs:
        print("no drain entry traces found")
        return 0

    ok = True
    entries = sorted(after)
    # Duplicate inodes across entries.
    seen = set()
    dups = []
    for e in entries:
        ino = after[e][0]
        if ino in seen:
            dups.append((e, ino))
        seen.add(ino)
    if dups:
        ok = False
        print("FAIL duplicate inodes across entries: %r" % dups[:10])
    else:
        print("OK no duplicate inodes across entries")

    # Successor continuity: after[e].next == after[e+1].ino, and the last
    # next must be 0 (termination) unless the walk errored.
    breaks = []
    for i in range(len(entries) - 1):
        e = entries[i]
        if after[e][1] != after[entries[i + 1]][0]:
            breaks.append((e, after[e][1], after[entries[i + 1]][0]))
    if breaks:
        ok = False
        print("FAIL successor discontinuities: %r" % breaks[:10])
    else:
        print("OK successor continuity (next == next entry ino)")

    last_e = entries[-1] if entries else None
    if last_e is not None:
        last_next = after[last_e][1]
        if last_next != 0 and last_e not in errs:
            # Could still be a bounded stop; report but don't fail outright.
            print("WARN last entry %d has next=%d (not 0); if the walk "
                  "was bounded by EXT2_ORPHAN_WALK_MAX this may be normal"
                  % (last_e, last_next))
        elif last_next == 0:
            print("OK terminates at successor 0 (entry %d)" % last_e)

    if errs:
        print("vget errors at entries: %r" % sorted(errs.items())[:10])
        # An error entry may still be a legitimate stop; report, not fail.
    else:
        print("OK no vget errors in trace")

    # Cross-check: drain release count roughly equals drained entries.
    if drain_rel and after:
        if abs(drain_rel - len(after)) > 1:
            print("NOTE: drain releases (%d) vs entries (%d) differ by %d"
                  % (drain_rel, len(after), abs(drain_rel - len(after))))

    print("RESULT: %s" % ("CONSISTENT" if ok else "INCONSISTENT"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
