"""gsu_recomp.py -- Static Nintendo Super FX (GSU-1) -> C recompiler.

Usage:
    py -3 gsu_recomp.py <rom.sfc> <out.c> [--entries bank:addr,...] [--targets targets.txt]

Performs prefix-aware static reachability analysis (tracking (pbr, pc, alt, b, sreg, dreg))
starting from all GSU task entry points, handles GSU-1 1-byte branch/jump/R15-write delay
slots exactly per superfx.c, and emits native C with zero interpreter loop.
"""
import sys
from collections import deque

# All 36 Star Fox (USA) GSU-1 task entry points (extracted from all 63 JSL $7E4EE3 sites + $01:AC1D)
STARFOX_DEFAULT_ENTRIES = [
    (0x01, 0x81AA), (0x01, 0x823E), (0x01, 0x8295), (0x01, 0x840A),
    (0x01, 0xA861), (0x01, 0xAAD3), (0x01, 0xAC1D), (0x01, 0xB09B),
    (0x01, 0xB0AB), (0x01, 0xB0CB), (0x01, 0xB0E2), (0x01, 0xB17F),
    (0x01, 0xB301), (0x01, 0xB4DF), (0x01, 0xB4EE), (0x01, 0xB509),
    (0x01, 0xB529), (0x01, 0xB54B), (0x01, 0xB674), (0x01, 0xB6A2),
    (0x01, 0xB6B7), (0x01, 0xB6C8), (0x01, 0xB6F8), (0x01, 0xB75A),
    (0x01, 0xB799), (0x01, 0xB7D1), (0x01, 0xB807), (0x01, 0xCBF6),
    (0x01, 0xCC59), (0x01, 0xD15B), (0x01, 0xD68B),
    (0x06, 0xFB5D), (0x06, 0xFB87), (0x06, 0xFBE6), (0x06, 0xFC31), (0x06, 0xFCCD),
]


def rom_read(rom, pbr, addr):
    a = ((pbr & 0x7F) << 16) | (addr & 0xFFFF)
    if (a & 0xC00000) == 0:
        p = (((a & 0x3F0000) >> 1) | (a & 0x7FFF)) & (len(rom) - 1)
        return rom[p]
    if (a & 0xE00000) == 0x400000:
        return rom[a & (len(rom) - 1)]
    return 0


def op_len(op, alt):
    """Instruction byte length (excluding any branch delay slot)."""
    if 0x05 <= op <= 0x0F:
        return 2
    if 0xA0 <= op <= 0xAF:
        return 2
    if 0xF0 <= op <= 0xFF:
        return 3
    return 1


def is_prefix_only(op, b):
    """True if op sets prefix state and does NOT reset prefix."""
    if 0x10 <= op <= 0x1F and not b:
        return True  # TO Rn
    if 0x20 <= op <= 0x2F:
        return True  # WITH Rn
    if op in (0x3D, 0x3E, 0x3F):
        return True  # ALT1 / ALT2 / ALT3
    if 0xB0 <= op <= 0xBF and not b:
        return True  # FROM Rn
    return False


def next_prefix(op, alt, b, sreg, dreg):
    """Return (alt, b, sreg, dreg) after executing op."""
    n = op & 15
    if 0x10 <= op <= 0x1F and not b:
        return (alt, b, sreg, n)
    if 0x20 <= op <= 0x2F:
        return (alt, 1, n, n)
    if op == 0x3D:
        return (alt | 1, 0, sreg, dreg)
    if op == 0x3E:
        return (alt | 2, 0, sreg, dreg)
    if op == 0x3F:
        return (alt | 3, 0, sreg, dreg)
    if 0xB0 <= op <= 0xBF and not b:
        return (alt, b, n, dreg)
    if 0x05 <= op <= 0x0F:
        # Branches do NOT reset prefix!
        return (alt, b, sreg, dreg)
    return (0, 0, 0, 0)


def writes_r15(op, alt, b, sreg, dreg):
    """True if op writes R15 directly (not branch/LOOP/JMP/LJMP), thus taking a 1-byte delay slot."""
    n = op & 15
    if op in (0x03, 0x04, 0x4D, 0x4F, 0x70, 0x95, 0x96, 0x97, 0x9E, 0x9F, 0xC0, 0xEF):
        return dreg == 15
    if 0x10 <= op <= 0x1F and b:
        return n == 15
    if 0x40 <= op <= 0x4B:
        return dreg == 15
    if op == 0x4C and (alt & 1):
        return dreg == 15
    if 0x50 <= op <= 0x5F:
        return dreg == 15
    if 0x60 <= op <= 0x6F:
        return dreg == 15 and not (alt == 3)
    if 0x71 <= op <= 0x7F or 0x80 <= op <= 0x8F or 0xC1 <= op <= 0xCF:
        return dreg == 15
    if 0xA0 <= op <= 0xAF:
        return n == 15 and not (alt & 2)
    if 0xB0 <= op <= 0xBF and b:
        return dreg == 15
    if 0xF0 <= op <= 0xFF:
        return n == 15 and not (alt & 2)
    return False


