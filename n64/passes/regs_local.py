"""regs_local.py <gen_dir>: the native recipe's generated functions keep the 65816 registers in C locals (in place).

Every generated function reads and writes A, X, Y, S, D, DB, the flag mirrors N, Z, C, V and the width mirrors M, X
through the CpuState (and keeps P's N/Z/C/V bits beside the mirrors on every flag change). A store to WRAM is a store
through a byte pointer, so the compiler must assume it may have changed any of them and reloads them after it; the flag
updates are calls. This pass gives each function the locals nlA nlX nlY nlS nlD nlDB nlN nlZ nlC nlV nlM nlXF
(native_gen_prelude.h), and writes them back (NL_OUT) wherever code outside the function can see the CpuState:

  - before every call that is not a memory access or a no-op hook (a compiled function, a runtime helper, a STOP),
    and reads them again (NL_IN) after it returns;
  - before every return;
  - around a read of $2137 (SLHV), whose beam model can end the frame and run the interrupts inside the access
    (native_read8_synced; sf_sched.c stops if a frame ends from any other read);
  - P: PHP pushes NL_P (I/D/X/M from the CpuState, N/V/Z/C from the locals); PLP/RTI (cpu_p_to_mirrors) read the flags
    and widths back (NL_FLAGS_IN); cpu_mirrors_to_p gets the flags first (NL_FLAGS_OUT); a P-bit update that only
    mirrored the N/Z/C/V assignment before it is dropped (NL_OUT composes P); a REP/SEP block becomes the locals'
    changes plus native_rep/sep for the I/D/X/M bits (native_abi.c, the same effect on those bits), then the index
    high bytes cleared when x=1, as cpu_p_to_mirrors did.
  - D, DB and the width mirrors M, X are written through (nlD = ...; cpu->D = nlD), so NL_OUT does not store them.

Widths: nlM / nlXF start as the function's own variant (native_gen_prologue checks the M/X it is entered with: the
prologue's pc24 carries the variant, bit 31 set, M in bit 25, X in bit 24), take REP/SEP's constants, and are read
again after every call and PLP/RTI. Every register write keeps its run-time width test (cpu_write_a_m and friends: M
or X decides), now on the locals: the compiler folds the test wherever it can prove the width, and the result is the
old code's in every case (the generator's own width belief after a call is not always the run-time one).

Call sites: an M/X switch with ONE compiled case and a fallback default (which stops the game in the native runtime)
becomes a direct call when the callee's prologue is native_gen_prologue (it stops on any other M/X, as the default
did). Other call switches switch on nlM/nlXF with one write-back before and one read after. A call's return address
is pushed by native_push2/3. The prologue's three outputs live in one NativeFrame (native_gen_prologue_f,
native_gen_ret_f). ADC/SBC's decimal branch, checked against the generator's template, is a call (native_*_dec). A void
alias's leak report is native_alias_leak. All in native_abi.c, each the same statements in the same order.

The pass refuses (exit 1, nothing written) on any line it does not know how to keep exact. Run after shrink_gen.py.
Idempotent: a function already holding NL_DECL is left as it is.
"""
import re
import sys
from collections import Counter
from pathlib import Path

FIELDS = {'A': 'nlA', 'X': 'nlX', 'Y': 'nlY', 'S': 'nlS', 'D': 'nlD', 'DB': 'nlDB',
          '_flag_N': 'nlN', '_flag_Z': 'nlZ', '_flag_C': 'nlC', '_flag_V': 'nlV', 'm_flag': 'nlM', 'x_flag': 'nlXF'}
FIELD_RX = re.compile(r'cpu->(A|X|Y|S|DB|D|_flag_N|_flag_Z|_flag_C|_flag_V|m_flag|x_flag)\b')
THROUGH_RX = re.compile(r'cpu->(DB|D|m_flag|x_flag) = ([^;=][^;]*);')
USES_RX = re.compile(r'cpu->(A|X|Y|S|DB|D|_flag_N|_flag_Z|_flag_C|_flag_V|m_flag|x_flag)\b|native_nz(8|16)\(|'
                     r'cpu_write_[axy]_[mx]\(|cpu_read_[axy]16\(|cpu_mirrors_to_p\(|cpu_p_to_mirrors\(')

