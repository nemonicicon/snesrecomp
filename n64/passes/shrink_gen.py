"""shrink_gen.py <gen_dir>: make the native recipe's generated C smaller without changing what it does (in place).

1. Every RTS/RTL block the generator writes (~60 lines, one template per kind: routes/gen_templates.py) becomes
   `{ return native_gen_ret(cpu, <site>, _entry_s, _hrv, _host_return_pc24, <2|3>); }` (native_abi.c: the same block,
   statement for statement). A block that does not match its kind's template exactly (constants aside) is left as it
   is and counted.
2. In a call site's switch on the live M/X, a `case` whose statement is the `default`'s, character for character (the
   interpreter-fallback arms: the same call with the same arguments), is dropped: it reaches the default anyway.
3. The N/Z update after a result (`_flag_Z = ...; _flag_N = ...; P = ...` on one expression) becomes
   native_nz8/16(cpu, value) (native_abi.c: the same three statements).
4. A function prologue of the main shape (routes/gen_prologues.py; PROLOGUE below, literally) becomes
   native_gen_prologue(...) (native_abi.c: the same statements in the same order; the prologue's master-clock deadline
   test is a constant false in the native recipe, native_gen_prelude.h).
Idempotent. Run after the generator (and strip_cycles.py). Prints what it changed.
"""
import re
import sys
from pathlib import Path

START = re.compile(r'\{ uint16 _ret_s = cpu->S;  /\* (RT[SL]) pop hardware return frame \*/')
END = re.compile(r'/\* RT[SL] dispatch \*/ \}')
SITE = re.compile(r'dbg_rts_trace\(cpu, (0x[0-9a-f]+u),')

PROLOGUE = """  extern const char *g_last_recomp_func;
  g_last_recomp_func = "@NAME@";
  RecompStackPush("@NAME@");
  cpu_dbg_funcname("@NAME@");
  cpu_trace_func_entry(cpu, @PC24@, "@NAME@");
  if (interp_bridge_lle_master_deadline_reached(cpu)) {
    RecompStackPopYield();
    return interp_bridge_lle_yield_unwind(cpu, (((uint32)cpu->PB << 16) | @PC16@));
  }
  RecompReturn _pending_skip = RECOMP_RETURN_NORMAL;
  (void)_pending_skip;  /* unused if no NLR site in this fn */
  uint16 _entry_s = cpu->S;
  uint8 _hrv = cpu->host_return_valid;
  if (cpu_take_tailcall_return_context(&_entry_s, &_hrv)) {
    cpu->host_return_valid = _hrv;
  }
  uint32 _host_return_pc24 = 0xFFFFFFFFu;
  if (_hrv == 2 || _hrv == 3) {
    uint8 _host_entry_bus = cpu->open_bus;
    uint16 _host_rpcl = cpu_read8(cpu, 0x00, (uint16)(_entry_s + 1u));
    uint16 _host_rpch = cpu_read8(cpu, 0x00, (uint16)(_entry_s + 2u));
    uint8 _host_rpb = (_hrv == 3) ? cpu_read8(cpu, 0x00, (uint16)(_entry_s + 3u)) : cpu->PB;
    _host_return_pc24 = ((uint32)_host_rpb << 16) |
        (uint16)((((_host_rpch << 8) | _host_rpcl) + 1u) & 0xFFFFu);
    cpu->open_bus = _host_entry_bus;
  }
  (void)_entry_s;  /* used by trampoline balance check */
  (void)_hrv;
  (void)_host_return_pc24;
  if (g_recomp_stack_top >= 1) g_cpu_entry_s[g_recomp_stack_top - 1] = _entry_s;
"""
_p = re.escape(PROLOGUE)
_p = _p.replace(re.escape('@NAME@'), '(?P<name>[A-Za-z0-9_]+)', 1).replace(re.escape('@NAME@'), '(?P=name)')
_p = _p.replace(re.escape('@PC24@'), '(?P<pc>0x[0-9A-F]+)').replace(re.escape('@PC16@'), '0x[0-9a-f]+u')
PRO = re.compile(_p)
PRO_NEW = ('  RecompReturn _pending_skip = RECOMP_RETURN_NORMAL;\n'
           '  (void)_pending_skip;  /* unused if no NLR site in this fn */\n'
           '  uint16 _entry_s; uint8 _hrv; uint32 _host_return_pc24;\n'
           '  native_gen_prologue(cpu, "%s", %s, &_entry_s, &_hrv, &_host_return_pc24);\n'
           '  (void)_entry_s; (void)_hrv; (void)_host_return_pc24;\n')

