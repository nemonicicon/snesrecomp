"""gen_templates.py <gen_dir>: are the generated return blocks one template apart from their constants?

Extracts every `{ uint16 _ret_s = cpu->S;  /* RTx pop hardware return frame */ ... /* RTx dispatch */ }` block, replaces
hex constants with a placeholder, and counts the distinct shapes per kind. Read-only."""
import re
import sys
from collections import Counter
from pathlib import Path

START = re.compile(r'\{ uint16 _ret_s = cpu->S;  /\* (RT[SLI]) pop hardware return frame \*/')
END = re.compile(r'/\* RT[SLI] dispatch \*/ \}')
shapes = Counter()
example = {}
for f in sorted(Path(sys.argv[1]).glob('*.c')):
    t = f.read_text(errors='replace')
    for m in START.finditer(t):
        e = END.search(t, m.end())
        blk = t[m.start():e.end()]
        norm = re.sub(r'0x[0-9a-fA-F]+u?', 'K', blk)
        norm = re.sub(r'[ \t]+', ' ', norm)
        shapes[(m.group(1), norm)] += 1
        example.setdefault((m.group(1), norm), blk)
for (kind, norm), n in shapes.most_common():
    print(kind, n, 'lines', norm.count('\n') + 1)
print(len(shapes), 'distinct shapes')
if '--show' in sys.argv:
    for k, blk in example.items():
        print('=' * 20, k[0])
        print(blk)