def analyze(rom, entries):
    """Prefix-aware BFS over reachable GSU states (pbr, pc, alt, b, sreg, dreg)."""
    visited = set()
    indirect_targets = set()  # (pbr, pc) with default prefix (0,0,0,0)
    work = deque()

    def push(pbr, pc, alt=0, b=0, sreg=0, dreg=0, is_ind=False):
        st = (pbr & 0x7F, pc & 0xFFFF, alt & 3, b & 1, sreg & 15, dreg & 15)
        if is_ind:
            indirect_targets.add((st[0], st[1]))
        if st not in visited:
            visited.add(st)
            work.append(st)

    for pbr, pc in entries:
        push(pbr, pc, 0, 0, 0, 0, is_ind=True)

    # Also track any static immediate loads into R11/R13/R15 or LINK/MOVE R13,R15
    while work:
        pbr, pc, alt, b, sreg, dreg = work.popleft()
        op = rom_read(rom, pbr, pc)
        length = op_len(op, alt)
        nxt = (pc + length) & 0xFFFF

        # STOP: terminates task, no delay slot
        if op == 0x00:
            continue

        # LINK #n: R11 = (pc + 1) + n -> return target!
        if 0x91 <= op <= 0x94:
            ret_pc = (pc + 1 + (op & 15)) & 0xFFFF
            push(pbr, ret_pc, 0, 0, 0, 0, is_ind=True)
            push(pbr, nxt, 0, 0, 0, 0)
            continue

        # MOVE R13, R15 (op=0x1D with b=1, sreg=15) or MOVES R13, R15 (op=0xBF with b=1, dreg=13)
        if (op == 0x1D and b and sreg == 15) or (op == 0xBF and b and dreg == 13):
            push(pbr, nxt, 0, 0, 0, 0, is_ind=True)

        # PC-relative return address: FROM R15; ALT2; ADD/SUB #n
        if alt == 2 and sreg == 15 and 0x50 <= op <= 0x5F:
            push(pbr, (pc + 1 + (op & 15)) & 0xFFFF, 0, 0, 0, 0, is_ind=True)
        if alt == 2 and sreg == 15 and 0x60 <= op <= 0x6F:
            push(pbr, (pc + 1 - (op & 15)) & 0xFFFF, 0, 0, 0, 0, is_ind=True)

        # IWT Rn, #imm (alt == 0): if n == 15, static jump with delay slot!
        if 0xF0 <= op <= 0xFF and alt == 0:
            imm = rom_read(rom, pbr, pc + 1) | (rom_read(rom, pbr, pc + 2) << 8)
            n = op & 15
            if n == 15:
                # Delay slot at nxt, operands (if multi-byte) come from imm!
                ds_op = rom_read(rom, pbr, nxt)
                ds_len = op_len(ds_op, 0)
                ds_alt, ds_b, ds_sr, ds_dr = next_prefix(ds_op, 0, 0, 0, 0)
                push(pbr, (imm + ds_len - 1) & 0xFFFF, ds_alt, ds_b, ds_sr, ds_dr)
                continue
            elif n in (11, 13):
                if imm >= 0x8000:
                    push(pbr, imm, 0, 0, 0, 0, is_ind=True)
            elif n == 0 and rom_read(rom, pbr, nxt) == 0x3A and imm >= 0x8000:
                # IWT R0, #ret_addr; STW (R10) -- pushes return address onto GSU stack!
                push(pbr, imm, 0, 0, 0, 0, is_ind=True)

        # Conditional / unconditional branches (0x05..0x0F): 1-byte delay slot opcode at pc+2!
        # If the delay-slot instruction is multi-byte (IBT/LMS/SMS/IWT/LM/SM), the GSU-1 pipeline
        # fetches its operand bytes from R15 AFTER the branch updates R15 (i.e. at `target` when
        # taken, and at `ds_pc + 1` when not taken)!
        if 0x05 <= op <= 0x0F:
            disp = rom_read(rom, pbr, pc + 1)
            if disp >= 128:
                disp -= 256
            target = (pc + 2 + disp) & 0xFFFF
            ds_pc = (pc + 2) & 0xFFFF
            ds_op = rom_read(rom, pbr, ds_pc)
            ds_len = op_len(ds_op, alt)
            ds_alt, ds_b, ds_sr, ds_dr = next_prefix(ds_op, alt, b, sreg, dreg)
            push(pbr, (target + ds_len - 1) & 0xFFFF, ds_alt, ds_b, ds_sr, ds_dr)
            if op != 0x05:  # conditional: can also fall through past delay slot!
                push(pbr, (ds_pc + ds_len) & 0xFFFF, ds_alt, ds_b, ds_sr, ds_dr)
            continue

        # LOOP (0x3C): delay slot at pc+1, branches to R13 or falls through to pc+2
        if op == 0x3C:
            ds_pc = nxt
            ds_op = rom_read(rom, pbr, ds_pc)
            ds_alt, ds_b, ds_sr, ds_dr = next_prefix(ds_op, 0, 0, 0, 0)
            push(pbr, (ds_pc + op_len(ds_op, 0)) & 0xFFFF, ds_alt, ds_b, ds_sr, ds_dr)
            continue

        # JMP / LJMP (0x98..0x9D): delay slot at pc+1, indirect jump!
        if 0x98 <= op <= 0x9D:
            continue

        # Direct write to R15 (e.g. MOVE R15, R11 / ADD R15 / LM R15, (xx)): delay slot at nxt, indirect jump!
        if writes_r15(op, alt, b, sreg, dreg):
            continue

        # Normal fall-through instruction
        na, nb, nsr, ndr = next_prefix(op, alt, b, sreg, dreg)
        push(pbr, nxt, na, nb, nsr, ndr)

    return visited, indirect_targets