NZ = re.compile(r"cpu->_flag_Z = \(\(\((.+?) & 0x(FF|FFFF)\)\) == 0\) \? 1 : 0;\n\s*"
                r"cpu->_flag_N = \(\(\(\(\1 & 0x\2\)\) & 0x(?:80|8000)\) != 0\) \? 1 : 0;\n\s*"
                r"cpu->P = \(uint8\)\(\(cpu->P & ~0x82\) \| \(cpu->_flag_Z \? 0x02 : 0\) \| \(cpu->_flag_N \? 0x80 : 0\)\);")


def norm(blk):
    return re.sub(r'[ \t]+', ' ', re.sub(r'0x[0-9a-fA-F]+u?', 'K', blk))


gen = Path(sys.argv[1])
templates = {}
changed = kept = cases = nz = pro = 0
for f in sorted(gen.glob('*.c')):
    t = f.read_text(encoding='utf-8')
    # 1. return blocks
    out = []
    pos = 0
    for m in START.finditer(t):
        if m.start() < pos:
            continue
        e = END.search(t, m.end())
        blk = t[m.start():e.end()]
        kind = m.group(1)
        n = norm(blk)
        templates.setdefault(kind, n)
        site = SITE.search(blk)
        if n != templates[kind] or not site:
            kept += 1
            continue
        out.append(t[pos:m.start()])
        out.append('{ return native_gen_ret(cpu, %s, _entry_s, _hrv, _host_return_pc24, %d); }'
                   % (site.group(1), 2 if kind == 'RTS' else 3))
        pos = e.end()
        changed += 1
    out.append(t[pos:])
    t = ''.join(out)
    # 4. prologues
    t, n4 = PRO.subn(lambda m: PRO_NEW % (m.group('name'), m.group('pc')), t)
    pro += n4
    # 3. N/Z updates
    t, n3 = NZ.subn(lambda m: 'native_nz%s(cpu, (uint%s)(%s));'
                    % (('8', '8', m.group(1)) if m.group(2) == 'FF' else ('16', '16', m.group(1))), t)
    nz += n3
    # 2. fallback arms equal to the default
    lines = t.split('\n')
    res = []
    i = 0
    while i < len(lines):
        ln = lines[i]
        if ln.strip().startswith('switch (((cpu->m_flag & 1) << 1) | (cpu->x_flag & 1)) {'):
            j = i + 1
            while not lines[j].strip().startswith('}'):
                j += 1
            body = lines[i + 1:j]
            dflt = [b for b in body if b.strip().startswith('default:')]

            def stmt(b):
                return b.split(':', 1)[1].split('/*')[0].strip()
            if len(dflt) == 1:
                ds = stmt(dflt[0])
                keep = [b for b in body if b.strip().startswith('default:') or stmt(b) != ds]
                cases += len(body) - len(keep)
                body = keep
            res.append(ln)
            res.extend(body)
            i = j
            continue
        res.append(ln)
        i += 1
    f.write_text('\n'.join(res), encoding='utf-8')
print(f'shrink_gen: {changed} return blocks shared ({kept} left as written), {cases} fallback case arms folded into '
      f'default, {nz} N/Z updates to native_nz8/16, {pro} prologues to native_gen_prologue')
