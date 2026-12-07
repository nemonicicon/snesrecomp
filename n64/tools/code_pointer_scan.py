"""code_pointer_scan.py: the code addresses ZAMN hands to its thread and job routines, read from the ROM.

Every one of these routines takes a code address as Y:A (Y = bank, A = address):
  $80:825E / $80:8248  spawn a thread (first frame: P = $00, so the thread starts with 16-bit A and X)
  $80:8475             set the current thread's handler ($1300/$1330,X; called by $8480 after REP #$20, X 16-bit)
  $80:83AE / $80:8418  add a job to vblank queue A / B (called by RTL after REP #$30)
This finds every JSL / JML to them in the ROM (both LoROM mirrors), and every JSR / JMP from bank $00/$80 itself, and
reads the LDA #imm / LDY #imm that set A and Y just before it. A site where either is not an immediate right before the JSL is listed for reading by hand.

    python code_pointer_scan.py            -> one line per site, then the distinct targets
    python code_pointer_scan.py --cfg      -> the targets as cfg lines (func + entry_mx:0,0), grouped by bank
    python code_pointer_scan.py --write-cfg <recomp_native dir>
                                           -> (re)writes the "code_pointer_scan" block of each bank0N.cfg
Read-only on the ROM.
"""
import os
from pathlib import Path
import sys

ROM = os.environ.get("SNES_ROM") or sys.exit("set SNES_ROM to the path of your own dump of the game")
ROUTINES = {0x825E: "spawn", 0x8248: "spawn_low", 0x8475: "set_handler", 0x83AE: "queue_a", 0x8418: "queue_b"}


def rom_addr(off):
    """LoROM file offset -> the $80-bank address of those bytes."""
    return ((0x80 | (off >> 15)) << 16) | 0x8000 | (off & 0x7FFF)


def imm16(rom, off, opcode):
    return rom[off] == opcode and off >= 0


def main():
    rom = open(ROM, "rb").read()
    if len(rom) % 0x8000 == 512:
        rom = rom[512:]
    sites = []
    for off in range(len(rom) - 3):
        op = rom[off]
        if op in (0x22, 0x5C):                       # JSL / JML long
            lo, hi, bank = rom[off + 1], rom[off + 2], rom[off + 3]
            if bank not in (0x00, 0x80):
                continue
        elif op in (0x20, 0x4C) and (off >> 15) == 0:  # JSR / JMP abs from bank $00/$80 itself
            lo, hi = rom[off + 1], rom[off + 2]
        else:
            continue
        target = (hi << 8) | lo
        if target not in ROUTINES:
            continue
        # The two instructions before the JSL: LDA #imm16 (A9) and LDY #imm16 (A0), in either order.
        a = y = None
        for first, second in ((off - 6, off - 3),):
            ops = {rom[first]: first, rom[second]: second} if first >= 0 else {}
            if 0xA9 in ops and 0xA0 in ops:
                a = rom[ops[0xA9] + 1] | (rom[ops[0xA9] + 2] << 8)
                y = rom[ops[0xA0] + 1] | (rom[ops[0xA0] + 2] << 8)
        sites.append((rom_addr(off), ROUTINES[target], a, y))
    targets = {}
    unresolved = []
    # Two spawn sites read Y:A from ROM tables (rows read off the code that indexes them):
    #   $80:ED74  LDA $ED8C,X / LDY $ED8E,X, X = 6 * $1CBC,Y: 14 rows of (addr, bank, param) at $80:ED8C
    #   $82:C0ED  LDA $C209,X / LDY $C20B,X, X = 2 * a nonzero even value: rows 1..11 of (addr, bank) at $82:C209
    def rd16(pc):
        off = (((pc >> 16) & 0x7F) << 15) | (pc & 0x7FFF)
        return rom[off] | (rom[off + 1] << 8)
    for row in range(14):
        base = 0x80ED8C + 6 * row
        targets.setdefault(((rd16(base + 2) & 0xFF) << 16) | rd16(base), set()).add("spawn_table_ED8C")
    for row in range(1, 12):
        base = 0x82C209 + 4 * row
        targets.setdefault(((rd16(base + 2) & 0xFF) << 16) | rd16(base), set()).add("spawn_table_C209")
    for pc, kind, a, y in sites:
        if a is None:
            unresolved.append((pc, kind))
            if "--cfg" not in sys.argv:
                print(f"${pc:06X} {kind:12s} A/Y not immediates: read by hand")
            continue
        t = ((y & 0xFF) << 16) | a
        targets.setdefault(t, set()).add(kind)
        if "--cfg" not in sys.argv:
            print(f"${pc:06X} {kind:12s} -> ${t:06X}")
    if "--cfg" in sys.argv:
        by_bank = {}
        for t in sorted(targets):
            by_bank.setdefault(t >> 16, []).append(t)
        for bank, ts in sorted(by_bank.items()):
            print(f"# bank ${bank:02X}")
            for t in ts:
                kinds = "/".join(sorted(targets[t]))
                print(f"func Code_{t:06X} {t & 0xFFFF:04x} entry_mx:0,0   # {kinds}")
    else:
        print(f"{len(sites)} sites, {len(targets)} distinct targets, {len(unresolved)} to read by hand")
    return 0


