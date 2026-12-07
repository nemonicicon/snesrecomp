"""spc_analyze.py -- the ZAMN sound driver's code, found statically from its entry, checked against what ran.

    py -3 spc_analyze.py <aram.bin> <entry hex> [coverage.bin ...] [--list]

aram.bin: the APU's 64 KB RAM after the game's boot upload (pc_main.c with NATIVE_ARAM_DUMP); entry: where the upload
jumped ($0600). coverage.bin: the addresses the SPC700 stand-in ran (NATIVE_SPC_COVERAGE), any number of them.

Follows control flow from the entry (branches, jumps, calls, PCALL/TCALL vectors in ARAM). Reports:
  - the instructions found, and the byte ranges they cover;
  - JMP [!a+X] sites (tables whose length is not known statically);
  - JMP !a whose operand bytes the driver writes itself (MOV !a, A / MOV !a, X / MOV !a, Y / MOVW d, YA ... into
    them): the self-modified dispatch the reference notes describe;
  - every address the stand-in ran that is not the start of an instruction found here (a decoding error, or code
    reached only through the dynamic sites) -- with --list, a disassembly.
Nothing here is the driver's code: it is read from the ARAM file at run time, which comes from the ROM.
"""
import sys
from spc700_isa import OPS, rel_target, word


def analyze(mem, entries):
    starts = {}                      # pc -> (opcode, length)
    work = list(entries)
    dyn_x = set()                    # JMP [!a+X] sites
    jmp_abs = {}                     # pc of JMP !a -> target
    while work:
        pc = work.pop()
        while pc not in starts:
            o = mem[pc]
            text, length, kind = OPS[o]
            starts[pc] = (o, length)
            nxt = (pc + length) & 0xFFFF
            if kind == "seq":
                pc = nxt
            elif kind in ("bcc", "cbr"):
                work.append(rel_target(pc, length, mem))
                pc = nxt
            elif kind == "bra":
                pc = rel_target(pc, length, mem)
            elif kind == "jmp":
                t = word(mem, pc + 1)
                jmp_abs[pc] = t
                pc = t
            elif kind == "jmpx":
                dyn_x.add(pc)
                break
            elif kind == "call":
                work.append(word(mem, pc + 1))
                pc = nxt
            elif kind == "pcall":
                work.append(0xFF00 | mem[(pc + 1) & 0xFFFF])
                pc = nxt
            elif kind == "tcall":
                n = o >> 4
                work.append(word(mem, 0xFFDE - 2 * n))
                pc = nxt
            else:                    # ret, stop
                break
    return starts, dyn_x, jmp_abs


def writes_to(mem, starts):
    """Absolute addresses written by stores in the found code: MOV !a, A/X/Y, MOV !a+X/Y, A (base only)."""
    w = {}
    for pc, (o, length) in starts.items():
        if o in (0xC5, 0xC9, 0xCC, 0xD5, 0xD6):
            w.setdefault(word(mem, pc + 1), []).append(pc)
    return w


def smc_tables(mem, starts, jmp_abs):
    """The self-modified dispatches: a JMP !a whose operand bytes are stored from split tables -- MOV A, !lo+X (or +Y)
    then MOV !jmp+1, A, and MOV A, !hi+X then MOV !jmp+2, A. The table length is the gap between the two halves (the
    high half follows the low one). Returns {jmp pc: (lo, hi, n, [targets])}."""
    prev = {}
    order = sorted(starts)
    for a, b in zip(order, order[1:]):
        if a + starts[a][1] == b:
            prev[b] = a
    out = {}
    for pc in jmp_abs:
        halves = {}
        for st, (o, length) in starts.items():
            if o != 0xC5:
                continue
            dst = word(mem, st + 1)
            if dst not in (pc + 1, pc + 2):
                continue
            p = prev.get(st)
            if p is None or starts[p][0] not in (0xF5, 0xF6):
                continue
            halves[dst - pc] = word(mem, p + 1)
        if 1 in halves and 2 in halves and halves[2] > halves[1]:
            lo, hi = halves[1], halves[2]
            n = hi - lo
            out[pc] = (lo, hi, n, [mem[lo + i] | (mem[hi + i] << 8) for i in range(n)])
    return out


