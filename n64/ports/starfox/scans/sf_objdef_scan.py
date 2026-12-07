"""sf_objdef_scan.py <rom.sfc> <cfg_dir> [--write]: Star Fox's object definition table -- 4-byte records [id, strategy lo,
strategy hi, strategy bank] -- whose 24-bit pointers are the strategy routines objects start with (called by $1F:D26B
through PHA/RTL at M1 X0, like every strategy).

The table is found by rule, not by address: the longest run of 4-byte records whose last three bytes point at $8000+ in
a 65816 code bank ($00 $02-$04 $06-$0B $1F); in Rev 2 that is $00:A83C-$00:AC14, 246 records, ending at zero bytes.
Runs found at two byte phases at once are repeating data, not records, and are skipped. Each pointer becomes a root
(entry M1X0) in a block this script owns. Read-only without --write.
"""
import sys
from collections import defaultdict
from pathlib import Path

rom = open(sys.argv[1], 'rb').read()
CFG = Path(sys.argv[2])
CODE = {0x00, 0x02, 0x03, 0x04, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x1F}


def ok(o):
    return o + 4 <= len(rom) and rom[o + 3] in CODE and (rom[o + 1] | rom[o + 2] << 8) >= 0x8000


runs = []
for phase in range(4):
    o, start = phase, None
    while o + 4 <= len(rom):
        if ok(o):
            start = o if start is None else start
        else:
            if start is not None and (o - start) // 4 >= 8:
                runs.append((start, (o - start) // 4))
            start = None
        o += 4
spans = sorted(runs)
# a run that overlaps another run at a different phase is repeating data
records = [r for r in spans if not any(q is not r and q[0] % 4 != r[0] % 4 and q[0] < r[0] + 4 * r[1] and r[0] < q[0] + 4 * q[1]
                                       for q in spans)]
best = max(records, key=lambda r: r[1])
st, n = best
print('table $%02X:%04X, %d records' % (st // 0x8000, 0x8000 + st % 0x8000, n), file=sys.stderr)
targets = sorted({(rom[st + 4 * i + 3] << 16) | rom[st + 4 * i + 1] | rom[st + 4 * i + 2] << 8 for i in range(n)})
for t in targets:
    print('%06X' % t)

if '--write' in sys.argv:
    BEGIN = '# >>> BEGIN sf_objdef_scan (routes/sf_objdef_scan.py: object definition table strategies, entered at M1X0; regenerate, do not edit)'
    END = '# <<< END sf_objdef_scan'
    by = defaultdict(list)
    for t in targets:
        by[t >> 16].append(t)
    for p in CFG.glob('bank*.cfg'):
        txt = p.read_text()
        if BEGIN in txt and int(p.stem[4:], 16) not in by:
            p.write_text(txt[:txt.index(BEGIN)] + txt[txt.index(END) + len(END):].lstrip('\n'))
    for b, ts in by.items():
        p = CFG / ('bank%02x.cfg' % b)
        txt = p.read_text() if p.exists() else 'bank = %02x\n' % b
        if BEGIN in txt:
            txt = txt[:txt.index(BEGIN)] + txt[txt.index(END) + len(END):].lstrip('\n')
        lines = ['func sf_obj_%06x %04x entry_mx:1,0' % (t, t & 0xFFFF) for t in ts]
        p.write_text(txt.rstrip('\n') + '\n' + BEGIN + '\n' + '\n'.join(lines) + '\n' + END + '\n')
    print('written', file=sys.stderr)
