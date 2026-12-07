"""spc_recomp.py -- the ZAMN sound driver, SPC700 -> C (NATIVE_PLAN.md stage 4 step 2).

    py -3 spc_recomp.py <aram.bin> <entry hex> <out.c>

Reads the driver from the ARAM the game's boot upload leaves (pc_main.c NATIVE_ARAM_DUMP; it comes from the ROM, so
the C written here is never committed: spc/gen/ is ignored), finds its code with spc_analyze.py (from the entry, the
three self-modified dispatches' tables included), and writes one C function, spc_driver_run(), that does what the
code does: one label per instruction, branches as gotos, the SPC700's stack in ARAM page 1 as the hardware keeps it
(CALL pushes the return address, RET pops it and dispatches over the return points the analysis knows), each
self-modified JMP a dispatch over its table's targets read from the operand bytes as the driver left them. Memory and
I/O through native_spc.h (rd, wr: ARAM, the ports, the timers, the DSP's address and data registers). The opcodes
are only those the driver uses; any other is refused here, an unknown return or jump target STOPs at run time.
Flags as the SPC700 sets them (n z c v h p separately; the driver never pushes PSW).

Time: each instruction adds its documented cycle count to s->t (SPC700 clocks since power-on; a taken branch 2
more), so the driver's port and DSP writes carry the time the SPC700 would make them (native_apu.c).
The driver is run by events, not stepped: its idle wait -- a read of a timer counter ($FD-$FF) followed by a BEQ back
to the loop that polls -- becomes spc_idle(s) (the time moves on to the next timer tick, or to the game's present),
and the loop's head returns to the host once the driver's time has reached the game's (s->limit); the next call
resumes there (s->resume). A driver with no such wait is refused here (it would never give the host a turn).
"""
import sys
from spc700_isa import OPS, CYCLES, BRANCH_TAKEN, rel_target, word
from spc_analyze import analyze_all


def idle_sites(mem, starts):
    """{pc of the BEQ: loop head} for each MOV A, $FD/$FE/$FF followed by a backward BEQ."""
    out = {}
    for pc, (o, length) in starts.items():
        if o == 0xE4 and mem[(pc + 1) & 0xFFFF] in (0xFD, 0xFE, 0xFF):
            nx = (pc + length) & 0xFFFF
            if nx in starts and starts[nx][0] == 0xF0:
                head = rel_target(nx, 2, mem)
                if head <= pc:
                    out[nx] = head
    return out


