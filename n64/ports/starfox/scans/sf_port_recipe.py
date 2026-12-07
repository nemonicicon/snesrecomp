"""sf_port_recipe.py <old.sfc> <new.sfc> <old_cfg_dir> <new_cfg_dir>: carry Star Fox's native recipe to another ROM revision.

Every hand-written line's addresses are re-found in the new ROM by their surrounding bytes (rev_map.py). The blocks the
scanners own (static_close, sf_inline_scan, sf_strategy_scan) are dropped: the scanners rebuild them from the new code.
WRAM addresses (bank $7E, the code the game copies from $02:8000 to $7E:3193) are mapped through their ROM source.
A line whose address cannot be placed is written commented out with `# UNMAPPED`, and listed. Comments are kept with
a note that their addresses are the old revision's.
"""
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from rev_map import map_addr  # noqa: E402

old = open(sys.argv[1], 'rb').read()
new = open(sys.argv[2], 'rb').read()
src, dst = Path(sys.argv[3]), Path(sys.argv[4])
dst.mkdir(parents=True, exist_ok=True)
OWNED = ('static_close', 'sf_inline_scan', 'sf_strategy_scan')
WRAM_BASE, ROM_BASE = 0x3193, 0x028000          # the reloc: WRAM $7E:3193.. = ROM $02:8000.. (both revisions)
unmapped = []


def m24(a):
    if (a >> 16) == 0x7E:
        r, how = map_addr(old, new, ROM_BASE + ((a & 0xFFFF) - WRAM_BASE))
        return (None if r is None else 0x7E0000 | (WRAM_BASE + (r - ROM_BASE))) if r is not None and (r >> 16) == 2 else None
    r, how = map_addr(old, new, a)
    return r


for p in sorted(src.glob('*.cfg')):
    bank = None
    out = []
    skip = False
    for ln in p.read_text().splitlines():
        if ln.startswith('# >>> BEGIN') and any(o in ln for o in OWNED):
            skip = True
            continue
        if skip:
            if ln.startswith('# <<< END'):
                skip = False
            continue
        t = ln.split()
        if not t or ln.startswith('#'):
            out.append(ln + ('  [old revision\'s addresses]' if re.search(r'\$[0-9A-F]{2}:[0-9A-F]{4}', ln) else ''))
            continue
        head = t[0]
        if head == 'bank':
            bank = int(t[-1], 16)
            out.append(ln); continue
        try:
            if head in ('wait_poll', 'hle_func', 'func', 'indirect_dispatch', 'noreturn_jsr', 'terminal_jsr'):
                i = 2 if head == 'func' else 1
                a16 = int(t[i], 16)
                n = m24((bank << 16) | a16)
                if n is None or (n >> 16) != bank:
                    raise KeyError
                t[i] = '%04x' % (n & 0xFFFF)
                if head == 'indirect_dispatch' and any(x.startswith('targets:') for x in t):
                    k = next(j for j, x in enumerate(t) if x.startswith('targets:'))
                    ts = []
                    for v in t[k][8:].split(','):
                        nv = m24((bank << 16) | int(v, 16))
                        if nv is None:
                            raise KeyError
                        ts.append('%04x' % (nv & 0xFFFF))
                    t[k] = 'targets:' + ','.join(ts)
            elif head in ('exit_mx_at', 'exit_mx_variant'):
                n = m24(int(t[1], 16))
                if n is None:
                    raise KeyError
                t[1] = '%06x' % n
            elif head == 'reloc':
                pass                                   # kept: the same in both revisions (checked by WRAM dump)
            out.append(' '.join(t))
        except KeyError:
            out.append('# UNMAPPED ' + ln)
            unmapped.append(f'{p.name}: {ln}')
    (dst / p.name).write_text('\n'.join(out) + '\n')
for u in unmapped:
    print('UNMAPPED', u)
print(f'{len(unmapped)} unmapped lines')
