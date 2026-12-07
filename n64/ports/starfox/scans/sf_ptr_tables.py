"""sf_ptr_tables.py <rom.sfc> <cfg_dir> [--write]: Star Fox's computed calls through 24-bit pointer tables in the ROM,
read statically, as recipe roots.

Each table is named by the code that reads it (Rev 2 addresses) and is read until an entry stops pointing at $8000+ in
the expected bank (the bytes after the last entry are code or other data, listed when run):
  $1F:D146  index A (8-bit) * 3; LDA $1FD17E,X (bank) / LDA $1FD17C,X (word); DEC A; PHA/PHA; RTL at $1F:D16F, entered
            at M1 X0. The index is even: pointers every 6 bytes from $1F:D182 (the 3 bytes between are other data).
Each target becomes `func sf_ptr_BBAAAA AAAA entry_mx:M,X` in a block this script owns.
"""
import os
import sys
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / 'recompiler'))
import snes65816 as s  # noqa: E402

rom = open(sys.argv[1], 'rb').read()
CFG = Path(sys.argv[2])
s.set_rom_mapping('lorom')
TABLES = [  # (name, bank, first entry, stride, expected target bank, entry m, entry x)
    ('1F:D146', 0x1F, 0xD182, 6, 0x06, 1, 0),
]
roots = set()
for name, bank, first, stride, tbank, m, x in TABLES:
    o = s.rom_offset(bank, first)
    k = 0
    while True:
        lo, hi, bk = rom[o + stride * k], rom[o + stride * k + 1], rom[o + stride * k + 2]
        a = lo | hi << 8
        if bk != tbank or a < 0x8000:
            break
        roots.add(((bk << 16) | a, m, x))
        k += 1
    print(f'{name}: {k} entries, ended by {rom[o + stride * k:o + stride * k + 6].hex(" ")}', file=sys.stderr)
for t, m, x in sorted(roots):
    print('%06X M%dX%d' % (t, m, x))

if '--write' in sys.argv:
    BEGIN = '# >>> BEGIN sf_ptr_tables (routes/sf_ptr_tables.py: computed calls through ROM pointer tables; regenerate, do not edit)'
    END = '# <<< END sf_ptr_tables'
    by = defaultdict(list)
    for t, m, x in sorted(roots):
        by[t >> 16].append('func sf_ptr_%06x %04x entry_mx:%d,%d' % (t, t & 0xFFFF, m, x))
    for p in CFG.glob('bank*.cfg'):
        txt = p.read_text()
        if BEGIN in txt:
            p.write_text(txt[:txt.index(BEGIN)] + txt[txt.index(END) + len(END):].lstrip('\n'))
    for b, lines in by.items():
        p = CFG / ('bank%02x.cfg' % b)
        txt = p.read_text() if p.exists() else 'bank = %02x\n' % b
        p.write_text(txt.rstrip('\n') + '\n' + BEGIN + '\n' + '\n'.join(lines) + '\n' + END + '\n')