# calls that neither read nor write the registers kept in locals
PURE = set('''cpu_read8 cpu_read16 cpu_write8 cpu_write16 WatchdogCheck RecompStackPop RecompStackPopYield
interp_bridge_lle_unwind_pending interp_bridge_lle_master_deadline_reached interp_bridge_in_lle_scheduler fprintf abort
cpu_tailcall_inherit_return_context cpu_take_tailcall_return_context NL_NZ8 NL_NZ16 NL_WAM NL_WXX NL_WYX NL_DEC
native_rep native_sep native_flags_out cpu_mirrors_to_p cpu_p_to_mirrors native_push2 native_push3'''.split())
NOT_CALLS = {'if', 'switch', 'while', 'for', 'return', 'case', 'sizeof', 'uint8', 'uint16', 'uint32', 'int', 'int8',
             'int16', 'int32', 'RecompReturn', 'void'}

FN_DEF = re.compile(r'^RecompReturn ([A-Za-z0-9_]+)\(CpuState \*cpu\) \{$')
PRO_CALL = re.compile(r'native_gen_prologue\(cpu, "([A-Za-z0-9_]+)", (0x[0-9A-Fa-f]+)(u?),')
VARIANT = re.compile(r'_M([01])X([01])$')
PRO_END = ('(void)_entry_s; (void)_hrv; (void)_host_return_pc24;', '(void)_nf;  /* prologue end */',
           'if (g_recomp_stack_top >= 1) g_cpu_entry_s[g_recomp_stack_top - 1] = _entry_s;')


class Refuse(Exception):
    pass


