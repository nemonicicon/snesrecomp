"""poll_sites.py <recipe cfg dir> <out.txt>: the 24-bit PCs of a recipe's `wait_poll` branches, for the reference run.

A `wait_poll <branch_pc16>` entry in bankXX.cfg names the conditional branch closing a poll loop (cfg_loader.py):
the native runtime waits for the next interrupt there whenever the loop would go round again. The reference run
(run_reference.sh, SNESREF_POLL_FILE) logs the first such branch the CPU executes after an interrupt as the game's
frame point. Banks $00-$7D are written with their $80-$FD mirror as well (the code may run from either).
"""
import re
import sys
from pathlib import Path

cfg_dir, out = Path(sys.argv[1]), Path(sys.argv[2])
pcs = set()
entries = 0
for f in sorted(cfg_dir.glob('bank*.cfg')):
    m = re.match(r'bank([0-9a-fA-F]{2})\.cfg$', f.name)
    if not m:
        continue
    bank = int(m.group(1), 16)
    for ln in f.read_text(encoding='utf-8').splitlines():
        w = ln.split('#', 1)[0].split()
        if len(w) == 2 and w[0] == 'wait_poll':
            pc = (bank << 16) | int(w[1], 16)
            entries += 1
            pcs.add(pc)
            if bank < 0x7E:
                pcs.add(pc | 0x800000)
out.write_text('# wait_poll branches of %s (bank:address, hex)\n' % cfg_dir.as_posix()
               + ''.join('%06x\n' % pc for pc in sorted(pcs)), encoding='utf-8')
print('poll_sites: %d wait_poll entries, %d addresses with mirrors -> %s' % (entries, len(pcs), out))