BEGIN = "# >>> BEGIN code_pointer_scan (routes/code_pointer_scan.py; regenerate, do not edit)"
END = "# <<< END code_pointer_scan"


def write_cfg(cfg_dir):
    """Rewrite each bank0N.cfg's code_pointer_scan block from --cfg's output (bank $8N targets -> bank0N.cfg)."""
    import io
    import os
    import re
    from contextlib import redirect_stdout
    buf = io.StringIO()
    sys.argv = [sys.argv[0], "--cfg"]
    with redirect_stdout(buf):
        main()
    groups = {}
    for line in buf.getvalue().splitlines():
        m = re.match(r"func Code_([0-9A-F]{6}) ([0-9a-f]{4}) entry_mx:0,0\s+# (.*)", line)
        if not m:
            continue
        t = int(m.group(1), 16)
        if t & 0xFFFF < 0x8000:
            continue                                   # the zero 'clear the handler' value
        groups.setdefault((t >> 16) & 0x7F, []).append((t, m.group(3)))
    for rb, items in sorted(groups.items()):
        path = os.path.join(cfg_dir, f"bank{rb:02x}.cfg")
        text = open(path, encoding="utf-8").read() if os.path.exists(path) else f"bank = {rb:x}\n"
        if BEGIN in text:
            text = text[:text.index(BEGIN)] + text[text.index(END) + len(END) + 1:]
        have = set(int(a, 16) for a in re.findall(r"^func \S+ ([0-9a-fA-F]{4})", text, re.M))
        lines = [BEGIN,
                 "# Code addresses the game passes as Y:A to its thread spawn ($80:825E/$8248), handler set ($80:8475) and",
                 "# vblank queue add ($80:83AE/$8418) routines: immediates at each JSL/JML/JSR/JMP, plus the spawn tables",
                 "# $80:ED8C and $82:C209. All are entered with 16-bit A and X (spawn's first frame has P = $00; the handler",
                 "# call and the queues REP first)."]
        n = 0
        for t, kinds in sorted(items):
            if t & 0xFFFF in have:
                lines.append(f"# ${t:06X} ({kinds}) is declared above")
                continue
            lines.append(f"func Code_{t:06X} {t & 0xFFFF:04x} entry_mx:0,0   # {kinds}")
            n += 1
        lines.append(END)
        if not text.endswith("\n"):
            text += "\n"
        open(path, "w", encoding="utf-8", newline="\n").write(text + "\n".join(lines) + "\n")
        print(f"{path}: {n} roots")


if __name__ == "__main__":
    if "--write-cfg" in sys.argv:
        write_cfg(sys.argv[sys.argv.index("--write-cfg") + 1])
        sys.exit(0)
    sys.exit(main())
