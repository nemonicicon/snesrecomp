"""sf_inline_scan.py <rom.sfc>: Star Fox's script instruction $78 runs 65816 code stored inline in the script, right after
the opcode byte (handler $03:EE67: pushes $03:ED6E and DB:$8000+pc, RTL into pc+1 at M=1 X=0); the block ends RTL with X
= the next script position. A candidate is a $78 byte at p whose following bytes decode (M1X0, widths followed) to an RTL
within 96 instructions, with no BRK/COP/STP/WDM/RTI/RTS/JML/JMP-indirect on the way, branches staying inside the block,
and every `LDX #imm` that directly precedes an RTL naming a script position in the same bank whose byte is a valid opcode
(even, <= $8C). Prints `pc24` of each block (the code start, p+1). Read-only.
"""
import os
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[4] / 'recompiler'))
import snes65816 as s
rom = s.load_rom(sys.argv[1]); s.set_rom_mapping(s.detect_rom_mapping(rom))
BAD = {0x00, 0x02, 0xDB, 0x42, 0x40, 0x60, 0x5C, 0x6C, 0x7C, 0xDC, 0xFC}
BR = {0x10, 0x30, 0x50, 0x70, 0x90, 0xB0, 0xD0, 0xF0, 0x80}

def block_ok(bank, start):
    # breadth-first over the block's own instructions; widths per path
    seen, work, rtl_ok, n = {}, [(start, 1, 0)], 0, 0
    while work:
        pc, m, x = work.pop()
        while True:
            if (pc, m, x) in seen: break
            seen[(pc, m, x)] = 1; n += 1
            if n > 96 or pc < 0x8000: return False
            off = s.rom_offset(bank, pc); op = rom[off]
            if op in BAD: return False
            insn = s.decode_insn(rom, off, pc, bank, m, x)
            if insn is None: return False
            nxt = (pc + insn.length) & 0xFFFF
            if op == 0xC2:
                if rom[off+1] & 0x20: m = 0
                if rom[off+1] & 0x10: x = 0
            elif op == 0xE2:
                if rom[off+1] & 0x20: m = 1
                if rom[off+1] & 0x10: x = 1
            if op == 0x6B:                                   # RTL: the end of a path
                rtl_ok += 1; break
            if op == 0xA2 and x == 0 and rom[s.rom_offset(bank, nxt)] == 0x6B:
                imm = rom[off+1] | rom[off+2] << 8
                t = (0x8000 + imm) & 0xFFFF
                if t < 0x8000: return False
                v = rom[s.rom_offset(bank, t)]
                if v & 1 or v > 0x8C: return False
            if op in BR:
                d = rom[off+1]; d = d - 256 if d > 127 else d
                tgt = (nxt + d) & 0xFFFF
                if tgt < start - 1 or tgt > start + 0x200: return False
                if op == 0x80: pc = tgt; continue
                work.append((tgt, m, x))
            if op == 0x4C:                                   # JMP abs inside the block only
                tgt = rom[off+1] | rom[off+2] << 8
                if tgt < start or tgt > start + 0x200: return False
                pc = tgt; continue
            pc = nxt
    return rtl_ok > 0

out = []
for bank in range(len(rom) // 0x8000):
    for a in range(0x8000, 0xFFFF):
        if rom[s.rom_offset(bank, a)] == 0x78 and block_ok(bank, a + 1):
            out.append((bank << 16) | (a + 1))
for t in out: print('%06X' % t)
print(len(out), 'blocks', file=sys.stderr)