def mask(s):
    """the line with comments and string literals blanked (same length), for scanning code only"""
    out = list(s)
    i, n = 0, len(s)
    while i < n:
        if s.startswith('/*', i):
            j = s.find('*/', i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                out[k] = ' '
            i = j
        elif s[i] == '"':
            j = i + 1
            while j < n and s[j] != '"':
                j += 2 if s[j] == '\\' else 1
            for k in range(i, min(j + 1, n)):
                out[k] = ' '
            i = j + 1
        else:
            i += 1
    return ''.join(out)


def stmt_bounds(code, p):
    """start and end (after the ';') of the statement holding the call at p"""
    depth = 0
    i = p - 1
    while i >= 0:
        c = code[i]
        if c == ')':
            depth += 1
        elif c == '(':
            depth -= 1
            if depth < 0:
                raise Refuse('call inside an expression')
        elif depth == 0 and c in ';{}':
            break
        elif depth == 0 and c == ':' and re.search(r'(\bcase\s+\w+|\bdefault)\s*$', code[:i]):
            break
        i -= 1
    s = i + 1
    depth = 0
    j = p
    while j < len(code):
        c = code[j]
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
        elif c == ';' and depth == 0:
            break
        j += 1
    if j >= len(code):
        raise Refuse('statement does not end on its line')
    return s, j + 1


def sync_calls(code):
    res = []
    for m in re.finditer(r'\b([A-Za-z_][A-Za-z0-9_]*)\s*\(', code):
        n = m.group(1)
        if n in PURE or n in NOT_CALLS or n.startswith('cpu_trace') or n.startswith('NL_'):
            continue
        if re.search(r'\bextern\s+RecompReturn\s+$', code[:m.start()]):
            continue
        res.append(m)
    return res


def wrap_sync(line):
    code = mask(line)
    calls = sync_calls(code)
    if not calls:
        return line
    spans = []
    for m in calls:
        s, e = stmt_bounds(code, m.start())
        if spans and spans[-1][0] == s:
            raise Refuse('two calls in one statement')
        spans.append((s, e))
    for s, e in reversed(spans):
        st = line[s:e].strip()
        if re.match(r'return\b', st):
            new = ' { NL_OUT; ' + st + ' }'
        else:
            new = ' NL_OUT; ' + st + ' NL_IN;'
        line = line[:s] + new + line[e:]
    return line


def subst(ln):
    """register fields -> locals; D, DB, M, X written through"""
    ln = THROUGH_RX.sub(lambda m: '%s = %s; CPU_MEM_%s = %s;' % (FIELDS[m.group(1)], m.group(2), m.group(1),
                                                                FIELDS[m.group(1)]), ln)
    ln = FIELD_RX.sub(lambda m: FIELDS[m.group(1)], ln)
    return re.sub(r'CPU_MEM_(DB|D|m_flag|x_flag)\b', r'cpu->\1', ln)


REP_SEP = [re.compile(r'^\s*\{$'), re.compile(r'^\s*uint8 _old_p = cpu->P;$'), re.compile(r'^\s*cpu_mirrors_to_p\(cpu\);$'),
           re.compile(r'^\s*cpu->P = \(uint8\)\(cpu->P (& ~|\| )(0x[0-9a-fA-F]+)\);$'),
           re.compile(r'^\s*cpu_p_to_mirrors\(cpu\);$'), re.compile(r'^\s*cpu_trace_px_record\(.*\);$'), re.compile(r'^\s*\}$')]
LO = {0x01: 'nlC', 0x02: 'nlZ', 0x40: 'nlV', 0x80: 'nlN'}


def rep_sep(op, k, indent):
    sep = op.startswith('|')
    v = 1 if sep else 0
    parts = ['%s = %d;' % (name, v) for bit, name in LO.items() if k & bit]
    hi = k & 0x3C
    if hi:
        parts.append('native_%s(cpu, 0x%02X);' % ('sep' if sep else 'rep', hi))
    if k & 0x20:
        parts.append('nlM = %d;' % v)
    if k & 0x10:
        parts.append('nlXF = %d;' % v)
    parts.append('if (nlXF) { nlX &= 0xFFu; nlY &= 0xFFu; }')
    return indent + '{ ' + ' '.join(parts) + ' }  /* %s #$%02X */' % ('SEP' if sep else 'REP', k)


def bal(s, k):
    """index after the balanced (...) group starting at s[k] == '('"""
    d = 0
    for j in range(k, len(s)):
        if s[j] == '(':
            d += 1
        elif s[j] == ')':
            d -= 1
            if d == 0:
                return j + 1
    return -1


def dec_template(L, R, out_v, width, is_sub):
    """codegen.py _emit_addsub's decimal branch, the same strings"""
    if not is_sub:
        if width == 1:
            return [f"int _bcd = ({L} & 0xf) + ({R} & 0xf) + cpu->_flag_C;",
                    "if (_bcd > 0x9) _bcd = ((_bcd + 0x6) & 0xf) + 0x10;",
                    f"_bcd = ({L} & 0xf0) + ({R} & 0xf0) + _bcd;",
                    f"cpu->_flag_V = (({L} & 0x80) == ({R} & 0x80)) && (({R} & 0x80) != (_bcd & 0x80)) ? 1 : 0;",
                    "if (_bcd > 0x9f) _bcd += 0x60;",
                    "cpu->_flag_C = (_bcd > 0xff) ? 1 : 0;",
                    f"{out_v} = (uint8)(_bcd & 0xff);"]
        return [f"int _bcd = ({L} & 0xf) + ({R} & 0xf) + cpu->_flag_C;",
                "if (_bcd > 0x9) _bcd = ((_bcd + 0x6) & 0xf) + 0x10;",
                f"_bcd = ({L} & 0xf0) + ({R} & 0xf0) + _bcd;",
                "if (_bcd > 0x9f) _bcd = ((_bcd + 0x60) & 0xff) + 0x100;",
                f"_bcd = ({L} & 0xf00) + ({R} & 0xf00) + _bcd;",
                "if (_bcd > 0x9ff) _bcd = ((_bcd + 0x600) & 0xfff) + 0x1000;",
                f"_bcd = ({L} & 0xf000) + ({R} & 0xf000) + _bcd;",
                f"cpu->_flag_V = (({L} & 0x8000) == ({R} & 0x8000)) && (({R} & 0x8000) != (_bcd & 0x8000)) ? 1 : 0;",
                "if (_bcd > 0x9fff) _bcd += 0x6000;",
                "cpu->_flag_C = (_bcd > 0xffff) ? 1 : 0;",
                f"{out_v} = (uint16)_bcd;"]
    if width == 1:
        return [f"int _bcv = ({R} ^ 0xff) & 0xff;",
                f"int _bcd = ({L} & 0xf) + (_bcv & 0xf) + cpu->_flag_C;",
                "if (_bcd < 0x10) _bcd = (_bcd - 0x6) & ((_bcd - 0x6 < 0) ? 0xf : 0x1f);",
                f"_bcd = ({L} & 0xf0) + (_bcv & 0xf0) + _bcd;",
                f"cpu->_flag_V = (({L} & 0x80) == (_bcv & 0x80)) && ((_bcv & 0x80) != (_bcd & 0x80)) ? 1 : 0;",
                "if (_bcd < 0x100) _bcd -= 0x60;",
                "cpu->_flag_C = (_bcd > 0xff) ? 1 : 0;",
                f"{out_v} = (uint8)(_bcd & 0xff);"]
    return [f"int _bcv = ({R} ^ 0xffff) & 0xffff;",
            f"int _bcd = ({L} & 0xf) + (_bcv & 0xf) + cpu->_flag_C;",
            "if (_bcd < 0x10) _bcd = (_bcd - 0x6) & ((_bcd - 0x6 < 0) ? 0xf : 0x1f);",
            f"_bcd = ({L} & 0xf0) + (_bcv & 0xf0) + _bcd;",
            "if (_bcd < 0x100) _bcd = (_bcd - 0x60) & ((_bcd - 0x60 < 0) ? 0xff : 0x1ff);",
            f"_bcd = ({L} & 0xf00) + (_bcv & 0xf00) + _bcd;",
            "if (_bcd < 0x1000) _bcd = (_bcd - 0x600) & ((_bcd - 0x600 < 0) ? 0xfff : 0x1fff);",
            f"_bcd = ({L} & 0xf000) + (_bcv & 0xf000) + _bcd;",
            f"cpu->_flag_V = (({L} & 0x8000) == (_bcv & 0x8000)) && ((_bcv & 0x8000) != (_bcd & 0x8000)) ? 1 : 0;",
            "if (_bcd < 0x10000) _bcd -= 0x6000;",
            "cpu->_flag_C = (_bcd > 0xffff) ? 1 : 0;",
            f"{out_v} = (uint16)_bcd;"]


def dec_block(blk):
    """the decimal branch's lines (stripped) -> the NL_DEC statement, or None if they are not the template"""
    if not blk:
        return None
    is_sub = blk[0].startswith('int _bcv = ')
    m = re.match(r'^(\w+) = \((uint8|uint16)\)', blk[-1])
    if not m:
        return None
    out_v, width = m.group(1), (1 if m.group(2) == 'uint8' else 2)
    first = blk[1] if is_sub else blk[0]
    k = first.find('(')
    e = bal(first, k)
    if k < 0 or e < 0 or not first[k + 1:e - 1].endswith(' & 0xf'):
        return None
    L = first[k + 1:e - 1][:-len(' & 0xf')]
    if is_sub:
        k2 = blk[0].find('(')
        e2 = bal(blk[0], k2)
        mid = blk[0][k2 + 1:e2 - 1]
        suf = ' ^ 0xff' if width == 1 else ' ^ 0xffff'
        if not mid.endswith(suf):
            return None
        R = mid[:-len(suf)]
    else:
        k2 = first.find('(', e)
        e2 = bal(first, k2)
        mid = first[k2 + 1:e2 - 1]
        if not mid.endswith(' & 0xf'):
            return None
        R = mid[:-len(' & 0xf')]
    if dec_template(L, R, out_v, width, is_sub) != blk:
        return None
    fn = 'native_%s%d_dec' % ('sbc' if is_sub else 'adc', 8 * width)
    return 'NL_DEC(%s, %s, %s, %s, %s);' % (fn, out_v, 'uint8' if width == 1 else 'uint16', L, R)


DEAD_HEAD = re.compile(r'^\s*if \((interp_bridge_lle_master_deadline_reached\(cpu\)|interp_bridge_in_lle_scheduler\(\))\) \{$')
NZ_P = re.compile(r'cpu->P = \(uint8\)\(\(cpu->P & ~0x82\) \| \(cpu->_flag_Z \? 0x02 : 0\) \| \(cpu->_flag_N \? 0x80 : 0\)\);')
P_BIT = re.compile(r'cpu->P = \(uint8\)\(cpu->P (& ~|\| )(0x[0-9a-fA-F]+)\);')
SWITCH = re.compile(r'^\s*switch \(\(\(cpu->m_flag & 1\) << 1\) \| \(cpu->x_flag & 1\)\) \{$')
CASE = re.compile(r'^\s*case ([0-3]): ((?:cpu_tailcall_inherit_return_context\(_(?:nf\.)?entry_s, _(?:nf\.)?hrv\); )?)'
                  r'_r = ([A-Za-z0-9_]+)\(cpu\); break;$')
DEFAULT = re.compile(r'^\s*default: _r = interp_tier_[a-z_]+\(.*\); break;')
WRITE = re.compile(r'cpu_write_([axy])_([mx])\(cpu, \(uint16\)\(([A-Za-z_][A-Za-z0-9_]*)\)\);')
NLR = [re.compile(r'^\s*if \(_r != RECOMP_RETURN_NORMAL\) \{$'),
       re.compile(r'^\s*cpu_trace_event\(cpu, 0, CPU_TR_NLR_PROPAGATE, \(uint8\)_r, 0\);$'),
       re.compile(r'^\s*cpu_trace_mark_nlr_exit\(BD_EXIT_KIND_SKIP_PROPAGATION\);$'),
       re.compile(r'^\s*RecompStackPop\(\);$'), re.compile(r'^\s*return \(RecompReturn\)\(\(int\)_r - 1\);$'),
       re.compile(r'^\s*\}$')]
TAIL = re.compile(r'cpu->host_return_valid = _nf\.hrv; cpu_tailcall_inherit_return_context\(_nf\.entry_s, _nf\.hrv\); '
                  r'RecompReturn _tc = ([A-Za-z0-9_]+)\(cpu\); RecompStackPop\(\); return _tc;')
PUSH_PB = re.compile(r'^\s*cpu_write8\(cpu, 0x00, cpu->S, cpu->PB\); cpu->S = \(uint16\)\(cpu->S - 1\);$')
PUSH_K = re.compile(r'^\s*cpu_write8\(cpu, 0x00, cpu->S, (0x[0-9a-f]{1,2})\); cpu->S = \(uint16\)\(cpu->S - 1\);$')


def body_rewrite(name, lines, checked, stats):
    """lines: the function's body lines (after the prologue). Returns the new lines."""
    out = []
    i = 0
    n = len(lines)
    while i < n:
        ln = lines[i]
        ind = re.match(r'^\s*', ln).group(0)
        # the dead scheduler blocks (constants in the native prelude)
        if DEAD_HEAD.match(ln) and i + 3 < n and 'RecompStackPopYield();' in lines[i + 1] and \
                'interp_bridge_lle_yield_unwind' in lines[i + 2] and lines[i + 3].strip() == '}':
            i += 4
            stats['dead'] += 1
            continue
        # REP / SEP
        if i + 6 < n and all(REP_SEP[k].match(lines[i + k]) for k in range(7)):
            m = REP_SEP[3].match(lines[i + 3])
            out.append(rep_sep(m.group(1), int(m.group(2), 16), ind))
            i += 7
            stats['repsep'] += 1
            continue
        # ADC/SBC's decimal branch: the generator's template, checked, as a call
        if re.match(r'^\s*if \(cpu->_flag_D\) \{$', ln):
            j = i + 1
            blk = []
            while j < n and lines[j].strip() != '} else {':
                blk.append(lines[j].strip())
                j += 1
            rep = dec_block(blk)
            if rep is None or j >= n:
                raise Refuse('decimal branch of an unknown shape')
            out.append(ln)
            out.append(ind + '  ' + subst(rep))
            out.append(lines[j])
            i = j + 1
            stats['dec'] += 1
            continue
        # a call's return address pushed byte by byte (JSL: PB, then the two bytes; JSR: the two bytes): one helper call,
        # the same writes in the same order (native_abi.c)
        if PUSH_PB.match(ln) and i + 2 < n and PUSH_K.match(lines[i + 1]) and PUSH_K.match(lines[i + 2]):
            hi, lo = int(PUSH_K.match(lines[i + 1]).group(1), 16), int(PUSH_K.match(lines[i + 2]).group(1), 16)
            out.append(ind + 'nlS = native_push3(cpu, nlS, ((uint32)cpu->PB << 16) | 0x%02X%02Xu);' % (hi, lo))
            i += 3
            stats['push'] += 1
            continue
        if PUSH_K.match(ln) and i + 1 < n and PUSH_K.match(lines[i + 1]):
            hi, lo = int(PUSH_K.match(ln).group(1), 16), int(PUSH_K.match(lines[i + 1]).group(1), 16)
            out.append(ind + 'nlS = native_push2(cpu, nlS, 0x%02X%02Xu);' % (hi, lo))
            i += 2
            stats['push'] += 1
            continue
        # a call-site M/X switch
        if SWITCH.match(ln):
            j = i + 1
            arms = []
            while j < n and lines[j].strip() != '}':
                arms.append(lines[j])
                j += 1
            if j >= n:
                raise Refuse('switch without its end')
            cases = [CASE.match(a) for a in arms]
            dflt = [a for a in arms if DEFAULT.match(a)]
            # one compiled case and the stopping default: a direct call (the callee's prologue checks M/X)
            if len(arms) == 2 and cases[0] and len(dflt) == 1 and cases[0].group(3) in checked:
                cm = cases[0]
                vm = VARIANT.search(cm.group(3))
                if vm and int(cm.group(1)) == (int(vm.group(1)) << 1 | int(vm.group(2))):
                    out.append(wrap_sync(ind + '%s_r = %s(cpu);' % (cm.group(2), cm.group(3))))
                    i = j + 1
                    stats['direct'] += 1
                    continue
            if all(CASE.match(a) or DEFAULT.match(a) for a in arms):
                # every arm a call (or the stop): one write-back before the switch, one read after it
                out.append(ind + 'NL_OUT;')
                out.append(subst(ln))
                out.extend(arms)
                out.append(lines[j])
                out.append(ind + 'NL_IN;')
                i = j + 1
                stats['switch_hoisted'] += 1
                continue
            out.append(subst(ln))
            for a in arms:
                if DEFAULT.match(a):
                    # the stopping default: registers written back for the stop's report; no NL_IN (it does not return)
                    a = re.sub(r'(default: )', r'\1NL_OUT; ', a, count=1)
                else:
                    a = wrap_sync(a)
                out.append(subst(a))
            i = j
            stats['switch_kept'] += 1
            continue
        # a non-local return after a call: one shared exit per function (the trace hooks in the block are empty; the
        # CpuState holds the locals right after a call's NL_IN, so the exit needs no write-back)
        if i + 5 < n and all(NLR[k].match(lines[i + k]) for k in range(6)):
            out.append(ind + 'if (_r != RECOMP_RETURN_NORMAL) { _nlr = _r; goto L_nlr; }')
            i += 6
            stats['nlr'] += 1
            continue
        # single-line rewrites
        ln = TAIL.sub(lambda m: 'return native_tail(cpu, %s, &_nf);' % m.group(1), ln)
        ln = NZ_P.sub('', ln)

        # a P-bit update that only mirrors the flag assignment on the line before (SetFlag: `cpu->_flag_C = 0;` then
        # `cpu->P = (uint8)(cpu->P & ~0x01);`) goes (NL_OUT composes P); I and D stay in the CpuState
        def pbit(m):
            k = int(m.group(2), 16)
            if k & ~0xC3:
                if k & 0xC3:
                    raise Refuse('P update mixing N/Z/C/V with I/D/X/M outside a REP/SEP block')
                if k & 0x30:
                    raise Refuse('P update of M/X outside a REP/SEP block')
                return m.group(0)
            prev = lines[i - 1].strip() if i > 0 else ''
            pm = re.match(r'^cpu->_flag_([NZCV]) = ([01]);$', prev)
            bit = {'C': 0x01, 'Z': 0x02, 'V': 0x40, 'N': 0x80}.get(pm.group(1)) if pm else None
            if bit != k or (m.group(1) == '| ') != (pm.group(2) == '1'):
                raise Refuse('N/Z/C/V P update not paired with its flag assignment')
            stats['pbit'] += 1
            return ''
        ln = P_BIT.sub(pbit, ln)
        ln = ln.replace('cpu_write8(cpu, 0x00, cpu->S, (uint8)(cpu->P));', 'cpu_write8(cpu, 0x00, cpu->S, NL_P);')
        ln = ln.replace('cpu_mirrors_to_p(cpu);', 'NL_FLAGS_OUT; cpu_mirrors_to_p(cpu);')
        ln = ln.replace('cpu_p_to_mirrors(cpu);', 'cpu_p_to_mirrors(cpu); NL_FLAGS_IN;')
        ln = re.sub(r'native_nz8\(cpu, ', 'NL_NZ8(', ln)
        ln = re.sub(r'native_nz16\(cpu, ', 'NL_NZ16(', ln)

        def wr(m):
            stats['wreg'] += 1
            return 'NL_W%s%s(%s);' % (m.group(1).upper(), 'M' if m.group(1) == 'a' else 'X', m.group(3))
        ln = WRITE.sub(wr, ln)
        if re.search(r'cpu_write_[axy]_[mx]\(', ln):
            raise Refuse('register write of an untyped expression')
        ln = ln.replace('cpu_read_a16(cpu)', 'cpu->A').replace('cpu_read_x16(cpu)', 'cpu->X').replace('cpu_read_y16(cpu)', 'cpu->Y')
        # $2137
        if re.search(r'\b0x2137\b', mask(ln)):
            m = re.search(r'cpu_read8\(cpu, ([^,]+), \(uint16\)\(0x2137\)\)', ln)
            if not m:
                raise Refuse('$2137 access of an unknown shape')
            ln = ln.replace(m.group(0), 'native_read8_synced(cpu, %s, 0x2137)' % m.group(1))
            stats['beam'] += 1
        # returns that are not right after a call's NL_IN
        code = mask(ln)
        if re.search(r'\breturn\b', code) and not sync_calls(code):
            rets = list(re.finditer(r'\breturn\b[^;]*;', code))
            if len(rets) != 1 or len(re.findall(r'\breturn\b', code)) != 1:
                raise Refuse('return statement of an unknown shape')
            rm = rets[0]
            # right after a call's NL_IN (tail call, non-local return): the CpuState already holds the locals
            if not re.match(r'return (_tc|\(RecompReturn\)\(\(int\)_r - 1\));', rm.group(0)):
                ln = ln[:rm.start()] + '{ NL_OUT; ' + ln[rm.start():rm.end()] + ' }' + ln[rm.end():]
                stats['ret'] += 1
        ln = subst(wrap_sync(ln))
        out.append(ln)
        i += 1
    # what must not be left
    for ln in out:
        c = mask(ln)
        c2 = re.sub(r'cpu->(DB|D|m_flag|x_flag) = (nlDB|nlD|nlM|nlXF);', '', c)
        if FIELD_RX.search(c2):
            raise Refuse('register field left: ' + ln.strip())
        if re.search(r'cpu->P\b', c):
            ok = (re.search(r'uint8 _old_p = cpu->P;', c) or 'cpu_trace' in c or P_BIT.search(c) or
                  re.search(r'cpu->P = cpu_read8\(', c) or 'NL_P' in c)
            if not ok:
                raise Refuse('P use of an unknown shape: ' + ln.strip())
    return out


def frame_struct(fn, stats):
    """the prologue's three outputs in one NativeFrame (native_gen_prologue_f / native_gen_ret_f)"""
    for k, fl in enumerate(fn[:8]):
        if fl.strip() == 'uint16 _entry_s; uint8 _hrv; uint32 _host_return_pc24;' and k + 2 < len(fn) and \
                fn[k + 1].strip().startswith('native_gen_prologue(cpu, ') and \
                fn[k + 1].strip().endswith(', &_entry_s, &_hrv, &_host_return_pc24);') and \
                fn[k + 2].strip() == '(void)_entry_s; (void)_hrv; (void)_host_return_pc24;':
            fn[k] = '  NativeFrame _nf;'
            fn[k + 1] = fn[k + 1].replace('native_gen_prologue(cpu, ', 'native_gen_prologue_f(cpu, ').replace(
                ', &_entry_s, &_hrv, &_host_return_pc24);', ', &_nf);')
            fn[k + 2] = '  (void)_nf;  /* prologue end */'
            for q in range(k + 3, len(fn)):
                t = fn[q]
                t = re.sub(r'\b_entry_s\b', '_nf.entry_s', t)
                t = re.sub(r'\b_hrv\b', '_nf.hrv', t)
                t = re.sub(r'\b_host_return_pc24\b', '_nf.host_ret', t)
                t = re.sub(r'native_gen_ret\(cpu, (0x[0-9a-f]+u), _nf\.entry_s, _nf\.hrv, _nf\.host_ret, ([23])\)',
                           lambda m: 'native_gen_ret_f(cpu, %s | (%su << 24), &_nf)' % (m.group(1), m.group(2)), t)
                if 'native_gen_ret(' in t:
                    raise Refuse('native_gen_ret of an unknown shape: ' + t.strip())
                fn[q] = t
            stats['frame'] += 1
            return


ALIAS_LEAK = [re.compile(r'^  if \(_r != RECOMP_RETURN_NORMAL\) \{$'), re.compile(r'^    fprintf\(stderr,$'),
              re.compile(r'^      "\[recomp\] non-local-return SKIP_%d leaked past void alias %s\\n",$'),
              re.compile(r'^      \(int\)_r, ("[A-Za-z0-9_]+")\);$'), re.compile(r'^    abort\(\);$'), re.compile(r'^  \}$')]


def process(text, checked, stats, fname):
    lines = text.split('\n')
    out = []
    i = 0
    n = len(lines)
    while i < n:
        ln = lines[i]
        # a void alias's leak report (outside the compiled functions): native_alias_leak, the same fprintf and abort
        if i + 5 < n and all(ALIAS_LEAK[k].match(lines[i + k]) for k in range(6)):
            out.append('  if (_r != RECOMP_RETURN_NORMAL) native_alias_leak((int)_r, %s);'
                       % ALIAS_LEAK[3].match(lines[i + 3]).group(1))
            i += 6
            stats['alias'] += 1
            continue
        m = FN_DEF.match(ln)
        if not m:
            out.append(ln)
            i += 1
            continue
        name = m.group(1)
        j = i + 1
        while j < n and lines[j] != '}':
            j += 1
        fn = lines[i + 1:j]
        if any('NL_DECL' in fl for fl in fn):
            out.append(ln)
            out.extend(fn)
            i = j
            stats['done_before'] += 1
            continue
        # the prologue's pc24 carries the variant's M/X (native_gen_prologue checks it)
        vm = VARIANT.search(name)
        has_check = False
        for k, fl in enumerate(fn[:8]):
            pm = PRO_CALL.search(fl)
            if pm and vm:
                pc = int(pm.group(2), 16)
                if pc < 0x1000000:
                    pc |= 0x80000000 | (int(vm.group(1)) << 25) | (int(vm.group(2)) << 24)
                    fn[k] = fl.replace(pm.group(0), 'native_gen_prologue(cpu, "%s", 0x%08Xu,' % (pm.group(1), pc))
                    stats['mxcheck'] += 1
                has_check = True
                break
        try:
            frame_struct(fn, stats)
        except Refuse as e:
            raise Refuse('%s: %s: %s' % (fname, name, e))
        end = None
        for k, fl in enumerate(fn[:40]):
            if fl.strip() in PRO_END:
                end = k
                break
        body = fn[end + 1:] if end is not None else fn
        if not any(USES_RX.search(mask(fl)) for fl in body):
            out.append(ln)
            out.extend(fn)
            i = j
            stats['untouched'] += 1
            continue
        if end is None:
            raise Refuse('%s: %s uses registers but has no known prologue end' % (fname, name))
        try:
            nb = body_rewrite(name, body, checked, stats)
        except Refuse as e:
            raise Refuse('%s: %s: %s' % (fname, name, e))
        out.append(ln)
        out.extend(fn[:end + 1])
        # the widths: the variant's own where the prologue checked them, else the CpuState's
        if has_check:
            out.append('  NL_DECL; uint8 nlM = %s, nlXF = %s;' % (vm.group(1), vm.group(2)))
        else:
            out.append('  NL_DECL; uint8 nlM = cpu->m_flag, nlXF = cpu->x_flag;')
        uses_nlr = any('goto L_nlr;' in x for x in nb)
        if uses_nlr:
            out.append('  RecompReturn _nlr = RECOMP_RETURN_NORMAL;')
        out.extend(nb)
        if uses_nlr:
            out.append('  L_nlr:  /* a non-local return passing through: the call record popped, one level used */')
            out.append('    RecompStackPop();')
            out.append('    return (RecompReturn)((int)_nlr - 1);')
        i = j
        stats['functions'] += 1
    return '\n'.join(out)


def main():
    gen = Path(sys.argv[1])
    files = sorted(gen.glob('*.c'))
    checked = set()
    for f in files:
        for m in re.finditer(r'^RecompReturn ([A-Za-z0-9_]+)\(CpuState \*cpu\) \{\n(?:.*\n){0,6}?.*native_gen_prologue(?:_f)?\(cpu, "\1"',
                             f.read_text(encoding='utf-8'), re.M):
            checked.add(m.group(1))
    stats = Counter()
    new = {}
    try:
        for f in files:
            new[f] = process(f.read_text(encoding='utf-8'), checked, stats, f.name)
    except Refuse as e:
        print('regs_local: REFUSED, nothing written:', e)
        sys.exit(1)
    for f, t in new.items():
        f.write_text(t, encoding='utf-8')
    print('regs_local: %d functions with register locals (%d without register use, %d done before), %d prologues carry '
          'M/X, %d in a NativeFrame; call switches: %d direct calls, %d synced once around, %d per arm; %d return '
          'addresses by native_push2/3; %d REP/SEP blocks; %d register writes; %d returns written back; %d $2137 '
          'reads synced; %d decimal branches out of line; %d alias leak reports; %d dead scheduler blocks dropped; '
          '%d non-local returns to a shared exit'
          % (stats['functions'], stats['untouched'], stats['done_before'], stats['mxcheck'], stats['frame'],
             stats['direct'], stats['switch_hoisted'], stats['switch_kept'], stats['push'], stats['repsep'],
             stats['wreg'], stats['ret'], stats['beam'], stats['dec'], stats['alias'], stats['dead'], stats['nlr']))


if __name__ == '__main__':
    main()
