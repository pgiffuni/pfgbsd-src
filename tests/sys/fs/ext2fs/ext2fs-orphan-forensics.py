#!/usr/bin/env python3
#
# Read-only forensic classification of ext2 orphan-chain / inode
# allocation damage, e.g. the inodes reported by e2fsck after the
# parallel touch/rm leak test (ext2fs5.sh).
#
# The image is opened O_RDONLY and nothing is written to it.  Run it
# on a preserved copy anyway: the point is to record the on-disk
# state before any repairing fsck can change it.
#
# For each inode of interest it reports bitmap state, on-disk
# mode/links/dtime, position and successor on the orphan chain
# (s_last_orphan followed through i_dtime, with cycle and duplicate
# detection), and any live directory reference.  It then prints the
# three free-inode counts -- superblock, sum of group descriptors,
# and a direct popcount of the inode bitmaps -- which distinguish a
# leak (all three agree, inodes unreachable) from a counter
# inconsistency (they disagree).
#
# Classification tags are hypotheses to be confirmed against runtime
# evidence (release-stage errors, fault injection, or a kernel built
# with the tracing enabled):
#
#   H1/H2  bitmap allocated, mode 0, no directory reference:
#          allocated inode number survived its lifecycle -- either
#          ext2_orphan_release failed after clearing i_mode and
#          ext2_inactive recycled the vnode anyway (H1), or
#          ext2_valloc returned an error after allocation without
#          freeing the inode number (H2).  The ESTALE hash-hit
#          trace in dmesg distinguishes H2.  Still being reachable
#          from s_last_orphan with i_dtime holding the successor
#          is the H1 signature: detach is the step after the
#          zero-mode inode write, and it never happened (or never
#          completed) for these inodes.
#   H3     inode reachable from s_last_orphan but freed, or
#          reachable while live and directory-referenced: an
#          unlocked chain splice lost an update, or a stale head
#          pointer survived into a reused inode number.
#   H4     bitmap allocated, mode != 0, links == 0, still on the
#          chain: never released (release suppressed by
#          IN_ORPHAN_UNLINK and/or the unmount drain stopped
#          before reaching it).
#
# Usage: ext2fs-orphan-forensics.py <image> [--inodes N ...]
#                                   [--max-chain N] [--no-dirscan]
#
import struct
import sys

SB_OFF = 1024
# Superblock field offsets (struct ext2fs in ext2fs.h, field order).
SB_INODES_COUNT = 0x00
SB_BLOCKS_COUNT_LO = 0x04
SB_FREE_BLOCKS_LO = 0x0C
SB_FREE_INODES = 0x10
SB_FIRST_DATA_BLOCK = 0x14
SB_LOG_BLOCK_SIZE = 0x18
SB_BLOCKS_PER_GROUP = 0x20
SB_INODES_PER_GROUP = 0x28
SB_MAGIC = 0x38
SB_REV_LEVEL = 0x4C
SB_FIRST_INO = 0x54
SB_INODE_SIZE = 0x58
SB_FEATURES_INCOMPAT = 0x60
SB_LAST_ORPHAN = 0xE8
SB_DESC_SIZE = 254
SB_BLOCKS_COUNT_HI = 256 + 0  # e4fs_bcount_hi follows the 84-byte journal backup
SB_FREE_BLOCKS_HI = 264

INCOMPAT_64BIT = 0x0080
INCOMPAT_FTYPE = 0x0002

# Dinode field offsets.
DI_MODE = 0
DI_SIZE_LO = 4
DI_DTIME = 20
DI_NLINK = 26
DI_FLAGS = 32
DI_BLOCKS = 40
DI_GEN = 100
DI_SIZE_HI = 108

EXT2_INDEX_FL = 0x00001000
EXT4_EXTENTS_FL = 0x00080000
S_IFMT = 0xF000
S_IFDIR = 0x4000
S_IFREG = 0x8000