def gen(mem, entry):
    starts, dyn_x, jmp_abs, tabs = analyze_all(mem, entry)
    assert not dyn_x, "JMP [!a+X] is not handled"
    calls = sorted(pc + 3 for pc, (o, l) in starts.items() if o == 0x3F)
    idle = idle_sites(mem, starts)
    if not idle:
        raise SystemExit("no idle wait (timer counter read + BEQ back) found: the driver would never return")
    heads = sorted(set(idle.values()))
    out = []
    emit = out.append
    emit("/* spc_driver.c -- written by native/spc/spc_recomp.py from the ARAM the game uploads. Derived from the ROM:")
    emit(" * never committed. %d instructions, entry $%04X, idle loop heads %s. */" % (
        len(starts), entry, ", ".join("$%04X" % h for h in heads)))
    emit('#include "native_spc.h"')
    emit("void spc_driver_run(SpcCore *s) {")
    emit("  uint8_t t8; uint16_t t16; unsigned r;")
    emit("  switch (s->resume) {")
    emit("    case 0: goto L_%04X;" % entry)
    for h in heads:
        emit("    case 0x%04X: goto L_%04X;" % (h, h))
    emit("    default: spc_stop(s, 0, \"resume at a point the recompiler does not know\", s->resume);")
    emit("  }")

    def d(pc):
        return mem[(pc + 1) & 0xFFFF]

    def a(pc):
        return word(mem, pc + 1)

    def i(pc):
        return mem[(pc + 1) & 0xFFFF]

    for pc in sorted(starts):
        o, length = starts[pc]
        text, _, kind = OPS[o]
        emit("L_%04X: /* %s */" % (pc, text))
        if pc in heads:
            emit("  if (s->t >= s->limit) { s->resume = 0x%04X; return; }" % pc)
        emit("  s->t += %d;" % CYCLES[o])
        nxt = (pc + length) & 0xFFFF
        dp, ab, im = d(pc), a(pc), i(pc)
        nz = lambda v: "s->n = (uint8_t)(%s) >> 7; s->z = (uint8_t)(%s) == 0;" % (v, v)
        cmp = lambda r_, m: "r = (unsigned)(%s) - (unsigned)(%s); s->c = r <= 0xFF; s->n = (uint8_t)r >> 7; s->z = (uint8_t)r == 0;" % (r_, m)
        adc = lambda m: ("t8 = (uint8_t)(%s); r = (unsigned)s->a + t8 + s->c; s->h = ((s->a & 15) + (t8 & 15) + s->c) > 15; "
                         "s->v = (~(s->a ^ t8) & (s->a ^ r) & 0x80) != 0; s->c = r > 0xFF; s->a = (uint8_t)r; %s") % (m, nz("s->a"))
        sbc = lambda m: ("t8 = (uint8_t)~(%s); r = (unsigned)s->a + t8 + s->c; s->h = ((s->a & 15) + (t8 & 15) + s->c) > 15; "
                         "s->v = (~(s->a ^ t8) & (s->a ^ r) & 0x80) != 0; s->c = r > 0xFF; s->a = (uint8_t)r; %s") % (m, nz("s->a"))
        DP = "0x%02X" % dp                        # the direct page is page 0 (the driver never sets P)
        DPX = "(uint8_t)(0x%02X + s->x)" % dp
        ABS = "0x%04X" % ab
        ABSX = "(uint16_t)(0x%04X + s->x)" % ab
        ABSY = "(uint16_t)(0x%04X + s->y)" % ab
        IDY = "(uint16_t)(rd16dp(s, 0x%02X) + s->y)" % dp       # [d]+Y
        IDX = "rd16dp(s, (uint8_t)(0x%02X + s->x))" % dp       # [d+X]
        body = {
            0x04: "s->a |= rd(s, %s); %s" % (DP, nz("s->a")),
            0x08: "s->a |= 0x%02X; %s" % (im, nz("s->a")),
            0x0B: "t8 = rd(s, %s); s->c = t8 >> 7; t8 <<= 1; wr(s, %s, t8); %s" % (DP, DP, nz("t8")),
            0x14: "s->a |= rd(s, %s); %s" % (DPX, nz("s->a")),
            0x1C: "s->c = s->a >> 7; s->a <<= 1; %s" % nz("s->a"),
            0x1D: "s->x--; %s" % nz("s->x"),
            0x20: "s->p = 0;",
            0x24: "s->a &= rd(s, %s); %s" % (DP, nz("s->a")),
            0x28: "s->a &= 0x%02X; %s" % (im, nz("s->a")),
            0x2B: "t8 = rd(s, %s); r = s->c; s->c = t8 >> 7; t8 = (uint8_t)((t8 << 1) | r); wr(s, %s, t8); %s" % (DP, DP, nz("t8")),
            0x2D: "push(s, s->a);",
            0x3C: "r = s->c; s->c = s->a >> 7; s->a = (uint8_t)((s->a << 1) | r); %s" % nz("s->a"),
            0x3D: "s->x++; %s" % nz("s->x"),
            0x3E: cmp("s->x", "rd(s, %s)" % DP),
            0x48: "s->a ^= 0x%02X; %s" % (im, nz("s->a")),
            0x4D: "push(s, s->x);",
            0x5C: "s->c = s->a & 1; s->a >>= 1; %s" % nz("s->a"),
            0x5D: "s->x = s->a; %s" % nz("s->x"),
            0x60: "s->c = 0;",
            0x64: cmp("s->a", "rd(s, %s)" % DP),
            0x68: cmp("s->a", "0x%02X" % im),
            0x6D: "push(s, s->y);",
            0x74: cmp("s->a", "rd(s, %s)" % DPX),
            0x76: cmp("s->a", "rd(s, %s)" % ABSY),
            0x7C: "r = s->c; s->c = s->a & 1; s->a = (uint8_t)((s->a >> 1) | (r << 7)); %s" % nz("s->a"),
            0x7D: "s->a = s->x; %s" % nz("s->a"),
            0x80: "s->c = 1;",
            0x84: adc("rd(s, %s)" % DP),
            0x85: adc("rd(s, %s)" % ABS),
            0x88: adc("0x%02X" % im),
            0x8B: "t8 = (uint8_t)(rd(s, %s) - 1); wr(s, %s, t8); %s" % (DP, DP, nz("t8")),
            0x8D: "s->y = 0x%02X; %s" % (im, nz("s->y")),
            0x94: adc("rd(s, %s)" % DPX),
            0x96: adc("rd(s, %s)" % ABSY),
            0x97: adc("rd(s, %s)" % IDY),
            0x9B: "t16 = %s; t8 = (uint8_t)(rd(s, t16) - 1); wr(s, t16, t8); %s" % (DPX, nz("t8")),
            0x9C: "s->a--; %s" % nz("s->a"),
            0x9F: "s->a = (uint8_t)((s->a >> 4) | (s->a << 4)); %s" % nz("s->a"),
            0xA4: sbc("rd(s, %s)" % DP),
            0xA8: sbc("0x%02X" % im),
            0xAB: "t8 = (uint8_t)(rd(s, %s) + 1); wr(s, %s, t8); %s" % (DP, DP, nz("t8")),
            0xAD: cmp("s->y", "0x%02X" % im),
            0xAE: "s->a = pop(s);",
            0xAF: "wr(s, s->x, s->a); s->x++;",
            0xB5: sbc("rd(s, %s)" % ABSX),
            0xB6: sbc("rd(s, %s)" % ABSY),
            0xBB: "t16 = %s; t8 = (uint8_t)(rd(s, t16) + 1); wr(s, t16, t8); %s" % (DPX, nz("t8")),
            0xBC: "s->a++; %s" % nz("s->a"),
            0xBD: "s->sp = s->x;",
            0xC4: "wr(s, %s, s->a);" % DP,
            0xC5: "wr(s, %s, s->a);" % ABS,
            0xC8: cmp("s->x", "0x%02X" % im),
            0xCB: "wr(s, %s, s->y);" % DP,
            0xCC: "wr(s, %s, s->y);" % ABS,
            0xCD: "s->x = 0x%02X; %s" % (im, nz("s->x")),
            0xCE: "s->x = pop(s);",
            0xCF: "r = (unsigned)s->y * s->a; s->a = (uint8_t)r; s->y = (uint8_t)(r >> 8); %s" % nz("s->y"),
            0xD4: "wr(s, %s, s->a);" % DPX,
            0xD5: "wr(s, %s, s->a);" % ABSX,
            0xD6: "wr(s, %s, s->a);" % ABSY,
            0xD7: "wr(s, %s, s->a);" % IDY,
            0xD8: "wr(s, %s, s->x);" % DP,
            0xDC: "s->y--; %s" % nz("s->y"),
            0xDD: "s->a = s->y; %s" % nz("s->a"),
            0xE4: "s->a = rd(s, %s); %s" % (DP, nz("s->a")),
            0xE5: "s->a = rd(s, %s); %s" % (ABS, nz("s->a")),
            0xE7: "s->a = rd(s, %s); %s" % (IDX, nz("s->a")),
            0xE8: "s->a = 0x%02X; %s" % (im, nz("s->a")),
            0xEB: "s->y = rd(s, %s); %s" % (DP, nz("s->y")),
            0xEC: "s->y = rd(s, %s); %s" % (ABS, nz("s->y")),
            0xEE: "s->y = pop(s);",
            0xF4: "s->a = rd(s, %s); %s" % (DPX, nz("s->a")),
            0xF5: "s->a = rd(s, %s); %s" % (ABSX, nz("s->a")),
            0xF6: "s->a = rd(s, %s); %s" % (ABSY, nz("s->a")),
            0xF7: "s->a = rd(s, %s); %s" % (IDY, nz("s->a")),
            0xF8: "s->x = rd(s, %s); %s" % (DP, nz("s->x")),
            0xFC: "s->y++; %s" % nz("s->y"),
            0xFD: "s->y = s->a; %s" % nz("s->y"),
        }
        tk = "s->t += %d; " % BRANCH_TAKEN
        if o in body:
            emit("  " + body[o])
        elif pc in idle:                                  # the idle wait: BEQ back to the polling loop's head
            emit("  if (s->z) { %sspc_idle(s); goto L_%04X; }" % (tk, idle[pc]))
        elif kind == "bcc":
            cond = {0x10: "!s->n", 0x90: "!s->c", 0xB0: "s->c", 0xD0: "!s->z", 0xF0: "s->z"}[o]
            emit("  if (%s) { %sgoto L_%04X; }" % (cond, tk, rel_target(pc, length, mem)))
        elif o == 0x2F:
            emit("  goto L_%04X;" % rel_target(pc, length, mem))
        elif o == 0xF3:                                   # BBC d.7, r
            emit("  if (!(rd(s, 0x%02X) & 0x80)) { %sgoto L_%04X; }" % (dp, tk, rel_target(pc, length, mem)))
        elif o == 0xFE:                                   # DBNZ Y, r
            emit("  if (--s->y) { %sgoto L_%04X; }" % (tk, rel_target(pc, length, mem)))
        elif o == 0x3F:                                   # CALL !a
            emit("  push(s, 0x%02X); push(s, 0x%02X); goto L_%04X;" % (nxt >> 8, nxt & 0xFF, ab))
        elif o == 0x6F:                                   # RET
            emit("  t16 = pop(s); t16 |= (uint16_t)(pop(s) << 8);")
            emit("  switch (t16) {")
            for rpt in calls:
                emit("    case 0x%04X: goto L_%04X;" % (rpt, rpt))
            emit("    default: spc_stop(s, 0x%04X, \"RET to an address no CALL pushed\", t16);" % pc)
            emit("  }")
        elif o == 0x5F:                                   # JMP !a
            if pc in tabs:
                targets = sorted(set(tabs[pc][3]))
                emit("  t16 = (uint16_t)(s->ram[0x%04X] | (s->ram[0x%04X] << 8));" % ((pc + 1) & 0xFFFF, (pc + 2) & 0xFFFF))
                emit("  switch (t16) {")
                for t in targets:
                    if t in starts:
                        emit("    case 0x%04X: goto L_%04X;" % (t, t))
                emit("    default: spc_stop(s, 0x%04X, \"dispatch to an address outside the driver's code\", t16);" % pc)
                emit("  }")
            else:
                emit("  goto L_%04X;" % ab)
        else:
            raise SystemExit("opcode $%02X (%s) at $%04X: not in the recompiler" % (o, text, pc))
    emit("}")
    # The code bytes recompiled here, so the runtime can check the game uploaded this driver (native_apu.c): the
    # contiguous ranges of every instruction found, hashed FNV-1a in address order.
    ranges = []
    for pc in sorted(starts):
        end = pc + starts[pc][1]
        if ranges and ranges[-1][1] >= pc:
            ranges[-1][1] = max(ranges[-1][1], end)
        else:
            ranges.append([pc, end])
    h = 0x811C9DC5
    for a, b in ranges:
        for i in range(a, b):
            h = ((h ^ mem[i & 0xFFFF]) * 0x01000193) & 0xFFFFFFFF
    emit("const uint16_t g_spc_driver_entry = 0x%04X;" % entry)
    emit("const uint32_t g_spc_driver_hash = 0x%08Xu;" % h)
    emit("uint32_t spc_driver_code_hash(const uint8_t *ram) {")
    emit("  static const uint16_t r[][2] = {%s};" % ", ".join("{0x%04X, 0x%04X}" % (a, b - a) for a, b in ranges))
    emit("  uint32_t h = 0x811C9DC5u;")
    emit("  for (unsigned k = 0; k < sizeof r / sizeof r[0]; k++)")
    emit("    for (unsigned i = 0; i < r[k][1]; i++) h = (h ^ ram[(uint16_t)(r[k][0] + i)]) * 0x01000193u;")
    emit("  return h;")
    emit("}")
    return "\n".join(out) + "\n", starts


def main():
    mem = open(sys.argv[1], "rb").read()
    entry = int(sys.argv[2], 16)
    text, starts = gen(mem, entry)
    with open(sys.argv[3], "w", encoding="utf-8") as f:
        f.write(text)
    print("wrote %s: %d instructions" % (sys.argv[3], len(starts)))


if __name__ == "__main__":
    main()
