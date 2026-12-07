"""sf_find_poll_loops.py (find_poll_loops.py with the ROM in POLL_ROM and the recipe in POLL_CFG) [gen_dir]: list ZAMN's busy-wait loops for the native recipe's `wait_poll` lines.

A busy-wait loop is a compiled block that branches back to its own start and whose instructions only load, compare
and test memory (no store, no call, no register increment, no hardware-register read): nothing inside it can change
what it reads, so on the SNES only an interrupt (ZAMN takes only the NMI) ends it. Natively such a loop must hand the
CPU to the frame (cpu_wait_for_interrupt) instead of spinning: the recipe's `wait_poll <branch pc16>` does that.

Self-loops are found in the generated C (src/gen_native: a block labelled L_XXXX_MmXx whose own code holds
`goto L_XXXX_MmXx`), then decoded from the ROM with snesrecomp's decoder at that M/X. Output: one line per site,
grouped by the bank file of the recipe (bank & $7F), and the loops it rejected with the reason.
Read-only: reads the generated C and the ROM.
"""
import re
import sys
from collections import defaultdict
from pathlib import Path

ENGINE = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(ENGINE / "recompiler"))
import snes65816 as s  # noqa: E402

import os; ROM = os.environ["POLL_ROM"]
_args = [a for a in sys.argv[1:] if not a.startswith("--")]
GEN = Path(_args[0] if _args else str(Path(os.environ.get("GAME_PROJECT") or sys.exit("set GAME_PROJECT to the game project checkout")) / "src" / "gen_native"))

rom = s.load_rom(ROM)
s.set_rom_mapping(s.detect_rom_mapping(rom))

FUNC = re.compile(r"^RecompReturn bank_([0-9A-Fa-f]{2})_([0-9A-Fa-f]{4})_M(\d)X(\d)\(CpuState \*cpu\)")
LABEL = re.compile(r"^\s*L_([0-9A-Fa-f]{4})_M(\d)X(\d):")

READ_ONLY = {"LDA", "LDX", "LDY", "CMP", "CPX", "CPY", "AND", "ORA", "EOR", "BIT"}
BRANCH = {0xD0: "BNE", 0xF0: "BEQ", 0x10: "BPL", 0x30: "BMI", 0x90: "BCC", 0xB0: "BCS", 0x50: "BVC", 0x70: "BVS"}

candidates = set()
for f in sorted(GEN.glob("*.c")):
    bank = None
    cur = None
    body = []
    def close():
        if cur and re.search(r"goto L_%s_M%sX%s;" % cur[1:], "\n".join(body)):
            candidates.add((cur[0], int(cur[1], 16), int(cur[2]), int(cur[3])))
    for line in f.read_text(encoding="utf-8", errors="replace").splitlines():
        m = FUNC.match(line)
        if m:
            close(); cur = None; body = []
            bank = int(m.group(1), 16)
            continue
        m = LABEL.match(line)
        if m and bank is not None:
            close()
            cur = (bank, m.group(1).upper(), m.group(2), m.group(3))
            body = []
            continue
        if cur:
            body.append(line)
    close()

sites = defaultdict(set)
rejected = []
for bank, start, m, x in sorted(candidates):
    pc = start
    ok, why, branch_pc = True, "", None
    for _ in range(12):
        if pc < 0x8000:    # named functions (wram_*, sf_*) leave `bank` as the last bank_ header: below $8000 is WRAM code
            bank = 0x7E
        if bank == 0x7E:   # Star Fox's WRAM code: $7E:3193.. is ROM $02:8000.. (the recipe's reloc)
            if not 0x3193 <= pc < 0x3193 + 0x59C2:
                ok, why = False, "WRAM outside the reloc"; break
            off = s.rom_offset(0x02, 0x8000 + pc - 0x3193)
        else:
            off = s.rom_offset(bank, pc)
        insn = s.decode_insn(rom, off, pc, bank, m, x)
        if insn is None:
            ok, why = False, "undecodable"; break
        op = rom[off]
        text = str(insn)
        mnem = (insn.mnem or "").upper()
        nxt = (pc + insn.length) & 0xFFFF
        if op in BRANCH:
            target = (nxt + (rom[off + 1] - 256 if rom[off + 1] >= 128 else rom[off + 1])) & 0xFFFF
            if target == start:
                branch_pc = pc; break
            ok, why = False, f"inner branch at ${pc:04X}"; break
        if mnem not in READ_ONLY:
            ok, why = False, f"{mnem} at ${pc:04X}"; break
        # operand address: refuse hardware registers ($2100-$21FF, $4000-$43FF) in bank 00-3F/80-BF
        opnd = text.split(mnem, 1)[-1] if mnem in text else ""
        mm = re.search(r"\$([0-9A-Fa-f]{4,6})", opnd)
        if mm and "#" not in opnd:
            a = int(mm.group(1), 16) & 0xFFFF
            if 0x2100 <= a <= 0x21FF or 0x4000 <= a <= 0x43FF:
                ok, why = False, f"reads hardware ${a:04X}"; break
        pc = nxt
    else:
        ok, why = False, "too long"
    if ok and branch_pc == start:
        ok, why = False, "a branch to itself (no read: a deliberate hang)"
    if ok and branch_pc is not None:
        sites[bank & 0x7F].add(branch_pc)
        print(f"poll ${bank:02X}:{start:04X} M{m}X{x} branch ${branch_pc:04X}")
    else:
        rejected.append(f"${bank:02X}:{start:04X} M{m}X{x}: {why}")

print()
for b in sorted(sites):
    print(f"# bank{b:02x}.cfg: " + " ".join(f"wait_poll {p:04x}" for p in sorted(sites[b])))
print()
if "--write" in sys.argv:
    cfg_dir = Path(os.environ["POLL_CFG"])
    for b in sorted(sites):
        if b == 0x7E:   # the emitter takes no wait_poll in WRAM code (rom_offset refuses bank $7E): listed only
            print(f"WRAM polls (not written): {sorted(sites[b])}"); continue
        cfg = cfg_dir / f"bank{b:02x}.cfg"
        if not cfg.exists():
            print(f"NO RECIPE FILE for bank {b:02X}: {sorted(sites[b])}"); continue
        lines = cfg.read_text(encoding="utf-8").splitlines()
        out, skip = [], False
        for ln in lines:
            if ln.startswith("# >>> BEGIN wait_poll_scan"): skip = True; continue
            if ln.startswith("# <<< END wait_poll_scan"): skip = False; continue
            if not skip: out.append(ln)
        have = {l.split()[1].lower() for l in out if l.startswith("wait_poll ")}
        new = [p for p in sorted(sites[b]) if f"{p:04x}" not in have]
        out.append("# >>> BEGIN wait_poll_scan (routes/find_poll_loops.py --write; regenerate, do not edit)")
        out.append("# Busy-wait loops: a block that branches back to its own start and only loads, compares and tests")
        out.append("# WRAM -- only an interrupt can end it, so natively the branch hands the CPU to the frame.")
        out += [f"wait_poll {p:04x}" for p in new]
        out.append("# <<< END wait_poll_scan")
        cfg.write_text("\n".join(out) + "\n", encoding="utf-8")
        print(f"wrote {len(new)} wait_poll lines to {cfg.name}")
print(f"{len(rejected)} self-loops rejected:")
for r in rejected:
    print("  " + r)