def lbl(pbr, pc, alt=0, b=0, sreg=0, dreg=0):
    if (alt, b, sreg, dreg) == (0, 0, 0, 0):
        return f"L_{pbr:02X}_{pc:04X}"
    return f"L_{pbr:02X}_{pc:04X}_a{alt}b{b}s{sreg}d{dreg}"


def emit_op_body(rom, pbr, pc, op, alt, b, sreg, dreg, r15_expr=None, imm_pc=None):
    """Return C statements for a single non-control-flow instruction (or delay slot)."""
    n = op & 15
    # R15 value during this op is pc + op_len (for 1-byte ops: pc + 1) unless overridden
    r15_val = r15_expr if r15_expr is not None else f"0x{(pc + op_len(op, alt)) & 0xFFFF:04X}u"
    op_imm_pc = (pc + 1) & 0xFFFF if imm_pc is None else (imm_pc & 0xFFFF)

    # The GSU's registers r0-r14, RAMADDR and the flags S/Z/CY/OV live in the chunk function's locals (loaded at entry,
    # written back when the chunk is left: GSU_WB); R15 is the constant the pipeline gives at this point.
    def R(idx):
        return r15_val if idx == 15 else f"r{idx}"

    def W(idx, expr):
        if idx == 14:
            return f"r14 = (uint16_t)({expr}); g->romdr = gsu_bus_read(g, ((uint32_t)g->rombr << 16) | r14);"
        if idx == 15:
            return f"t15 = (uint16_t)({expr});"
        return f"r{idx} = (uint16_t)({expr});"

    def SZ(expr):
        return f"t16 = (uint16_t)({expr}); fS = t16 >> 15; fZ = (t16 == 0u);"

    FLAG = {'GSU_SFR_CY': 'fCY', 'GSU_SFR_OV': 'fOV', 'GSU_SFR_S': 'fS', 'GSU_SFR_Z': 'fZ'}

    def F(mask, cond):
        return f"{FLAG[mask]} = (({cond}) ? 1u : 0u);"

    sr = R(sreg)

    if op == 0x01:
        return ""  # NOP
    if op == 0x02:
        return f"g->cbr = (uint16_t)({r15_val} & 0xFFF0u);"
    if op == 0x03:  # LSR
        return f"t16 = {sr}; {F('GSU_SFR_CY', 't16 & 1u')} t16 >>= 1; {W(dreg, 't16')} {SZ('t16')}"
    if op == 0x04:  # ROL
        return f"t16 = {sr}; t32 = ((uint32_t)t16 << 1) | fCY; {F('GSU_SFR_CY', 't16 & 0x8000u')} {W(dreg, 't32')} {SZ('t32')}"
    if 0x10 <= op <= 0x1F:
        if not b:
            return ""  # TO Rn (prefix folded)
        return W(n, sr)  # MOVE Rn, R_sreg
    if 0x20 <= op <= 0x2F:
        return ""  # WITH Rn (prefix folded)
    if 0x30 <= op <= 0x3B:  # STW / STB (Rn)
        w = f"ramaddr = {R(n)}; RAM_W8(ramaddr, (uint8_t){sr});"
        if not (alt & 1):
            w += f" RAM_W8((uint16_t)(ramaddr ^ 1u), (uint8_t)({sr} >> 8));"
        return w
    if op in (0x3D, 0x3E, 0x3F):
        return ""  # ALT1/2/3 (prefix folded)
    if 0x40 <= op <= 0x4B:  # LDW / LDB (Rn)
        if not (alt & 1):
            return f"ramaddr = {R(n)}; t16 = RAM_R16(ramaddr); {W(dreg, 't16')}"
        return f"ramaddr = {R(n)}; t16 = RAM_R8(ramaddr); {W(dreg, 't16')}"
    if op == 0x4C:  # PLOT / RPIX
        if not (alt & 1):
            return "g->r[1] = r1; g->r[2] = r2; gsu_plot(g); r1 = g->r[1];"
        return f"g->r[1] = r1; g->r[2] = r2; t16 = gsu_rpix(g); {W(dreg, 't16')} {SZ('t16')}"
    if op == 0x4D:  # SWAP
        return f"t16 = {sr}; t16 = (uint16_t)((t16 >> 8) | (t16 << 8)); {W(dreg, 't16')} {SZ('t16')}"
    if op == 0x4E:  # COLOR / CMODE
        if not (alt & 1):
            return f"g->colr = gsu_color(g, (uint8_t){sr});"
        return f"g->por = (uint8_t)({sr} & 0x1Fu);"
    if op == 0x4F:  # NOT
        return f"t16 = (uint16_t)~{sr}; {W(dreg, 't16')} {SZ('t16')}"
    if 0x50 <= op <= 0x5F:  # ADD / ADC
        q = f"{n}u" if (alt & 2) else R(n)
        cy = "fCY" if (alt & 1) else "0u"
        return (f"ta = {sr}; tb = {q}; t32 = (uint32_t)ta + tb + {cy}; "
                f"{F('GSU_SFR_OV', '(~(ta ^ tb) & (tb ^ t32) & 0x8000u) != 0u')} "
                f"{F('GSU_SFR_CY', 't32 >= 0x10000u')} {W(dreg, 't32')} {SZ('t32')}")
    if 0x60 <= op <= 0x6F:  # SUB / SBC / CMP
        q = f"{n}u" if ((alt & 2) and not (alt & 1)) else R(n)
        bor = "(fCY ^ 1u)" if ((alt & 1) and not (alt & 2)) else "0u"
        store = "" if (alt == 3) else W(dreg, "ts")
        return (f"ta = {sr}; tb = {q}; ts = (int32_t)ta - (int32_t)tb - (int32_t){bor}; "
                f"{F('GSU_SFR_OV', '((ta ^ tb) & (ta ^ (uint32_t)ts) & 0x8000u) != 0u')} "
                f"{F('GSU_SFR_CY', 'ts >= 0')} {store} {SZ('(uint16_t)ts')}")
    if op == 0x70:  # MERGE
        return (f"t16 = (uint16_t)((r7 & 0xFF00u) | (r8 >> 8)); {W(dreg, 't16')} "
                f"{F('GSU_SFR_OV', 't16 & 0xC0C0u')} {F('GSU_SFR_S', 't16 & 0x8080u')} "
                f"{F('GSU_SFR_CY', 't16 & 0xE0E0u')} {F('GSU_SFR_Z', 't16 & 0xF0F0u')}")
    if 0x71 <= op <= 0x7F:  # AND / BIC
        q = f"{n}u" if (alt & 2) else R(n)
        rhs = f"(uint16_t)~({q})" if (alt & 1) else q
        return f"t16 = (uint16_t)({sr} & {rhs}); {W(dreg, 't16')} {SZ('t16')}"
    if 0x80 <= op <= 0x8F:  # MULT / UMULT
        q = f"{n}u" if (alt & 2) else R(n)
        if alt & 1:
            return f"t16 = (uint16_t)((uint8_t){sr} * (uint8_t)({q})); {W(dreg, 't16')} {SZ('t16')}"
        return f"t16 = (uint16_t)((int8_t){sr} * (int8_t)({q})); {W(dreg, 't16')} {SZ('t16')}"
    if op == 0x90:  # SBK
        return f"RAM_W16(ramaddr, {sr});"
    if 0x91 <= op <= 0x94:  # LINK #n
        return f"r11 = (uint16_t)({r15_val} + {n}u);"
    if op == 0x95:  # SEX
        return f"t16 = (uint16_t)(int16_t)(int8_t){sr}; {W(dreg, 't16')} {SZ('t16')}"
    if op == 0x96:  # ASR / DIV2
        if alt & 1:
            return (f"ta = {sr}; {F('GSU_SFR_CY', 'ta & 1u')} "
                    f"t16 = (uint16_t)((int16_t)ta >> 1) + (uint16_t)(((uint32_t)ta + 1u) >> 16); "
                    f"{W(dreg, 't16')} {SZ('t16')}")
        return f"ta = {sr}; {F('GSU_SFR_CY', 'ta & 1u')} t16 = (uint16_t)((int16_t)ta >> 1); {W(dreg, 't16')} {SZ('t16')}"
    if op == 0x97:  # ROR
        return f"ta = {sr}; t16 = (uint16_t)((fCY << 15) | (ta >> 1)); {F('GSU_SFR_CY', 'ta & 1u')} {W(dreg, 't16')} {SZ('t16')}"
    if op == 0x9E:  # LOB
        return (f"t16 = (uint16_t)({sr} & 0xFFu); {W(dreg, 't16')} "
                f"{F('GSU_SFR_S', 't16 & 0x80u')} {F('GSU_SFR_Z', 't16 == 0u')}")
    if op == 0x9F:  # FMULT / LMULT
        lo = "r4 = (uint16_t)ts; " if (alt & 1) else ""
        return (f"ts = (int32_t)(int16_t){sr} * (int32_t)(int16_t)r6; {lo}"
                f"t16 = (uint16_t)((uint32_t)ts >> 16); {W(dreg, 't16')} {SZ('t16')} {F('GSU_SFR_CY', 'ts & 0x8000u')}")
    if 0xA0 <= op <= 0xAF:  # IBT / LMS / SMS
        imm = rom_read(rom, pbr, op_imm_pc)
        if alt & 1:  # LMS
            return f"ramaddr = 0x{(imm << 1):04X}u; t16 = RAM_R16(ramaddr); {W(n, 't16')}"
        if alt & 2:  # SMS
            return f"ramaddr = 0x{(imm << 1):04X}u; RAM_W16(ramaddr, {R(n)});"
        simm = imm - 256 if imm >= 128 else imm
        return W(n, f"0x{simm & 0xFFFF:04X}u")
    if 0xB0 <= op <= 0xBF:
        if not b:
            return ""  # FROM Rn (prefix folded)
        return f"t16 = {R(n)}; {W(dreg, 't16')} {F('GSU_SFR_OV', 't16 & 0x80u')} {SZ('t16')}"  # MOVES
    if op == 0xC0:  # HIB
        return (f"t16 = (uint16_t)({sr} >> 8); {W(dreg, 't16')} "
                f"{F('GSU_SFR_S', 't16 & 0x80u')} {F('GSU_SFR_Z', 't16 == 0u')}")
    if 0xC1 <= op <= 0xCF:  # OR / XOR
        q = f"{n}u" if (alt & 2) else R(n)
        opr = "^" if (alt & 1) else "|"
        return f"t16 = (uint16_t)({sr} {opr} ({q})); {W(dreg, 't16')} {SZ('t16')}"
    if 0xD0 <= op <= 0xDE:  # INC Rn
        return f"t16 = (uint16_t)({R(n)} + 1u); {W(n, 't16')} {SZ('t16')}"
    if op == 0xDF:  # GETC / RAMB / ROMB
        if not (alt & 2):
            return "g->colr = gsu_color(g, g->romdr);"
        if not (alt & 1):
            return f"g->rambr = (uint8_t)({sr} & 1u); rbank = (uint32_t)(g->rambr & 1u) << 16;"
        return f"g->rombr = (uint8_t)({sr} & 0x7Fu);"
    if 0xE0 <= op <= 0xEE:  # DEC Rn
        return f"t16 = (uint16_t)({R(n)} - 1u); {W(n, 't16')} {SZ('t16')}"
    if op == 0xEF:  # GETB / GETBH / GETBL / GETBS
        if alt == 0:
            return W(dreg, "g->romdr")
        if alt == 1:
            return W(dreg, f"((uint16_t)g->romdr << 8) | ({sr} & 0xFFu)")
        if alt == 2:
            return W(dreg, f"({sr} & 0xFF00u) | g->romdr")
        return W(dreg, "(uint16_t)(int16_t)(int8_t)g->romdr")
    if 0xF0 <= op <= 0xFF:  # IWT / LM / SM
        imm = rom_read(rom, pbr, op_imm_pc) | (rom_read(rom, pbr, (op_imm_pc + 1) & 0xFFFF) << 8)
        if alt & 1:  # LM
            return f"ramaddr = 0x{imm:04X}u; t16 = RAM_R16(ramaddr); {W(n, 't16')}"
        if alt & 2:  # SM
            return f"ramaddr = 0x{imm:04X}u; RAM_W16(ramaddr, {R(n)});"
        return W(n, f"0x{imm:04X}u")

    raise ValueError(f"Unhandled GSU opcode ${op:02X} at ${pbr:02X}:{pc:04X}")


