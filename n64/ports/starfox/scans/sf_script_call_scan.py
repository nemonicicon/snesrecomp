"""sf_script_call_scan.py <rom.sfc> <cfg_dir> [--write]: the 65816 routines Star Fox's scripts call, from the script
banks ($05, $0D: where the inline-code scan's hits are), as recipe roots.

Script instruction $7A (handler $03:EEC0 in Rev 2) is `$7A lo hi bank`: it RTLs into bank:(hi lo)+1 at M1 X0.
Script instruction $2C (handler $03:F3DD) is `$2C lo hi bank ...`: it pushes (hi lo)-1 and RTLs, so the target is
bank:(hi lo), at M1 X0. A byte pattern in the script banks whose target is $8000+ in a 65816 code bank and whose first
12 instructions reach no BRK/COP/STP/WDM before a return or jump counts (data matching the pattern decodes into one). Each target becomes a root in a block this script owns.
"""
import os
import sys
from collections import defaultdict
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[4] / 'recompiler'))
import snes65816 as s  # noqa: E402
rom = open(sys.argv[1], 'rb').read()
s.set_rom_mapping('lorom')


def looks_like_code(bank, pc, m=1, x=0, n=12):
    """the first n instructions from bank:pc (widths followed) reach no BRK/COP/STP/WDM before a return or jump"""
    for _ in range(n):
        if pc < 0x8000:
            return False
        off = s.rom_offset(bank, pc)
        op = rom[off]
        if op in (0x00, 0x02, 0xDB, 0x42):
            return False
        if op in (0x60, 0x6B, 0x40, 0x4C, 0x5C, 0x6C, 0x7C, 0xDC, 0x80, 0x82):
            return True
        insn = s.decode_insn(rom, off, pc, bank, m, x)
        if insn is None:
            return False
        if op == 0xC2:
            m = 0 if rom[off + 1] & 0x20 else m
            x = 0 if rom[off + 1] & 0x10 else x
        elif op == 0xE2:
            m = 1 if rom[off + 1] & 0x20 else m
            x = 1 if rom[off + 1] & 0x10 else x
        pc = (pc + insn.length) & 0xFFFF
    return True
CFG = Path(sys.argv[2])
CODE = {0x02, 0x03, 0x04, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x1F}
SCRIPT_BANKS = (0x05, 0x0D)
found = set()
for b in SCRIPT_BANKS:
    for o in range(b * 0x8000, (b + 1) * 0x8000 - 4):
        op, lo, hi, bk = rom[o], rom[o + 1], rom[o + 2], rom[o + 3]
        if op not in (0x7A, 0x2C) or bk not in CODE:
            continue
        a = (lo | hi << 8) + (1 if op == 0x7A else 0)
        if not 0x8000 <= a <= 0xFFFF:
            continue
        if not looks_like_code(bk, a):
            continue
        found.add((bk << 16) | a)
for t in sorted(found):
    print('%06X' % t)
print(f'{len(found)} script call targets', file=sys.stderr)
if '--write' in sys.argv:
    BEGIN = '# >>> BEGIN sf_script_call_scan (routes/sf_script_call_scan.py: routines the scripts call, entered at M1X0; regenerate, do not edit)'
    END = '# <<< END sf_script_call_scan'
    by = defaultdict(list)
    for t in sorted(found):
        by[t >> 16].append('func sf_scr_%06x %04x entry_mx:1,0' % (t, t & 0xFFFF))
    for p in CFG.glob('bank*.cfg'):
        txt = p.read_text()
        if BEGIN in txt:
            p.write_text(txt[:txt.index(BEGIN)] + txt[txt.index(END) + len(END):].lstrip('\n'))
    for b, lines in by.items():
        p = CFG / ('bank%02x.cfg' % b)
        txt = p.read_text() if p.exists() else 'bank = %02x\n' % b
        p.write_text(txt.rstrip('\n') + '\n' + BEGIN + '\n' + '\n'.join(lines) + '\n' + END + '\n')
