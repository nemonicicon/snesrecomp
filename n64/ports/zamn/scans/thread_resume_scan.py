"""thread_resume_scan.py [--write]: the resume addresses ZAMN writes into a thread's record, as thread-start roots.

The idiom (found on the console 12-06: $81:8532 set a thread to resume at $81:8542, which no scan had read):
    LDA #$00bb : XBA : STA $0006,Y|X : LDA #$aaaa : DEC A : STA $0005,Y|X      (then SEC : RTL)
puts bank bb and aaaa - 1 into the thread's saved return address, so the thread continues at bb:aaaa through its RTL
(16-bit A and X, as every thread start). --write (re)writes the "thread_resume_scan" block of bankNN.cfg.
Read-only on the ROM.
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

PAT = re.compile(rb"\xA9(.)\x00\xEB[\x99\x9D]\x06\x00\xA9(..)\x3A[\x99\x9D]\x05\x00", re.S)
found = defaultdict(list)
for m in PAT.finditer(rom):
    t = (m.group(1)[0] << 16) | int.from_bytes(m.group(2), "little")
    if not (0x80 <= (t >> 16) <= 0x83 and (t & 0xFFFF) >= 0x8000):
        sys.exit(f"${t:06X} at file offset {m.start():X} is not in the code banks")
    found[t].append(((m.start() >> 15) | 0x80) << 16 | ((m.start() & 0x7FFF) | 0x8000))
print(f"{len(found)} resume addresses: " + " ".join(f"${t:06X}" for t in sorted(found)))

if "--write" in sys.argv:
    by_bank = defaultdict(set)
    for t in found:
        by_bank[(t >> 16) & 0x7F].add(t & 0xFFFF)
    for b in sorted(by_bank):
        cfg = CFG / f"bank{b:02x}.cfg"
        lines = cfg.read_text(encoding="utf-8").splitlines()
        out, skip = [], False
        for ln in lines:
            if ln.startswith("# >>> BEGIN thread_resume_scan"): skip = True; continue
            if ln.startswith("# <<< END thread_resume_scan"): skip = False; continue
            if not skip: out.append(ln)
        have = set()
        for ln in out:
            mm = re.match(r"func \S+ ([0-9a-fA-F]{4}) ", ln)
            if mm: have.add(int(mm.group(1), 16))
        new = [t for t in sorted(by_bank[b]) if t not in have]
        out.append("# >>> BEGIN thread_resume_scan (routes/thread_resume_scan.py --write; regenerate, do not edit)")
        out.append("# Resume addresses written into a thread's record (LDA #bank : XBA : STA 6,Y : LDA #addr : DEC A : STA 5,Y).")
        out += [f"func Res_{b | 0x80:02X}{t:04X} {t:04x} entry_mx:0,0" for t in new]
        out.append("# <<< END thread_resume_scan")
        cfg.write_text("\n".join(out) + "\n", encoding="utf-8")
        print(f"{cfg.name}: {len(new)} roots")
