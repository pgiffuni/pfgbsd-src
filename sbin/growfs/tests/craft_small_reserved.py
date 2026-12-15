#!/usr/bin/env python3
# Test fixture helper: shrink s_reserved_gdt_blocks of a freshly made
# 2-group, 1K-block ext2 image to 1, freeing the orphaned reserved
# blocks and fixing all checksums, so growth tests can reach the
# beyond-reserved relocation boundary quickly.  crc32c below is the
# reflected Castagnoli raw-update form (same as in-tree gsb_crc32c).
import struct, sys

POLY = 0x82F63B78
_tab = []
for i in range(256):
    c = i
    for _ in range(8):
        c = (c >> 1) ^ POLY if (c & 1) else c >> 1
    _tab.append(c)

def crc32c(crc, data):
    for b in data:
        crc = _tab[(crc ^ b) & 0xff] ^ (crc >> 8)
    return crc & 0xffffffff

def u16(b, o): return struct.unpack_from('<H', b, o)[0]
def u32(b, o): return struct.unpack_from('<I', b, o)[0]

def gd_csum(seed, group, gd32):
    c = crc32c(seed, struct.pack('<I', group))
    c = crc32c(c, gd32[:30])
    c = crc32c(c, b'\x00\x00')
    return c & 0xffff

def main(path):
    d = bytearray(open(path, 'rb').read())
    sb = d[1024:2048]
    assert u16(sb, 56) == 0xEF53
    bsize = 1024 << u32(sb, 24)
    assert bsize == 1024
    bpg = u32(sb, 32)
    seed = u32(sb, 624)
    old_res = u16(sb, 206)
    new_res = 1
    assert old_res > new_res
    # groups 0 and 1 (backup), GDT at group_start+1, gdbcount=1
    ngroups = 2
    freed = old_res - new_res
    for g in range(ngroups):
        gs = 1 + g * bpg
        run = gs + 1
        gdt_off = run * 1024
        gd_off = gdt_off + g * 32
        bb_blk = u32(d, gd_off)
        # clear bits for freed reserved blocks in this group's bitmap
        bm = bytearray(d[bb_blk*1024:(bb_blk+1)*1024])
        first_bit = (run + 1 + new_res) - gs
        for bit in range(first_bit, first_bit + freed):
            bm[bit >> 3] &= ~(1 << (bit & 7))
        d[bb_blk*1024:(bb_blk+1)*1024] = bm
        # update bitmap csum (lo only, desc_size=32) + nbfree + gd csum
        # in both primary and backup GDT copies
        for copy_off in (2*1024, (1+bpg+1)*1024):
            go = copy_off + g*32
            struct.pack_into('<H', d, go+24,
                             crc32c(seed, bytes(bm)) & 0xffff)
            struct.pack_into('<H', d, go+12, u16(d, go+12) + freed)
            c = gd_csum(seed, g, bytes(d[go:go+32]))
            struct.pack_into('<H', d, go+30, c)
    for sboff in (1024, (1+bpg)*1024):
        struct.pack_into('<H', d, sboff+206, new_res)
        struct.pack_into('<I', d, sboff+12, u32(d, sboff+12) + 2*freed)
        c = crc32c(0xffffffff, bytes(d[sboff:sboff+1020]))
        struct.pack_into('<I', d, sboff+1020, c)
    open(path, 'wb').write(d)
    print(f"crafted {path}: reserved {old_res}->{new_res}, freed {freed}/group")

if __name__ == '__main__':
    main(sys.argv[1])
