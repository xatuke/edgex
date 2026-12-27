"""Makes an install file that leaves the radio's bootloader alone.

usage: make_install.py firmware.uf2 out.uf2

The updater works out what to erase from block numbers, so blocks can not be
removed. The bootloader's blocks get the "do not flash" flag instead: the
updater counts them and skips them."""
import struct, sys
NOFLASH = 1; BOOT_END = 0x08010000; FW = 0x90000000
d = bytearray(open(sys.argv[1], 'rb').read()); n = len(d) // 512
assert len(d) % 512 == 0
skipped = 0
for i in range(n):
    m0, m1, flags, addr, size, no, total, _ = struct.unpack_from('<8I', d, i * 512)
    assert (m0, m1) == (0x0A324655, 0x9E5D5157) and no == i and total == n
    if not flags & NOFLASH and addr < BOOT_END:
        struct.pack_into('<I', d, i * 512 + 8, flags | NOFLASH); skipped += 1

# Play the updater (uf2_ghostfat.cpp): 4 KB erase units chosen by block number
flash = {}; erased = set()
for i in range(n):
    _, _, flags, addr, size, no, _, _ = struct.unpack_from('<8I', d, i * 512)
    if flags & NOFLASH or size > 256 or addr & 0xFF: continue
    assert FW <= addr < FW + 8 * 1024 * 1024, hex(addr)
    unit = (no - 1 if no >= 256 else no) // 16
    if unit not in erased:
        base = addr & ~0xFFF
        for a in [a for a in flash if base <= a < base + 4096]: del flash[a]
        erased.add(unit); erased_base = base
    assert addr & ~0xFFF == FW + (unit - 16) * 4096, 'erase units out of step'
    flash[addr] = bytes(d[i * 512 + 32:i * 512 + 32 + size])
want = {}
s = open(sys.argv[1], 'rb').read()
for i in range(n):
    _, _, flags, addr, size, *_ = struct.unpack_from('<8I', s, i * 512)
    if not flags & NOFLASH and addr >= FW: want[addr] = s[i * 512 + 32:i * 512 + 32 + size]
assert flash == want and skipped == 256, (len(flash), len(want), skipped)
open(sys.argv[2], 'wb').write(d)
print(f'{sys.argv[2]}: {n} blocks, {skipped} bootloader blocks skipped, {len(flash)} firmware blocks end up correct')