class Image:
    def __init__(self, path):
        self.f = open(path, "rb")
        sb = self.rd(SB_OFF, 1024)
        u32 = lambda o: struct.unpack_from("<I", sb, o)[0]
        u16 = lambda o: struct.unpack_from("<H", sb, o)[0]
        if u16(SB_MAGIC) != 0xEF53:
            raise SystemExit(f"{path}: no ext2 superblock at {SB_OFF}")
        self.icount = u32(SB_INODES_COUNT)
        self.sb_free_inodes = u32(SB_FREE_INODES)
        self.sb_free_blocks = u32(SB_FREE_BLOCKS_LO)
        self.first_data_block = u32(SB_FIRST_DATA_BLOCK)
        self.bsize = 1024 << u32(SB_LOG_BLOCK_SIZE)
        self.bpg = u32(SB_BLOCKS_PER_GROUP)
        self.ipg = u32(SB_INODES_PER_GROUP)
        self.rev = u32(SB_REV_LEVEL)
        self.first_ino = u32(SB_FIRST_INO) if self.rev > 0 else 11
        if self.first_ino < 11:
            self.first_ino = 11
        self.incompat = u32(SB_FEATURES_INCOMPAT)
        self.last_orphan = u32(SB_LAST_ORPHAN)
        self.inode_size = u16(SB_INODE_SIZE) if self.rev > 0 else 128
        if self.inode_size < 128:
            self.inode_size = 128
        self.is64 = bool(self.incompat & INCOMPAT_64BIT)
        if self.is64:
            blocks = u32(SB_BLOCKS_COUNT_LO) | (u32(SB_BLOCKS_COUNT_HI) << 32)
            self.sb_free_blocks |= u32(SB_FREE_BLOCKS_HI) << 32
            self.desc_size = max(u16(SB_DESC_SIZE), 64)
        else:
            blocks = u32(SB_BLOCKS_COUNT_LO)
            self.desc_size = 32
        self.blocks_count = blocks
        self.groups = (self.icount + self.ipg - 1) // self.ipg
        # Group descriptor table: immediately follows the superblock block.
        gd_block = 2 if self.bsize == 1024 else 1
        self.gd_off = gd_block * self.bsize
        self.gds = []
        for g in range(self.groups):
            gd = self.rd(self.gd_off + g * self.desc_size, 64)
            gu32 = lambda o: struct.unpack_from("<I", gd, o)[0]
            gu16 = lambda o: struct.unpack_from("<H", gd, o)[0]
            nifree = gu16(14)
            if self.is64:
                nifree |= gu16(46) << 16
            self.gds.append({
                "b_bitmap": gu32(0) | ((gu32(32) if self.is64 else 0) << 32),
                "i_bitmap": gu32(4) | ((gu32(36) if self.is64 else 0) << 32),
                "i_table": gu32(8) | ((gu32(40) if self.is64 else 0) << 32),
                "nbfree": gu16(12) | ((gu16(44) << 16) if self.is64 else 0),
                "nifree": nifree,
                "ndirs": gu16(16) | ((gu16(48) << 16) if self.is64 else 0),
            })

    def rd(self, off, n):
        self.f.seek(off)
        data = self.f.read(n)
        if len(data) < n:
            data += b"\0" * (n - len(data))
        return data

    def block(self, bno):
        return self.rd(bno * self.bsize, self.bsize)

    def inode(self, ino):
        if ino < 1 or ino > self.icount:
            return None
        cg = (ino - 1) // self.ipg
        idx = (ino - 1) % self.ipg
        off = self.gds[cg]["i_table"] * self.bsize + idx * self.inode_size
        raw = self.rd(off, self.inode_size)
        u16 = lambda o: struct.unpack_from("<H", raw, o)[0]
        u32 = lambda o: struct.unpack_from("<I", raw, o)[0]
        size = u32(DI_SIZE_LO)
        mode = u16(DI_MODE)
        if (mode & S_IFMT) == S_IFREG:
            size |= u32(DI_SIZE_HI) << 32
        return {
            "ino": ino, "mode": u16(DI_MODE), "size": size,
            "dtime": u32(DI_DTIME), "nlink": u16(DI_NLINK),
            "flags": u32(DI_FLAGS), "gen": u32(DI_GEN),
            "blocks": [u32(DI_BLOCKS + 4 * i) for i in range(15)],
        }

    def inode_bitmap_alloc(self, ino):
        cg = (ino - 1) // self.ipg
        idx = (ino - 1) % self.ipg
        bm = self.block(self.gds[cg]["i_bitmap"])
        return bool(bm[idx // 8] >> (idx % 8) & 1)

    def block_bitmap_free_count(self):
        total = self.blocks_count - self.first_data_block
        free = 0
        bpg = self.bpg
        for cg in range(len(self.gds)):
            valid = min(bpg, total - cg * bpg)
            if valid <= 0:
                break
            bmb = self.block(self.gds[cg]["b_bitmap"])
            nbytes = (valid + 7) // 8
            ones = int.from_bytes(bmb[:nbytes], "little")
            setbits = ones.bit_count() if hasattr(ones, "bit_count") \
                else bin(ones).count("1")
            free += valid - setbits
        return free

    def allocated_dir_count(self):
        n = 0
        for ino in range(1, self.icount + 1):
            if self.inode_bitmap_alloc(ino):
                ip = self.inode(ino)
                if ip and (ip["mode"] & S_IFMT) == S_IFDIR:
                    n += 1
        return n

    def bitmap_free_count(self):
        free = 0
        for cg in range(self.groups):
            valid = min(self.ipg, self.icount - cg * self.ipg)
            bm = self.block(self.gds[cg]["i_bitmap"])
            for i in range(valid):
                if not (bm[i // 8] >> (i % 8) & 1):
                    free += 1
        return free

    # -- directory reference scan -------------------------------------
    def logical_blocks(self, ino_raw_blocks, flags, size):
        """Yield (logical_block, physical_block) for a file's blocks."""
        nblocks = (size + self.bsize - 1) // self.bsize
        if flags & EXT4_EXTENTS_FL:
            yield from self._extent_blocks(ino_raw_blocks[:15], 0, nblocks)
            return
        # Direct + single + double indirect (triple omitted: not
        # expected for directories here; noted if encountered).
        for lbn in range(min(nblocks, 12)):
            yield lbn, ino_raw_blocks[lbn]
        if nblocks <= 12:
            return
        if ino_raw_blocks[12]:
            ind = self.block(ino_raw_blocks[12])
            ptrs = struct.unpack(f"<{self.bsize // 4}I", ind)
            for i, p in enumerate(ptrs):
                if 12 + i >= nblocks:
                    return
                yield 12 + i, p
        if nblocks > 12 + self.bsize // 4 and ino_raw_blocks[13]:
            dbl = self.block(ino_raw_blocks[13])
            base = 12 + self.bsize // 4
            for p1 in struct.unpack(f"<{self.bsize // 4}I", dbl):
                if not p1:
                    continue
                ind = self.block(p1)
                for p in struct.unpack(f"<{self.bsize // 4}I", ind):
                    yield base, p
                    base += 1
                    if base >= nblocks:
                        return

    def _extent_blocks(self, raw, depth_hint, nblocks):
        # raw is the 60-byte i_block area or a leaf block's entry area
        # starting with an extent header.
        data = struct.pack("<15I", *raw) if len(raw) == 15 else raw
        magic, ecount, _max, depth = struct.unpack_from("<HHHh", data, 0)
        if magic != 0xF30A:
            return
        if depth == 0:
            base = 12
            for i in range(ecount):
                e_blk, e_len, e_hi, e_lo = struct.unpack_from(
                    "<IHHI", data, base + i * 12)
                start = e_lo | (e_hi << 32)
                if e_len & 0x8000:  # uninitialized extent handling: len-32768
                    e_len -= 0x8000
                    continue_flags = True
                for j in range(e_len):
                    if e_blk + j < nblocks:
                        yield e_blk + j, start + j
        else:
            base = 12
            for i in range(ecount):
                _blk, lo, hi, _unused = struct.unpack_from(
                    "<IHHI", data, base + i * 12)
                child = (lo | (hi << 32))
                yield from self._extent_blocks(self.block(child), depth - 1,
                                               nblocks)

    def dir_references(self, targets):
        """Map target inode -> list of (dir_ino, name) live references."""
        refs = {t: [] for t in targets}
        for ino in range(1, self.icount + 1):
            ip = self.inode(ino)
            if ip is None or (ip["mode"] & S_IFMT) != S_IFDIR:
                continue
            if not self.inode_bitmap_alloc(ino):
                continue
            indexed = bool(ip["flags"] & EXT2_INDEX_FL)
            for lbn, phys in self.logical_blocks(ip["blocks"],
                                                  ip["flags"], ip["size"]):
                if phys == 0:
                    continue
                if indexed and lbn == 0:
                    continue  # htree root: fake entries + index, not dirents
                blk = self.block(phys)
                off = 0
                while off + 8 <= self.bsize:
                    eino, reclen = struct.unpack_from("<IH", blk, off)
                    namlen = blk[off + 6]
                    if reclen < 8 or reclen % 4 or off + reclen > self.bsize:
                        break
                    if eino in refs and namlen:
                        name = blk[off + 8:off + 8 + namlen]
                        refs[eino].append(
                            (ino, name.decode("utf-8", "surrogateescape")))
                    off += reclen
        return refs


TYPE_NAMES = {0x8000: "reg", 0x4000: "dir", 0xA000: "lnk", 0x2000: "chr",
              0x6000: "blk", 0x1000: "fifo", 0xC000: "sock"}


def mode_str(mode):
    t = TYPE_NAMES.get(mode & S_IFMT, "???")
    return f"{t} {mode:04o}"


def classify(alloc, ip, chain_pos, refs):
    tags = []
    mode = ip["mode"] if ip else 0
    links = ip["nlink"] if ip else 0
    on_chain = chain_pos is not None
    if alloc and mode == 0 and links == 0 and not refs:
        where = ("still-on-chain (detach never completed)"
                 if on_chain else "off-chain")
        tags.append(f"H1/H2 lost-allocated, {where} "
                    f"(runtime ESTALE/release trace distinguishes)")
    if on_chain and not alloc:
        tags.append("H3 freed-but-still-on-chain")
    if on_chain and refs and links > 0:
        tags.append("H3 stale-link-into-live/reused-inode")
    if on_chain and alloc and mode != 0 and links == 0:
        tags.append("H4 listed-never-released")
    if alloc and mode != 0 and links > 0 and not refs:
        tags.append("unreachable-live-inode")
    if not alloc and (mode != 0 or links > 0) and refs:
        tags.append("bitmap-free-but-referenced (double-free?)")
    if not tags:
        tags.append("consistent")
    return "; ".join(tags)


def main(argv):
    args = [a for a in argv[1:] if not a.startswith("--")]
    if not args:
        print(__doc__.strip())
        return 2
    path = args[0]
    inodes = [509, 583, 723, 726]
    max_chain = None
    dirscan = True
    i = 1
    while i < len(argv):
        if argv[i] == "--inodes":
            vals = []
            i += 1
            while i < len(argv) and argv[i].lstrip("-").isdigit():
                vals.append(int(argv[i]))
                i += 1
            if vals:
                inodes = vals
            continue
        if argv[i] == "--max-chain" and i + 1 < len(argv):
            max_chain = int(argv[i + 1])
            i += 2
            continue
        if argv[i] == "--no-dirscan":
            dirscan = False
        i += 1

    img = Image(path)
    print(f"image {path}")
    print(f"blocksize={img.bsize} inodes={img.icount} groups={img.groups} "
          f"inode_size={img.inode_size} desc_size={img.desc_size} "
          f"64bit={img.is64}")
    print(f"s_last_orphan={img.last_orphan}")

    # Three-way free-inode counts.
    sb_free = img.sb_free_inodes
    gd_free = sum(g["nifree"] for g in img.gds)
    bm_free = img.bitmap_free_count()
    print(f"free inodes: superblock={sb_free} group-sum={gd_free} "
          f"bitmap-popcount={bm_free}")
    if len({sb_free, gd_free, bm_free}) != 1:
        print(f"  COUNTER INCONSISTENCY: sb-gd={sb_free - gd_free} "
              f"sb-bitmap={sb_free - bm_free} gd-bitmap={gd_free - bm_free}")
    sb_fb = img.sb_free_blocks
    gd_fb = sum(g["nbfree"] for g in img.gds)
    bm_fb = img.block_bitmap_free_count()
    print(f"free blocks: superblock={sb_fb} group-sum={gd_fb} "
          f"bitmap-popcount={bm_fb}")
    if len({sb_fb, gd_fb, bm_fb}) != 1:
        print(f"  BLOCK COUNTER INCONSISTENCY: sb-gd={sb_fb - gd_fb} "
              f"sb-bitmap={sb_fb - bm_fb} gd-bitmap={gd_fb - bm_fb}")

    # Directory accounting (exercises the saved-mode recovery in
    # ext2_orphan_release retries: a directory released after a
    # part-way failure must still decrement bg_ndirs).
    gd_dirs = sum(g["ndirs"] for g in img.gds)
    bm_dirs = img.allocated_dir_count()
    print(f"directories: group-sum={gd_dirs} bitmap-derived={bm_dirs}")
    if gd_dirs != bm_dirs:
        print(f"  DIRECTORY COUNT INCONSISTENCY: gd-bitmap={gd_dirs - bm_dirs}")

    # Orphan chain walk with cycle/duplicate detection.
    print("\norphan chain (head -> ... -> tail via i_dtime):")
    chain = []          # (pos, ino, successor, inode_dict or None, alloc)
    chain_pos = {}
    seen = {}
    ino = img.last_orphan
    cap = max_chain if max_chain is not None else img.icount
    stop = "end (0)"
    while ino != 0:
        if ino in seen:
            print(f"  CYCLE: inode {ino} repeats (first at pos {seen[ino]}); "
                  f"cycle segment from pos {seen[ino]}")
            stop = "cycle"
            break
        if len(chain) >= cap:
            print(f"  CAP: stopped after {cap} entries")
            stop = "cap"
            break
        if ino < 1 or ino > img.icount:
            print(f"  OUT-OF-RANGE: {ino} at pos {len(chain)}")
            stop = "out-of-range"
            break
        ip = img.inode(ino)
        alloc = img.inode_bitmap_alloc(ino)
        nxt = ip["dtime"] if ip else 0
        seen[ino] = len(chain)
        chain_pos[ino] = len(chain)
        chain.append((len(chain), ino, nxt, ip, alloc))
        print(f"  [{len(chain)-1}] ino={ino} succ={nxt} bitmap={'ALLOC' if alloc else 'free'} "
              f"mode={mode_str(ip['mode'])} links={ip['nlink']} gen={ip['gen']}")
        if nxt == ino:
            print(f"  SELF-LINK at ino={ino}")
            stop = "self-link"
            break
        ino = nxt
    print(f"chain length={len(chain)} stop={stop} "
          f"duplicates={len(seen) - len(set(seen))}")

    # Directory references for targets.
    refs = {t: [] for t in inodes}
    if dirscan:
        refs = img.dir_references(set(inodes) |
                                  {c[1] for c in chain})
        # Only keep requested targets for the table; chain nodes'
        # references are summarised inline below.
    chain_refs = refs

    print("\nper-inode classification:")
    hdr = (f"{'inode':>7} {'bitmap':>6} {'mode/links':>16} {'chain':>12} "
           f"{'dirref':>20}  classification")
    print(hdr)
    print("-" * len(hdr))
    for t in inodes:
        ip = img.inode(t) if 1 <= t <= img.icount else None
        alloc = img.inode_bitmap_alloc(t) if ip else False
        pos = chain_pos.get(t)
        trefs = chain_refs.get(t, [])
        refstr = ",".join(f"{d}:{n}" for d, n in trefs[:3]) or "-"
        if len(trefs) > 3:
            refstr += f" (+{len(trefs)-3} more)"
        ml = f"{mode_str(ip['mode'])} /{ip['nlink']}" if ip else "out-of-range"
        ch = f"pos {pos} succ={chain[pos][2]}" if pos is not None else "-"
        cls = classify(alloc, ip, pos, trefs) if ip else "out-of-range"
        print(f"{t:>7} {'ALLOC' if alloc else 'free':>6} {ml:>16} {ch:>12} "
              f"{refstr:>20}  {cls}")

    # Chain-node summary relevant to H3/H4.
    listed_live = [c[1] for c in chain if c[4] and c[3]
                   and chain_refs.get(c[1])]
    listed_freed = [c[1] for c in chain if not c[4]]
    listed_unreleased = [c[1] for c in chain if c[4] and c[3]
                         and c[3]["mode"] != 0 and c[3]["nlink"] == 0]
    listed_zeromode = [c[1] for c in chain if c[4] and c[3]
                       and c[3]["mode"] == 0 and c[3]["nlink"] == 0]
    if chain:
        print(f"\nchain summary: listed-but-live-referenced={listed_live} "
              f"listed-but-bitmap-free={listed_freed} "
              f"listed-unreleased(mode!=0,links=0)={listed_unreleased} "
              f"listed-zero-mode(H1 signature)={listed_zeromode}")

    # Whole-image enumeration: allocated zero-mode inodes beyond the
    # reserved range are leaked allocations whether or not they are
    # still reachable from s_last_orphan.  (Reserved inodes below
    # s_first_ino are normally bitmap-allocated with mode 0.)
    # The live-mode sibling class -- allocated, mode != 0, links ==
    # 0, release never started (ext2fs5a inode 10095, orphan-added
    # while still open, head lost, reclaim discarded it) -- is
    # equally unreachable and equally a leak; after a clean
    # unmount the count of both classes beyond reserved is zero.
    leaked = []
    leaked_live = []
    for ino in range(img.first_ino, img.icount + 1):
        if not img.inode_bitmap_alloc(ino):
            continue
        ip = img.inode(ino)
        if not ip or ip["nlink"] != 0:
            continue
        if ip["mode"] == 0:
            leaked.append(ino)
        else:
            leaked_live.append(ino)
    print(f"allocated zero-mode inodes beyond reserved: {len(leaked)}"
          + (f" {leaked[:64]}" if leaked else ""))
    print(f"allocated live-mode zero-link inodes beyond reserved: "
          f"{len(leaked_live)}"
          + (f" {leaked_live[:64]}" if leaked_live else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
