"""strip_cycles.py <gen_dir>: remove the cycle counting from the native recipe's generated C (in place).

The generator writes, into every block and every taken branch, `cpu->cycles += N;`, `cpu->master_cycles += ...;` and
`cpu->coprocessor_master_cycles = cpu->master_cycles;`. The native port has no cycle model and nothing reads these
fields, so they only cost code size and time. Every other line is left as it is. Prints how many it removed.
"""
import re
import sys
from pathlib import Path

PAT = re.compile(r"cpu->(?:cycles|master_cycles) \+= [^;]+;|cpu->coprocessor_master_cycles = cpu->master_cycles;")
total = 0
for f in sorted(Path(sys.argv[1]).glob("*.c")):
    t = f.read_text(encoding="utf-8")
    t2, n = PAT.subn("", t)
    if n:
        f.write_text(t2, encoding="utf-8")
        total += n
print(f"strip_cycles: removed {total} cycle-counting statements")
