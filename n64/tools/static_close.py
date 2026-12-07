"""static_close.py <rom.sfc> <cfg_dir> <gen_dir> [--write]: the transfers whose target the generated code already knows
but left without a compiled body, as recipe roots.

The generator marks such a site "missing exact MxXy body -> authoritative LLE" (a direct JML into another bank, a branch
or tail call past the end of the function it compiled). The target and its M/X are known statically; a build without an
interpreter STOPs there. Each one becomes `func sf_BBAAAA AAAA entry_mx:M,X` in the target bank's recipe file, inside a
block this script owns (rewritten on --write). Run, regenerate, run again until it finds nothing new.
Read-only without --write: reads the generated C and the ROM.
"""
import os
import re
import sys
from collections import defaultdict
from pathlib import Path

ENGINE = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ENGINE / "recompiler"))
import snes65816 as s  # noqa: E402

args = [a for a in sys.argv[1:] if not a.startswith("--")]
WRITE = "--write" in sys.argv
ROM, CFG, GEN = args[0], Path(args[1]), Path(args[2])
rom = s.load_rom(ROM)
s.set_rom_mapping(s.detect_rom_mapping(rom))

SITE = re.compile(r"\| 0x([0-9a-f]{4})u\)+, 0x([0-9A-F]{6})u.*missing exact M([01])X([01]) body")
BEGIN = "# >>> BEGIN static_close (routes/static_close.py --write; regenerate, do not edit)"
END = "# <<< END static_close"


def rom_byte(pc24):
    return rom[s.rom_offset((pc24 >> 16) & 0xFF, pc24 & 0xFFFF)]


found = {}
for f in sorted(GEN.glob("*.c")):
    for line in f.read_text(errors="replace").splitlines():
        if "missing exact" not in line:
            continue
        m = SITE.search(line)
        if not m:
            print("unparsed:", line.strip()[:160]); continue
        t16, site, mm, xx = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3)), int(m.group(4))
        op = rom_byte(site)
        if op == 0x5C:                       # JML long: its own bank
            bank = rom_byte(site + 3)
        elif op == 0x22:                     # JSL long
            bank = rom_byte(site + 3)
        else:                                # branch / JMP abs / tail call: the site's bank
            bank = site >> 16
        target = (bank << 16) | t16
        found[(target, mm, xx)] = site

# The analyzer's own reasons: a call it could not prove because the callee was never analysed at that M/X
# ("unproven_call_at_02E517_to_02F061_m0x0" -- the caller is then poisoned and left to the interpreter).
import json  # noqa: E402
UNPROVEN = re.compile(r"unproven_call_at_([0-9A-F]{6})_to_([0-9A-F]{6})_m([01])x([01])")
man = GEN / "program_manifest.json"
if man.exists():
    nodes = json.loads(man.read_text())["nodes"]
    for key, node in nodes.items():
        # an exact, statically known edge whose target variant was never analysed (no node at all)
        for d in node.get("demands", ()):
            t = d.get("target")
            if not t:
                continue
            tk = "%06X:M%dX%d" % (t["pc24"], t["m"], t["x"])
            if d["resolution"] in ("aot_exact", "lle_exact") and tk not in nodes and (t["pc24"] & 0xFFFF) >= 0x2000:
                found[(t["pc24"], t["m"], t["x"])] = d["site_pc24"]
        for r in node.get("reasons", ()):
            m = UNPROVEN.fullmatch(r)
            if m:
                found[(int(m.group(2), 16), int(m.group(3)), int(m.group(4)))] = int(m.group(1), 16)

existing = defaultdict(set)
for p in CFG.glob("bank*.cfg"):
    for ln in p.read_text().splitlines():
        t = ln.split()
        if len(t) >= 3 and t[0] == "func":
            mx = [w for w in t if w.startswith("entry_mx:")]
            b = int(p.stem[4:], 16)
            if mx:
                mm, xx = (int(v) for v in mx[0][9:].split(","))
                existing[b].add((int(t[2], 16), mm, xx))

new = defaultdict(list)
for (target, mm, xx), site in sorted(found.items()):
    b = (target >> 16) & 0xFF
    if b != 0x7E and (target & 0xFFFF) < 0x8000:
        continue                                   # not a ROM code address
    if (target & 0xFFFF, mm, xx) in existing[b]:
        continue
    new[b].append((target, mm, xx, site))
    print("$%06X M%dX%d  (from $%06X)" % (target, mm, xx, site))
print(f"{len(found)} sites, {sum(len(v) for v in new.values())} new roots")

if WRITE:
    owned = defaultdict(list)
    for p in CFG.glob("bank*.cfg"):
        txt = p.read_text()
        if BEGIN in txt:
            blk = txt[txt.index(BEGIN):txt.index(END)]
            owned[int(p.stem[4:], 16)] += [ln for ln in blk.splitlines()[1:] if ln.startswith("func")]
    for b, rows in new.items():
        for target, mm, xx, site in rows:
            owned[b].append(f"func sf_{target:06x} {target & 0xFFFF:04x} entry_mx:{mm},{xx}   # from ${site:06X}")
    for b, lines in owned.items():
        p = CFG / f"bank{b:02x}.cfg"
        txt = p.read_text() if p.exists() else f"bank = {b:02x}\n"
        if BEGIN in txt:
            txt = txt[:txt.index(BEGIN)] + txt[txt.index(END) + len(END):].lstrip("\n")
        txt = txt.rstrip("\n") + "\n" + BEGIN + "\n" + "\n".join(sorted(set(lines))) + "\n" + END + "\n"
        p.write_text(txt)
    print("written")
