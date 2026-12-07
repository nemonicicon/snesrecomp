"""sf_path_scan.py <rom.sfc> <cfg_dir> [--write]: Star Fox's object path routines in bank $04, found by their shape.

The path call ($04:9DB8 in Rev 2: PHX/PHB/PHP, a return frame, then RTL into $04:($A414 + the object's $28)) runs a
short stub stored inside the path data, entered at M1 X0, which ends `LDA #next ; RTL` (A = where the path goes on,
an offset from $A414). E.g. $04:DF06: REP #$20; LDA #$FAA0; STA $7E1CD0,X; SEP #$20; LDA #$06; STA $7E1CD2,X;
REP #$20; LDA #$3B0A; RTL. A stub is a position in $04:A414-$FFFF from which the code decodes (widths followed from
M1 X0) to `LDA #imm16 ; RTL` within 24 instructions, where $A414 + imm16 is two bytes past that RTL (the path data
after the stub: $DF06 returns $3B0A = $DF1E, RTL at $DF1C), with no branch, jump, call, stack
operation or BRK/COP/STP/WDM on the way. Each becomes a root (entry M1X0) in a block this script owns. Read-only
without --write.
"""
import os
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[4] / 'recompiler'))
import snes65816 as s  # noqa: E402

rom = open(sys.argv[1], 'rb').read()
CFG = Path(sys.argv[2])
s.set_rom_mapping('lorom')
BASE = 0xA414
BAD = {0x00, 0x02, 0x42, 0xDB, 0x40, 0x60, 0x4C, 0x5C, 0x6C, 0x7C, 0xDC, 0x80, 0x82, 0x10, 0x30, 0x50, 0x70, 0x90,
       0xB0, 0xD0, 0xF0, 0x20, 0x22, 0xFC, 0x48, 0x68, 0x08, 0x28, 0x8B, 0xAB, 0xDA, 0xFA, 0x5A, 0x7A, 0x0B, 0x2B, 0x4B,
       0x62, 0xD4, 0xF4}


def stub(p):
    pc, m, x, prev = p, 1, 0, None
    for _ in range(24):
        if pc < 0x8000:
            return None
        off = s.rom_offset(4, pc)
        op = rom[off]
        if op == 0x6B:
            # the stub's own check: `next` is the path data two bytes past this RTL
            if prev and prev[0] == 0xA9 and prev[1] == 0 and ((BASE + prev[2]) & 0xFFFF) == ((pc + 2) & 0xFFFF):
                return prev[2]
            return None
        if op in BAD:
            return None
        insn = s.decode_insn(rom, off, pc, 4, m, x)
        if insn is None:
            return None
        if op == 0xC2:
            m = 0 if rom[off + 1] & 0x20 else m
            x = 0 if rom[off + 1] & 0x10 else x
        elif op == 0xE2:
            m = 1 if rom[off + 1] & 0x20 else m
            x = 1 if rom[off + 1] & 0x10 else x
        prev = (op, m, (rom[off + 1] | rom[off + 2] << 8) if insn.length == 3 else None)
        pc = (pc + insn.length) & 0xFFFF
    return None


stubs = sorted(p for p in range(BASE, 0x10000) if stub(p) is not None)
print(f'{len(stubs)} path stubs', file=sys.stderr)
for p in stubs:
    print('04%04X' % p)
if '--write' in sys.argv:
    BEGIN = '# >>> BEGIN sf_path_scan (routes/sf_path_scan.py: object path stubs, entered at M1X0; regenerate, do not edit)'
    END = '# <<< END sf_path_scan'
    p = CFG / 'bank04.cfg'
    txt = p.read_text()
    if BEGIN in txt:
        txt = txt[:txt.index(BEGIN)] + txt[txt.index(END) + len(END):].lstrip('\n')
    p.write_text(txt.rstrip('\n') + '\n' + BEGIN + '\n' + '\n'.join('func sf_pth_04%04x %04x entry_mx:1,0' % (q, q) for q in stubs) + '\n' + END + '\n')