BRANCH_CONDS = {
    0x05: "1",
    0x06: "(fS == fOV)",   # BGE (S == OV)
    0x07: "(fS != fOV)",   # BLT (S != OV)
    0x08: "!fZ",           # BNE
    0x09: "fZ",            # BEQ
    0x0A: "!fS",           # BPL
    0x0B: "fS",            # BMI
    0x0C: "!fCY",          # BCC
    0x0D: "fCY",           # BCS
    0x0E: "!fOV",          # BVC
    0x0F: "fOV",           # BVS
}


def generate(rom, entries, out_path):
    visited, ind_targets = analyze(rom, entries)
    # Partition states into chunks ((pbr, pc >> CHUNK_BITS)): one C function each. Inside a chunk every transfer is a
    # goto, also the computed ones (LOOP to R13, JMP Rn, a write to R15) when their target is a state of the chunk:
    # a switch over those states (D_<prefix>). Leaving a chunk returns a token (prefix, pbr, pc) to gsu_run.
    CHUNK_BITS = 12
    chunks = {}
    for st in sorted(visited):
        ck = (st[0], st[1] >> CHUNK_BITS)
        chunks.setdefault(ck, []).append(st)

    def chunk_key(pbr, pc):
        return (pbr & 0x7F, (pc & 0xFFFF) >> CHUNK_BITS)

    def chunk_name(ck):
        return f"gsu_c_{ck[0]:02X}_{ck[1] << CHUNK_BITS:04X}"

    def pack_pref(alt=0, b=0, sreg=0, dreg=0):
        return (alt & 3) | ((b & 1) << 2) | ((sreg & 15) << 3) | ((dreg & 15) << 7)

    def pack_state(pbr, pc, alt=0, b=0, sreg=0, dreg=0):
        # 64-bit token: [pbr:8][pc:16] in low 24 bits, prefix in upper bits (0 for default prefix!)
        return (pack_pref(alt, b, sreg, dreg) << 24) | ((pbr & 0x7F) << 16) | (pc & 0xFFFF)

    lines = []
    emit = lines.append
    emit("/* gsu_code.c -- generated by starfox_n64/gsu/gsu_recomp.py. ROM-derived: NEVER COMMIT. */")
    emit(f"/* Reachable states: {len(visited)} across {len(chunks)} chunk(s), {len(ind_targets)} indirect targets. */")
    emit('#include "gsu_rt.h"')
    emit("#ifdef GSU_PROFILE")
    emit("extern unsigned long long gsu_prof[];")
    emit("#define GSU_PROF(op, alt) (gsu_prof[(op) | ((alt) << 8)]++)")
    emit("#else")
    emit("#define GSU_PROF(op, alt) ((void)0)")
    emit("#endif")
    emit("/* Game Pak RAM through the chunk's locals. It is 64 KB (Star Fox's GSU-1 board; gsu_run checks it): gsu_rt.h's")
    emit(" * (RAMBR << 16 | addr) & mask is then the 16-bit address itself, the RAM bank bit always masked away. */")
    emit("#define RAM_R8(a) (ram[(uint16_t)(a)])")
    emit("#define RAM_W8(a, v) (ram[(uint16_t)(a)] = (uint8_t)(v))")
    emit("#define RAM_R16(a) ((uint16_t)(RAM_R8(a) | (RAM_R8((uint16_t)((a) ^ 1u)) << 8)))")
    emit("#define RAM_W16(a, v) do { uint16_t w_ = (uint16_t)(v), a_ = (uint16_t)(a); RAM_W8(a_, w_); RAM_W8((uint16_t)(a_ ^ 1u), w_ >> 8); } while (0)")
    emit("/* the locals back into the core, when a chunk is left */")
    emit("#define GSU_WB() do { g->r[0] = r0; g->r[1] = r1; g->r[2] = r2; g->r[3] = r3; g->r[4] = r4; g->r[5] = r5; \\")
    emit("    g->r[6] = r6; g->r[7] = r7; g->r[8] = r8; g->r[9] = r9; g->r[10] = r10; g->r[11] = r11; g->r[12] = r12; \\")
    emit("    g->r[13] = r13; g->r[14] = r14; g->ramaddr = ramaddr; \\")
    emit("    g->sfr = (uint16_t)((g->sfr & ~(GSU_SFR_S | GSU_SFR_Z | GSU_SFR_CY | GSU_SFR_OV)) | (fS ? GSU_SFR_S : 0u) | \\")
    emit("                        (fZ ? GSU_SFR_Z : 0u) | (fCY ? GSU_SFR_CY : 0u) | (fOV ? GSU_SFR_OV : 0u)); } while (0)")
    emit("")

    for ck, sts in sorted(chunks.items()):
        in_chunk = set(sts)
        dispatch_needed = set()   # prefixes whose D_ switch this chunk uses
        body = []
        out = body.append

        def jump_to(pbr, pc, alt=0, b=0, sreg=0, dreg=0):
            if (pbr & 0x7F, pc & 0xFFFF, alt, b, sreg, dreg) in in_chunk:
                return f"goto {lbl(pbr, pc, alt, b, sreg, dreg)};"
            return f"{{ tok = 0x{pack_state(pbr, pc, alt, b, sreg, dreg):X}ULL; goto out; }}"

        heads = sorted(t[1] for t in ind_targets if t[0] == ck[0] and (t[0], t[1], 0, 0, 0, 0) in in_chunk)

        def jump_ind(pbr, pref, expr, at_pc=None):
            dispatch_needed.add(pref)
            fast = ""
            if at_pc is not None and pref == 0:
                # the loop head the analysis found nearest before this LOOP (MOVE R13, R15 / IWT R13): tried first, exactly
                prev = [h for h in heads if h <= at_pc]
                if prev:
                    fast = f"if (ind == 0x{prev[-1]:04X}u) goto {lbl(pbr, prev[-1])}; "
            return f"{{ ind = (uint16_t)({expr}); {fast}goto D_{pref:X}; }}"

        for st in sts:
            pbr, pc, alt, b, sreg, dreg = st
            op = rom_read(rom, pbr, pc)
            length = op_len(op, alt)
            nxt = (pc + length) & 0xFFFF
            out(f"{lbl(*st)}: /* ${pbr:02X}:{pc:04X} op=${op:02X} */")
            out(f"  GSU_PROF(0x{op:02X}, {alt});")

            if op == 0x00:  # STOP
                out("  GSU_WB();")
                out(f"  g->r[15] = 0x{(pc + 2) & 0xFFFF:04X}u;")
                out("  if (!(g->cfgr & 0x80u)) { g->sfr |= GSU_SFR_IRQ; g->irq_pending = true; }")
                out("  g->sfr &= (uint16_t)~(GSU_SFR_G | GSU_SFR_B | GSU_SFR_ALT1 | GSU_SFR_ALT2);")
                out("  return 0ULL;")
                continue

            if 0x05 <= op <= 0x0F:  # Branches
                disp = rom_read(rom, pbr, pc + 1)
                if disp >= 128:
                    disp -= 256
                target = (pc + 2 + disp) & 0xFFFF
                ds_pc = (pc + 2) & 0xFFFF
                ds_op = rom_read(rom, pbr, ds_pc)
                ds_len = op_len(ds_op, alt)
                ds_alt, ds_b, ds_sr, ds_dr = next_prefix(ds_op, alt, b, sreg, dreg)
                taken_next = (target + ds_len - 1) & 0xFFFF
                fall = (ds_pc + ds_len) & 0xFFFF
                if op == 0x05:  # BRA
                    ds_code = emit_op_body(rom, pbr, ds_pc, ds_op, alt, b, sreg, dreg,
                                           r15_expr=f"0x{taken_next:04X}u", imm_pc=target)
                    if ds_code:
                        out(f"  {ds_code}")
                    out(f"  {jump_to(pbr, taken_next, ds_alt, ds_b, ds_sr, ds_dr)}")
                elif ds_len == 1:
                    out(f"  tk = ({BRANCH_CONDS[op]});")
                    ds_r15 = f"(tk ? 0x{taken_next:04X}u : 0x{fall:04X}u)"
                    ds_code = emit_op_body(rom, pbr, ds_pc, ds_op, alt, b, sreg, dreg, r15_expr=ds_r15)
                    if ds_code:
                        out(f"  {ds_code}")
                    out(f"  if (tk) {jump_to(pbr, taken_next, ds_alt, ds_b, ds_sr, ds_dr)}")
                    out(f"  {jump_to(pbr, fall, ds_alt, ds_b, ds_sr, ds_dr)}")
                else:
                    # Multi-byte delay slot: taken path reads operands from `target`, fall-through from `ds_pc + 1`!
                    out(f"  tk = ({BRANCH_CONDS[op]});")
                    ds_taken = emit_op_body(rom, pbr, ds_pc, ds_op, alt, b, sreg, dreg,
                                            r15_expr=f"0x{taken_next:04X}u", imm_pc=target)
                    ds_fall = emit_op_body(rom, pbr, ds_pc, ds_op, alt, b, sreg, dreg,
                                           r15_expr=f"0x{fall:04X}u", imm_pc=(ds_pc + 1) & 0xFFFF)
                    out("  if (tk) {")
                    if ds_taken:
                        out(f"    {ds_taken}")
                    out(f"    {jump_to(pbr, taken_next, ds_alt, ds_b, ds_sr, ds_dr)}")
                    out("  }")
                    if ds_fall:
                        out(f"  {ds_fall}")
                    out(f"  {jump_to(pbr, fall, ds_alt, ds_b, ds_sr, ds_dr)}")
                continue

            if op == 0x3C:  # LOOP
                ds_pc = nxt
                ds_op = rom_read(rom, pbr, ds_pc)
                ds_alt, ds_b, ds_sr, ds_dr = next_prefix(ds_op, 0, 0, 0, 0)
                ds_pref = pack_pref(ds_alt, ds_b, ds_sr, ds_dr)
                fall = (ds_pc + op_len(ds_op, 0)) & 0xFFFF
                out("  r12 = (uint16_t)(r12 - 1u); fS = r12 >> 15; fZ = (r12 == 0u);")
                out("  tk = (r12 != 0u);")
                ds_code = emit_op_body(rom, pbr, ds_pc, ds_op, 0, 0, 0, 0, r15_expr=f"(tk ? r13 : 0x{fall:04X}u)")
                if ds_code:
                    out(f"  {ds_code}")
                out(f"  if (tk) {jump_ind(pbr, ds_pref, 'r13', at_pc=pc)}")
                out(f"  {jump_to(pbr, fall, ds_alt, ds_b, ds_sr, ds_dr)}")
                continue

            if 0x98 <= op <= 0x9D:  # JMP / LJMP
                n = op & 15
                ds_pc = nxt
                ds_op = rom_read(rom, pbr, ds_pc)
                ds_alt, ds_b, ds_sr, ds_dr = next_prefix(ds_op, 0, 0, 0, 0)
                ds_pref = pack_pref(ds_alt, ds_b, ds_sr, ds_dr)
                if not (alt & 1):  # JMP Rn
                    out(f"  t15 = r{n};")
                    ds_code = emit_op_body(rom, pbr, ds_pc, ds_op, 0, 0, 0, 0, r15_expr="t15")
                    if ds_code:
                        out(f"  {ds_code}")
                    out(f"  {jump_ind(pbr, ds_pref, 't15')}")
                else:  # LJMP Rn: another bank, through gsu_run
                    out(f"  g->pbr = (uint8_t)(r{n} & 0x7Fu); t15 = r{sreg}; g->cbr = (uint16_t)(t15 & 0xFFF0u);")
                    ds_code = emit_op_body(rom, pbr, ds_pc, ds_op, 0, 0, 0, 0, r15_expr="t15")
                    if ds_code:
                        out(f"  {ds_code}")
                    out(f"  tok = 0x{(ds_pref << 24):X}ULL | ((uint64_t)g->pbr << 16) | (uint64_t)t15; goto out;")
                continue

            if 0xF0 <= op <= 0xFF and alt == 0 and (op & 15) == 15:  # IWT R15, #imm
                imm = rom_read(rom, pbr, pc + 1) | (rom_read(rom, pbr, pc + 2) << 8)
                ds_pc = nxt
                ds_op = rom_read(rom, pbr, ds_pc)
                ds_len = op_len(ds_op, 0)
                taken_next = (imm + ds_len - 1) & 0xFFFF
                ds_alt, ds_b, ds_sr, ds_dr = next_prefix(ds_op, 0, 0, 0, 0)
                ds_code = emit_op_body(rom, pbr, ds_pc, ds_op, 0, 0, 0, 0,
                                       r15_expr=f"0x{taken_next:04X}u", imm_pc=imm)
                if ds_code:
                    out(f"  {ds_code}")
                out(f"  {jump_to(pbr, taken_next, ds_alt, ds_b, ds_sr, ds_dr)}")
                continue

            if writes_r15(op, alt, b, sreg, dreg):
                code = emit_op_body(rom, pbr, pc, op, alt, b, sreg, dreg)
                ds_pc = nxt
                ds_op = rom_read(rom, pbr, ds_pc)
                ds_alt, ds_b, ds_sr, ds_dr = next_prefix(ds_op, 0, 0, 0, 0)
                ds_pref = pack_pref(ds_alt, ds_b, ds_sr, ds_dr)
                ds_code = emit_op_body(rom, pbr, ds_pc, ds_op, 0, 0, 0, 0, r15_expr="t15")
                if code:
                    out(f"  {code}")
                if ds_code:
                    out(f"  {ds_code}")
                out(f"  {jump_ind(pbr, ds_pref, 't15')}")
                continue

            # Normal instruction
            code = emit_op_body(rom, pbr, pc, op, alt, b, sreg, dreg)
            if code:
                out(f"  {code}")
            na, nb, nsr, ndr = next_prefix(op, alt, b, sreg, dreg)
            out(f"  {jump_to(pbr, nxt, na, nb, nsr, ndr)}")

        emit(f"static uint64_t {chunk_name(ck)}(GsuCore *g, uint64_t tok) {{")
        emit("  uint16_t r0 = g->r[0], r1 = g->r[1], r2 = g->r[2], r3 = g->r[3], r4 = g->r[4], r5 = g->r[5], r6 = g->r[6],")
        emit("           r7 = g->r[7], r8 = g->r[8], r9 = g->r[9], r10 = g->r[10], r11 = g->r[11], r12 = g->r[12],")
        emit("           r13 = g->r[13], r14 = g->r[14], ramaddr = g->ramaddr;")
        emit("  unsigned fS = (g->sfr >> 3) & 1u, fZ = (g->sfr >> 1) & 1u, fCY = (g->sfr >> 2) & 1u, fOV = (g->sfr >> 4) & 1u;")
        emit("  uint8_t *const ram = g->ram; const uint32_t rmask = g->ram_mask; uint32_t rbank = (uint32_t)(g->rambr & 1u) << 16;")
        emit("  (void)ram; (void)rmask; (void)rbank;")
        emit("  uint16_t t16, ta, tb, t15 = 0, ind = 0; uint32_t t32; int32_t ts; bool tk;")
        emit("  (void)t16; (void)ta; (void)tb; (void)t15; (void)ind; (void)t32; (void)ts; (void)tk;")
        emit("  switch (tok) {")
        for st in sts:
            emit(f"    case 0x{pack_state(*st):X}ULL: goto {lbl(*st)};")
        emit('    default: gsu_stop(g, (uint8_t)(tok >> 16), (uint16_t)tok, "uncompiled GSU target", (unsigned)tok);')
        emit("  }")
        lines.extend(body)
        # computed transfers inside the chunk: the states of this chunk with that prefix, else back to gsu_run
        for pref in sorted(dispatch_needed):
            emit(f"D_{pref:X}:")
            emit("  switch (ind) {")
            for st in sts:
                if pack_pref(*st[2:]) == pref and st[0] == ck[0]:
                    emit(f"    case 0x{st[1]:04X}u: goto {lbl(*st)};")
            emit(f"    default: tok = 0x{(pref << 24) | (ck[0] << 16):X}ULL | (uint64_t)ind; goto out;")
            emit("  }")
        emit("out:")
        emit("  GSU_WB();")
        emit("  return tok;")
        emit("}")
        emit("")

    # Top-level trampoline
    emit("void gsu_run(GsuCore *g) {")
    emit("  if (g->ram_mask != 0xFFFFu) gsu_stop(g, g->pbr, g->r[15], \"the translated GSU code expects 64 KB of Game Pak RAM\", g->ram_mask);")
    emit("  uint64_t tok = ((uint64_t)(g->pbr & 0x7Fu) << 16) | (uint64_t)g->r[15];")
    emit("  while (g->sfr & GSU_SFR_G) {")
    emit("    if (((tok >> 16) & 0x7Fu) < 0x40u && (tok & 0x8000u) == 0u) tok |= 0x8000ULL;")
    emit(f"    uint32_t ck = (uint32_t)((tok & 0x7FFFFFu) >> {CHUNK_BITS});")
    emit("    switch (ck) {")
    for ck in sorted(chunks):
        key = (ck[0] << (16 - CHUNK_BITS)) | ck[1]
        emit(f"      case 0x{key:04X}u: tok = {chunk_name(ck)}(g, tok); break;")
    emit('      default: gsu_stop(g, (uint8_t)(tok >> 16), (uint16_t)tok, "uncompiled GSU chunk", (unsigned)tok);')
    emit("    }")
    emit("  }")
    emit("}")

    with open(out_path, "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print(f"gsu_recomp: {len(visited)} states across {len(chunks)} chunk(s), wrote {out_path} ({len(lines)} lines)")


def main():
    if len(sys.argv) < 3:
        raise SystemExit("Usage: py -3 gsu_recomp.py <rom.sfc> <out.c> [--targets file]")
    rom = open(sys.argv[1], "rb").read()
    if len(rom) % 0x8000 == 512:
        rom = rom[512:]
    out_path = sys.argv[2]
    entries = list(STARFOX_DEFAULT_ENTRIES)
    for off in range(0, 0x58, 4):
        entries.append((0x01, 0x8000 + off))
    if "--targets" in sys.argv:
        tfile = sys.argv[sys.argv.index("--targets") + 1]
        for line in open(tfile):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            b_s, a_s = line.split(":")
            entries.append((int(b_s, 16), int(a_s, 16)))
    generate(rom, entries, out_path)


if __name__ == "__main__":
    main()
