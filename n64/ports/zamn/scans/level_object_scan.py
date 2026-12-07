"""level_object_scan.py [--write]: the object routines ZAMN's level data names, as thread-start roots.

The level object lists (data banks, e.g. $9F) are runs of 10-byte records: x (2), y (2), parameter (2), the object's
routine as a 3-byte long address (lo, hi, bank $80-$83), 00. The game spawns each object as a thread starting at that
address (spawn's first frame: P = $00, 16-bit A and X), so every address is a thread start the native recipe must
compile. A run is at least 3 consecutive records (2 when every address is in banks $81-$83). --write (re)writes the "level_object_scan" block of bankNN.cfg.
Read-only on the ROM.
"""
import os
import re
import sys
from collections import Counter, defaultdict
from pathlib import Path

ROM = os.environ.get("SNES_ROM") or sys.exit("set SNES_ROM to the path of your own dump of the game")
CFG = Path(os.environ.get("GAME_PROJECT") or sys.exit("set GAME_PROJECT to the game project checkout")) / "recomp_native"
rom = open(ROM, "rb").read()
if len(rom) % 0x8000 == 512:
    rom = rom[512:]


def rec_ok(p):
    return p + 10 <= len(rom) and rom[p + 9] == 0 and 0x80 <= rom[p + 8] <= 0x83 and (rom[p + 7] & 0x80)


ptrs, runs, seen = Counter(), 0, set()
for p in range(0, len(rom) - 20):
    if p in seen or not (rec_ok(p) and rec_ok(p + 10)):
        continue
    q, run = p, []
    while rec_ok(q):
        seen.add(q)
        run.append((rom[q + 8] << 16) | (rom[q + 7] << 8) | rom[q + 6])
        q += 10
    # A pair of records is enough only into the object banks $81-$83; bank $80 pairs matched other data.
    if len(run) >= 3 or all(0x81 <= (t >> 16) <= 0x83 for t in run):
        for t in run:
            ptrs[t] += 1
        runs += 1
print(f"{runs} record runs, {len(ptrs)} routines: " + " ".join(f"${t:06X}x{c}" for t, c in sorted(ptrs.items())))

if "--write" in sys.argv:
    by_bank = defaultdict(set)
    for t in ptrs:
        by_bank[(t >> 16) & 0x7F].add(t & 0xFFFF)
    for b in sorted(by_bank):
        cfg = CFG / f"bank{b:02x}.cfg"
        lines = cfg.read_text(encoding="utf-8").splitlines()
        out, skip = [], False
        for ln in lines:
            if ln.startswith("# >>> BEGIN level_object_scan"): skip = True; continue
            if ln.startswith("# <<< END level_object_scan"): skip = False; continue
            if not skip: out.append(ln)
        have = set()
        for ln in out:
            mm = re.match(r"func \S+ ([0-9a-fA-F]{4}) ", ln)
            if mm: have.add(int(mm.group(1), 16))
        new = [t for t in sorted(by_bank[b]) if t not in have]
        out.append("# >>> BEGIN level_object_scan (routes/level_object_scan.py --write; regenerate, do not edit)")
        out.append("# Object routines named by the level data's 10-byte records; each starts a thread (16-bit A and X).")
        out += [f"func Obj_{b | 0x80:02X}{t:04X} {t:04x} entry_mx:0,0" for t in new]
        out.append("# <<< END level_object_scan")
        cfg.write_text("\n".join(out) + "\n", encoding="utf-8")
        print(f"wrote {len(new)} roots to {cfg.name}")