def analyze_all(mem, entry):
    """Analyze, add the self-modified dispatches' table targets, and again, until nothing new is found."""
    entries = {entry}
    while True:
        starts, dyn_x, jmp_abs = analyze(mem, sorted(entries))
        tabs = smc_tables(mem, starts, jmp_abs)
        # a table entry below the program (the reference notes: two events jump to $0000, no song uses them) is not
        # followed: the recompiled dispatch STOPs there
        new = {t for (_, _, _, ts) in tabs.values() for t in ts if t >= entry} - entries
        if not new:
            return starts, dyn_x, jmp_abs, tabs
        entries |= new


def fmt(pc, mem):
    o = mem[pc]
    text, length, kind = OPS[o]
    raw = " ".join("%02X" % mem[(pc + i) & 0xFFFF] for i in range(length))
    t = text
    if "!a" in t:
        t = t.replace("!a", "!$%04X" % word(mem, pc + 1))
    if "#i" in t:
        t = t.replace("#i", "#$%02X" % mem[(pc + 1) & 0xFFFF])
    if "$FFi" in t:
        t = t.replace("$FFi", "$FF%02X" % mem[(pc + 1) & 0xFFFF])
    if kind in ("bcc", "bra", "cbr"):
        t = t.replace(" r", " $%04X" % rel_target(pc, length, mem)).replace(", r", ", $%04X" % rel_target(pc, length, mem))
    if " d" in t or "d." in t or "[d" in t:
        t = t.replace("d", "$%02X" % mem[(pc + 1) & 0xFFFF], 1)
    return "%04X  %-9s  %s" % (pc, raw, t)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    listing = "--list" in sys.argv
    mem = open(args[0], "rb").read()
    entry = int(args[1], 16)
    covs = [open(c, "rb").read() for c in args[2:]]
    starts, dyn_x, jmp_abs, tabs = analyze_all(mem, entry)
    lo, hi = min(starts), max(a + l for a, (o, l) in starts.items())
    print("found %d instructions from $%04X, spanning $%04X-$%04X" % (len(starts), entry, lo, hi - 1))
    for pc, (tlo, thi, n, ts) in sorted(tabs.items()):
        print("  dispatch JMP at $%04X: %d entries, low bytes $%04X, high bytes $%04X" % (pc, n, tlo, thi))
    w = writes_to(mem, starts)
    smc = sorted(pc for pc in jmp_abs if (pc + 1) in w or (pc + 2) in w)
    print("JMP [!a+X] sites: %s" % (", ".join("$%04X" % p for p in sorted(dyn_x)) or "none"))
    print("JMP !a whose operand the driver writes (self-modified): %d" % len(smc))
    for pc in smc:
        print("  $%04X (as uploaded: -> $%04X), written by %s" % (pc, jmp_abs[pc], ", ".join(
            "$%04X" % s for s in sorted(set(w.get(pc + 1, []) + w.get(pc + 2, []))))))
    ran = set()
    for c in covs:
        ran |= {a for a, v in enumerate(c) if v}
    if covs:
        miss = sorted(a for a in ran if a not in starts and a < 0xFFC0)
        print("addresses the stand-in ran: %d (below $FFC0: %d); not an instruction start found here: %d" % (
            len(ran), sum(1 for a in ran if a < 0xFFC0), len(miss)))
        for a in miss[:40]:
            print("  $%04X  %s" % (a, fmt(a, mem)))
        unran = sorted(a for a in starts if a not in ran)
        print("instructions found that never ran on these routes: %d" % len(unran))
    if listing:
        for pc in sorted(starts):
            print(fmt(pc, mem))


if __name__ == "__main__":
    main()
