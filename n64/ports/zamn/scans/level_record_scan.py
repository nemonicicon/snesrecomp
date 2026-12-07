"""level_record_scan.py [--write]: the thread routines ZAMN's level records name, as thread-start roots.

$9F:8002 is a table of the 56 level records' addresses (bank $9F), read at $80:886D with X = level * 2 (levels 0-55;
entry 56, $8000, is the table's own address). Two fields of a record name routines the game starts as threads when the
level loads, through its thread spawn (first frame P = $00: 16-bit A and X):
  +$18  a 3-byte long address and 00 (0 when the level has none), spawned at $80:8774;
  +$3C  8-byte entries -- the routine (3 bytes, 00) and its parameter (4 bytes) -- spawned at $80:87CB until an entry
        whose routine is 0.
Level 1 names none, so no route through it reached them; the second level's load stopped on $82:AB95 (12-05).
--write (re)writes the "level_record_scan" block of bankNN.cfg. Read-only on the ROM.
"""
import os
import re
import sys
from collections import defaultdict
from pathlib import Path

ROM = os.environ.get("SNES_ROM") or sys.exit("set SNES_ROM to the path of your own dump of the game")
CFG = Path(os.environ.get("GAME_PROJECT") or sys.exit("set GAME_PROJECT to the game project checkout")) / "recomp_native"
rom = open(ROM, "rb").read()
if len(rom) % 0x8000 == 512:
    rom = rom[512:]


def off(bank, addr):                      # LoROM
    assert 0x8000 <= addr <= 0xFFFF, hex(addr)
    return ((bank & 0x7F) << 15) | (addr - 0x8000)


def word(bank, addr):
    o = off(bank, addr)
    return rom[o] | rom[o + 1] << 8


def far(o):
    return rom[o] | rom[o + 1] << 8 | rom[o + 2] << 16


def is_code(t):
    return 0x80 <= (t >> 16) <= 0x83 and (t & 0xFFFF) >= 0x8000


RECORDS = 56
assert word(0x9F, 0x8002 + 2 * RECORDS) == 0x8000, "the record table's sentinel is not where it should be"
found = defaultdict(set)                  # routine -> levels
for lv in range(RECORDS):
    o = off(0x9F, word(0x9F, 0x8002 + 2 * lv))
    t = far(o + 0x18)
    if t:
        if not (is_code(t) and rom[o + 0x1B] == 0):
            sys.exit(f"level {lv}: +$18 is ${t:06X} {rom[o + 0x1B]:02X}, not a routine")
        found[t].add(lv)
    k = o + 0x3C
    for n in range(64):
        t = far(k)
        if t == 0:
            break
        if not (is_code(t) and rom[k + 3] == 0):
            sys.exit(f"level {lv}: +$3C entry {n} is {rom[k:k + 8].hex(' ')}, not a routine")
        found[t].add(lv)
        k += 8
    else:
        sys.exit(f"level {lv}: no end to the +$3C list")
print(f"{len(found)} routines: " + " ".join(f"${t:06X}({len(v)} levels)" for t, v in sorted(found.items())))

if "--write" in sys.argv:
    by_bank = defaultdict(set)
    for t in found:
        by_bank[(t >> 16) & 0x7F].add(t & 0xFFFF)
    for b in sorted(by_bank):
        cfg = CFG / f"bank{b:02x}.cfg"
        lines = cfg.read_text(encoding="utf-8").splitlines()
        out, skip = [], False
        for ln in lines:
            if ln.startswith("# >>> BEGIN level_record_scan"): skip = True; continue
            if ln.startswith("# <<< END level_record_scan"): skip = False; continue
            if not skip: out.append(ln)
        have = set()
        for ln in out:
            mm = re.match(r"func \S+ ([0-9a-fA-F]{4}) ", ln)
            if mm: have.add(int(mm.group(1), 16))
        new = [t for t in sorted(by_bank[b]) if t not in have]
        out.append("# >>> BEGIN level_record_scan (routes/level_record_scan.py --write; regenerate, do not edit)")
        out.append("# Thread routines the level records name ($9F:8002 records, +$18 and the +$3C list; 16-bit A and X).")
        out += [f"func Lvl_{b | 0x80:02X}{t:04X} {t:04x} entry_mx:0,0" for t in new]
        out.append("# <<< END level_record_scan")
        cfg.write_text("\n".join(out) + "\n", encoding="utf-8")
        print(f"{cfg.name}: {len(new)} roots")
