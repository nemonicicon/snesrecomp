"""state_routine_scan.py [--write]: the thread state routines ZAMN calls through its pha_rts_call sites.

At each pha_rts_call site (recomp_native/bankNN.cfg) a thread calls its current state routine: PEA <rts>; LDA <dp>;
DEC A; PHA; RTS -- the RTS goes to the address held in the direct-page variable <dp>, in the site's own bank, with the
site's 16-bit A and X. The game sets a state with LDA #<addr>; STA <dp> (bytes A9 lo hi 85 dp) anywhere in that bank.
This finds, for each site, the variable (the LDA dp in the 4 bytes before DEC A; PHA), then every LDA #imm16; STA dp
to it in the same bank, and lists the targets as roots (func + entry_mx:0,0). A site whose A does not come from
`LDA dp` right there is listed for reading by hand.

--write (re)writes the "state_routine_scan" block of each bankNN.cfg. Read-only on the ROM.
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


def off(bank, a):
    return ((bank & 0x7F) << 15) | (a & 0x7FFF)


sites = []
for f in sorted(CFG.glob("bank0*.cfg")):
    b = int(f.stem[4:], 16)
    for ln in f.read_text(encoding="utf-8").splitlines():
        if ln.startswith("pha_rts_call "):
            sites.append((b, int(ln.split()[1], 16)))

targets = defaultdict(set)       # cfg bank -> {pc16}
by_hand = []
for b, pc in sites:
    o = off(b, pc)
    # ... LDA dp (A5 dp); DEC A (3A); PHA (48) at pc
    if rom[o] != 0x48 or rom[o - 1] != 0x3A:
        by_hand.append(f"${b | 0x80:02X}:{pc:04X} not DEC A; PHA"); continue
    if rom[o - 3] == 0xA5:
        store = bytes([0x85, rom[o - 2]])                 # LDA dp; DEC A; PHA
    elif rom[o - 6] == 0xA5 and rom[o - 4] == 0xF4:      # LDA dp; PEA rts; DEC A; PHA
        store = bytes([0x85, rom[o - 5]])
    elif rom[o - 8] == 0xA5 and rom[o - 6] == 0xF0 and rom[o - 4] == 0xF4:   # LDA dp; BEQ; PEA rts; DEC A; PHA
        store = bytes([0x85, rom[o - 7]])
    elif rom[o - 4] == 0xAD:                               # LDA abs; DEC A; PHA
        store = bytes([0x8D, rom[o - 3], rom[o - 2]])
    else:
        by_hand.append(f"${b | 0x80:02X}:{pc:04X} A not from LDA dp: {rom[o - 8:o + 1].hex()}"); continue
    dp = store[1] if len(store) == 2 else store[1] | (store[2] << 8)
    lo, hi = off(b, 0x8000), off(b, 0xFFFF) + 1
    found = []
    # LDA #imm16 [; LDY/LDX #imm16] [; BRA to] STA <var>: the immediate is the state
    for m in re.finditer(b"\xA9", rom[lo:hi]):
        p = lo + m.start()
        q = p + 3
        if q + 3 <= hi and rom[q] in (0xA0, 0xA2):
            q += 3
        if q + 2 <= hi and rom[q] == 0x80:
            rel = rom[q + 1]
            q = q + 2 + (rel - 256 if rel >= 128 else rel)
        if q < lo or q + len(store) > hi or rom[q:q + len(store)] != store or q == p + 3:
            continue                                      # q == p + 3: the plain case, counted below
        t = rom[p + 1] | (rom[p + 2] << 8)
        if 0x8000 <= t < 0xFFF0:
            targets[b].add(t)
            found.append(t)
    for m in re.finditer(re.escape(store), rom[lo:hi]):
        s = lo + m.start()
        if rom[s - 3] == 0xA9:                             # LDA #imm16; STA <var>
            t = rom[s - 2] | (rom[s - 1] << 8)
            if t < 0x8000 or t >= 0xFFF0:                  # $FFFF/$FFFE: sentinels, not code
                continue
            targets[b].add(t)
            found.append(t)
        elif rom[s - 3] in (0xBD, 0xB9):                   # LDA table,X / table,Y; STA <var>: the table's entries
            base = rom[s - 2] | (rom[s - 1] << 8)
            if base < 0x8000:
                continue
            for k in range(64):                            # entries while they are code addresses in this bank
                e = off(b, base + 2 * k)
                if base + 2 * k + 1 > 0xFFFF:
                    break
                t = rom[e] | (rom[e + 1] << 8)
                if t < 0x8000 or t >= 0xFFF0:
                    break
                targets[b].add(t)
                found.append(t)
    print(f"site ${b | 0x80:02X}:{pc:04X} dp ${dp:02X}: {len(found)} state(s) " + " ".join(f"${t:04X}" for t in sorted(set(found))))

print()
for b in sorted(targets):
    print(f"bank{b:02x}.cfg: {len(targets[b])} state routines")
if by_hand:
    print("\nby hand:")
    for h in by_hand:
        print("  " + h)

if "--write" in sys.argv:
    for b in sorted(targets):
        cfg = CFG / f"bank{b:02x}.cfg"
        lines = cfg.read_text(encoding="utf-8").splitlines()
        out, skip = [], False
        for ln in lines:
            if ln.startswith("# >>> BEGIN state_routine_scan"): skip = True; continue
            if ln.startswith("# <<< END state_routine_scan"): skip = False; continue
            if not skip: out.append(ln)
        have = set()
        for ln in out:
            mm = re.match(r"func \S+ ([0-9a-fA-F]{4}) ", ln)
            if mm: have.add(int(mm.group(1), 16))
        new = [t for t in sorted(targets[b]) if t not in have]
        out.append("# >>> BEGIN state_routine_scan (routes/state_routine_scan.py --write; regenerate, do not edit)")
        out.append("# Thread state routines: LDA #addr; STA dp to the variable a pha_rts_call site calls through. Entered")
        out.append("# by that RTS with the site's 16-bit A and X.")
        out += [f"func State_{b | 0x80:02X}{t:04X} {t:04x} entry_mx:0,0" for t in new]
        out.append("# <<< END state_routine_scan")
        cfg.write_text("\n".join(out) + "\n", encoding="utf-8")
        print(f"wrote {len(new)} roots to {cfg.name}")
