"""spc700_isa.py -- the SPC700's 256 opcodes: text, length in bytes, and how control goes on after them.

Written from the documented instruction set (the Sony SPC700 opcode map). Kinds:
  seq   on to the next instruction
  bcc   conditional relative branch (last byte), else on
  bra   unconditional relative branch
  cbr   compare-and-branch / decrement-and-branch / bit-test-and-branch: relative in the last byte, else on
  jmp   to an absolute address (bytes 1-2)
  jmpx  through the table at [!abs+X] (bytes 1-2)
  call  CALL !abs, then on
  pcall PCALL $FFxx (byte 1), then on
  tcall TCALL n (the vector at $FFDE - 2n), then on
  ret   RET / RETI
  stop  BRK, STOP, SLEEP
Operands in text: d = direct page byte, a = absolute word, i = immediate, r = relative, b = bit (from the opcode),
m.b = 13-bit address and bit (byte 1-2: address | bit << 13).
"""

OPS = {}


def op(code, text, length, kind="seq"):
    assert code not in OPS, hex(code)
    OPS[code] = (text, length, kind)


# column 0: branches and flag ops
for hi, (t0, t1) in enumerate([("NOP", "BPL r"), ("CLRP", "BMI r"), ("SETP", "BVC r"), ("CLRC", "BVS r"),
                               ("SETC", "BCC r"), ("EI", "BCS r"), ("DI", "BNE r"), ("CLRV", "BEQ r")]):
    op(hi * 0x20, t0, 1)
    op(hi * 0x20 + 0x10, t1, 2, "bcc")
# column 1: TCALL n
for n in range(16):
    op(n * 0x10 + 0x01, "TCALL %d" % n, 1, "tcall")
# column 2: SET1 d.b / CLR1 d.b
for b in range(8):
    op(b * 0x20 + 0x02, "SET1 d.%d" % b, 2)
    op(b * 0x20 + 0x12, "CLR1 d.%d" % b, 2)
# column 3: BBS d.b, r / BBC d.b, r
for b in range(8):
    op(b * 0x20 + 0x03, "BBS d.%d, r" % b, 3, "cbr")
    op(b * 0x20 + 0x13, "BBC d.%d, r" % b, 3, "cbr")
# columns 4-8: the ALU on A (OR AND EOR CMP ADC SBC), and the MOVs in rows C-F
alu = ["OR", "AND", "EOR", "CMP", "ADC", "SBC"]
for k, m in enumerate(alu):
    base = k * 0x20
    op(base + 0x04, "%s A, d" % m, 2)
    op(base + 0x14, "%s A, d+X" % m, 2)
    op(base + 0x05, "%s A, !a" % m, 3)
    op(base + 0x15, "%s A, !a+X" % m, 3)
    op(base + 0x06, "%s A, (X)" % m, 1)
    op(base + 0x16, "%s A, !a+Y" % m, 3)
    op(base + 0x07, "%s A, [d+X]" % m, 2)
    op(base + 0x17, "%s A, [d]+Y" % m, 2)
    op(base + 0x08, "%s A, #i" % m, 2)
    op(base + 0x18, "%s d, #i" % m, 3)
    op(base + 0x09, "%s d, d" % m, 3)
    op(base + 0x19, "%s (X), (Y)" % m, 1)
op(0xC4, "MOV d, A", 2); op(0xD4, "MOV d+X, A", 2); op(0xE4, "MOV A, d", 2); op(0xF4, "MOV A, d+X", 2)
op(0xC5, "MOV !a, A", 3); op(0xD5, "MOV !a+X, A", 3); op(0xE5, "MOV A, !a", 3); op(0xF5, "MOV A, !a+X", 3)
op(0xC6, "MOV (X), A", 1); op(0xD6, "MOV !a+Y, A", 3); op(0xE6, "MOV A, (X)", 1); op(0xF6, "MOV A, !a+Y", 3)
op(0xC7, "MOV [d+X], A", 2); op(0xD7, "MOV [d]+Y, A", 2); op(0xE7, "MOV A, [d+X]", 2); op(0xF7, "MOV A, [d]+Y", 2)
op(0xC8, "CMP X, #i", 2); op(0xD8, "MOV d, X", 2); op(0xE8, "MOV A, #i", 2); op(0xF8, "MOV X, d", 2)
op(0xC9, "MOV !a, X", 3); op(0xD9, "MOV d+Y, X", 2); op(0xE9, "MOV X, !a", 3); op(0xF9, "MOV X, d+Y", 2)
# column A: bit ops and word ops
op(0x0A, "OR1 C, m.b", 3); op(0x1A, "DECW d", 2); op(0x2A, "OR1 C, /m.b", 3); op(0x3A, "INCW d", 2)
op(0x4A, "AND1 C, m.b", 3); op(0x5A, "CMPW YA, d", 2); op(0x6A, "AND1 C, /m.b", 3); op(0x7A, "ADDW YA, d", 2)
op(0x8A, "EOR1 C, m.b", 3); op(0x9A, "SUBW YA, d", 2); op(0xAA, "MOV1 C, m.b", 3); op(0xBA, "MOVW YA, d", 2)
op(0xCA, "MOV1 m.b, C", 3); op(0xDA, "MOVW d, YA", 2); op(0xEA, "NOT1 m.b", 3); op(0xFA, "MOV d, d", 3)
# column B: shifts and INC/DEC on d, MOVs with Y
for k, m in enumerate(["ASL", "ROL", "LSR", "ROR", "DEC", "INC"]):
    op(k * 0x20 + 0x0B, "%s d" % m, 2)
    op(k * 0x20 + 0x1B, "%s d+X" % m, 2)
