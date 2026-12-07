"""gen_prologues.py <gen_dir> [--show]: are the generated function prologues one template apart from their constants?

A prologue runs from `  extern const char *g_last_recomp_func;` to the line that records the entry S
(`if (g_recomp_stack_top >= 1) g_cpu_entry_s[g_recomp_stack_top - 1] = _entry_s;`). Names and hex constants are
replaced by placeholders; the distinct shapes are counted. Read-only."""
import re
import sys
from collections import Counter
from pathlib import Path

START = '  extern const char *g_last_recomp_func;\n'
END = '  if (g_recomp_stack_top >= 1) g_cpu_entry_s[g_recomp_stack_top - 1] = _entry_s;\n'
shapes = Counter()
example = {}
for f in sorted(Path(sys.argv[1]).glob('*.c')):
    t = f.read_text(errors='replace')
    i = 0
    while True:
        a = t.find(START, i)
        if a < 0:
            break
        b = t.find(END, a)
        nxt = t.find(START, a + 1)
        if b < 0 or (nxt >= 0 and b > nxt):
            shapes[('NO-END', '')] += 1
            i = a + 1
            continue
        blk = t[a:b + len(END)]
        norm = re.sub(r'"[^"]*"', 'S', re.sub(r'0x[0-9a-fA-F]+u?', 'K', blk))
        shapes[('ok', norm)] += 1
        example.setdefault(('ok', norm), blk)
        i = b
for (k, norm), n in shapes.most_common():
    print(k, n, 'lines', norm.count('\n'))
print(len(shapes), 'distinct shapes')
if '--show' in sys.argv:
    for k, blk in example.items():
        print('=' * 30)
        print(blk)
