"""sf_inline_write.py <cands.txt> <cfg_dir> <bank> [...]: sf_inline_scan.py's blocks in the script banks named, as recipe
roots (entry M1X0) in a block this script owns. The script banks are those the scan's hits cluster in ($05, $0D)."""
import sys
from collections import defaultdict
from pathlib import Path
cands, cfg = sys.argv[1], Path(sys.argv[2])
banks = {int(b, 16) for b in sys.argv[3:]}
by = defaultdict(list)
for t in open(cands):
    t = t.strip()
    if t and int(t[:2], 16) in banks:
        by[int(t[:2], 16)].append(int(t, 16))
BEGIN = "# >>> BEGIN sf_inline_scan (routes/sf_inline_scan.py: script instruction $78's inline 65816 blocks, entered at M1X0; regenerate, do not edit)"
END = "# <<< END sf_inline_scan"
for b, ts in by.items():
    p = cfg / ('bank%02x.cfg' % b)
    txt = p.read_text() if p.exists() else 'bank = %02x\n' % b
    if BEGIN in txt:
        txt = txt[:txt.index(BEGIN)] + txt[txt.index(END) + len(END):].lstrip('\n')
    lines = ['func sf_inl_%06x %04x entry_mx:1,0' % (t, t & 0xFFFF) for t in sorted(ts)]
    p.write_text(txt.rstrip('\n') + '\n' + BEGIN + '\n' + '\n'.join(lines) + '\n' + END + '\n')
    print(p.name, len(ts))