op(0xCB, "MOV d, Y", 2); op(0xDB, "MOV d+X, Y", 2); op(0xEB, "MOV Y, d", 2); op(0xFB, "MOV Y, d+X", 2)
# column C
for k, m in enumerate(["ASL", "ROL", "LSR", "ROR", "DEC", "INC"]):
    op(k * 0x20 + 0x0C, "%s !a" % m, 3)
    op(k * 0x20 + 0x1C, "%s A" % m, 1)
op(0xCC, "MOV !a, Y", 3); op(0xDC, "DEC Y", 1); op(0xEC, "MOV Y, !a", 3); op(0xFC, "INC Y", 1)
# column D
op(0x0D, "PUSH PSW", 1); op(0x1D, "DEC X", 1); op(0x2D, "PUSH A", 1); op(0x3D, "INC X", 1)
op(0x4D, "PUSH X", 1); op(0x5D, "MOV X, A", 1); op(0x6D, "PUSH Y", 1); op(0x7D, "MOV A, X", 1)
op(0x8D, "MOV Y, #i", 2); op(0x9D, "MOV X, SP", 1); op(0xAD, "CMP Y, #i", 2); op(0xBD, "MOV SP, X", 1)
op(0xCD, "MOV X, #i", 2); op(0xDD, "MOV A, Y", 1); op(0xED, "NOTC", 1); op(0xFD, "MOV Y, A", 1)
# column E
op(0x0E, "TSET1 !a", 3); op(0x1E, "CMP X, !a", 3); op(0x2E, "CBNE d, r", 3, "cbr"); op(0x3E, "CMP X, d", 2)
op(0x4E, "TCLR1 !a", 3); op(0x5E, "CMP Y, !a", 3); op(0x6E, "DBNZ d, r", 3, "cbr"); op(0x7E, "CMP Y, d", 2)
op(0x8E, "POP PSW", 1); op(0x9E, "DIV YA, X", 1); op(0xAE, "POP A", 1); op(0xBE, "DAS A", 1)
op(0xCE, "POP X", 1); op(0xDE, "CBNE d+X, r", 3, "cbr"); op(0xEE, "POP Y", 1); op(0xFE, "DBNZ Y, r", 2, "cbr")
# column F
op(0x0F, "BRK", 1, "stop"); op(0x1F, "JMP [!a+X]", 3, "jmpx"); op(0x2F, "BRA r", 2, "bra"); op(0x3F, "CALL !a", 3, "call")
op(0x4F, "PCALL $FFi", 2, "pcall"); op(0x5F, "JMP !a", 3, "jmp"); op(0x6F, "RET", 1, "ret"); op(0x7F, "RETI", 1, "ret")
op(0x8F, "MOV d, #i", 3); op(0x9F, "XCN A", 1); op(0xAF, "MOV (X)+, A", 1); op(0xBF, "MOV A, (X)+", 1)
op(0xCF, "MUL YA", 1); op(0xDF, "DAA A", 1); op(0xEF, "SLEEP", 1, "stop"); op(0xFF, "STOP", 1, "stop")

assert len(OPS) == 256, len(OPS)

# Cycles (SPC700 clocks at 1.024 MHz) per opcode, from the documented instruction timings; rows are the high nibble.
# A conditional branch (bcc) or a compare/decrement/bit-test branch (cbr) that is taken costs BRANCH_TAKEN more.
_CYC = """
2 8 4 5 3 4 3 6 2 6 5 4 5 4 6 8
2 8 4 5 4 5 5 6 5 5 6 5 2 2 4 6
2 8 4 5 3 4 3 6 2 6 5 4 5 4 5 4
2 8 4 5 4 5 5 6 5 5 6 5 2 2 3 8
2 8 4 5 3 4 3 6 2 6 4 4 5 4 6 6
2 8 4 5 4 5 5 6 5 5 4 5 2 2 4 3
2 8 4 5 3 4 3 6 2 6 4 4 5 4 5 5
2 8 4 5 4 5 5 6 5 5 5 5 2 2 3 6
2 8 4 5 3 4 3 6 2 6 5 4 5 2 4 5
2 8 4 5 4 5 5 6 5 5 5 5 2 2 12 5
3 8 4 5 3 4 3 6 2 6 4 4 5 2 4 4
2 8 4 5 4 5 5 6 5 5 5 5 2 2 3 4
3 8 4 5 4 5 4 7 2 5 6 4 5 2 4 9
2 8 4 5 5 6 6 7 4 5 5 5 2 2 6 3
2 8 4 5 3 4 3 6 2 4 5 3 4 3 4 3
2 8 4 5 4 5 5 6 3 4 5 4 2 2 4 3
"""
CYCLES = [int(v) for v in _CYC.split()]
assert len(CYCLES) == 256
BRANCH_TAKEN = 2


def rel_target(pc, length, mem):
    """The target of the relative branch in the instruction at pc (its last byte), wrapping at 64 KB."""
    r = mem[(pc + length - 1) & 0xFFFF]
    if r >= 0x80:
        r -= 0x100
    return (pc + length + r) & 0xFFFF


def word(mem, a):
    return mem[a & 0xFFFF] | (mem[(a + 1) & 0xFFFF] << 8)
