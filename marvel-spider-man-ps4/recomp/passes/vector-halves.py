#!/usr/bin/env python3
"""The guest's 32-byte vector registers as two 16-byte NEON halves (-DBB_RECOMP_VECTOR_HALVES,
cpu_internal.h and rc.h), run after vector-types.py.

GCC cannot keep a 32-byte value in a NEON register: with BbVec a union of 32-byte vector types it
keeps every xmm register in four general registers and the stack, and a scalar SSE operation
(`rr = a; rr.f[0] = x * y; rc_vset(&xmm_2, rr, 16, 1)`) is ~15 instructions of copies. As
`struct { BbH lo, hi; }` (BbH: a union of 16-byte vector types) with every lane index a constant,
each half is a NEON register and the same operation is the one instruction.

Each vector statement (one line of the generated code) is rewritten as:
  1. loops over lanes unrolled (their bounds are constants), innermost first;
  2. lane pointers (`const float *x = RC_PTR(a, f) + i * 4` ... `x[1]`) replaced by lanes;
  3. byte copies between registers at constant offsets (memcpy/memset of RC_PTR) as lane or half
     copies;
  4. every lane index folded to a constant and given its half: a.f[5] -> a.hi.f[1].
A statement where anything is left (an index read from data, as in pshufb; a copy that is not
lane-aligned) keeps its original text on copies in the old layout (BbVecA, the interpreter's
union of arrays), converted by value on the way in and out, so the registers stay registers.

  python3 -I recomp/passes/vector-halves.py GEN_DIR        (rewrites recomp*.c in place; idempotent)
  python3 -I recomp/passes/vector-halves.py IN.c OUT.c     (one file)
"""
import re
import sys
from pathlib import Path

LANE_BYTES = {'b': 1, 'sb': 1, 'w': 2, 'sw': 2, 'd': 4, 'sd': 4, 'f': 4, 'q': 8, 'sq': 8, 'fd': 8}
LANES = '|'.join(sorted(LANE_BYTES, key=len, reverse=True))
SIZE_LANE = {1: 'b', 2: 'w', 4: 'd', 8: 'q'}
MARK = '/*h*/'  # statements already rewritten (idempotence)


class Fallback(Exception):
    pass


# --- a tiny evaluator for the constant index expressions (C integer semantics, non-negative) ---
CONST_EXPR = re.compile(r'^[\s0-9xa-fA-F+\-*/%&|^~<>()u]*$')


def const_value(expr):
    e = expr.strip()
    if not e or not CONST_EXPR.match(e) or '?' in e:
        return None
    e = re.sub(r'(0x[0-9a-fA-F]+|\d+)u?', lambda m: str(int(m.group(1), 0)), e)
    e = e.replace('/', '//')
    if re.search(r'[a-zA-Z_]', e):
        return None
    try:
        v = eval(e, {'__builtins__': {}}, {})
    except Exception:
        return None
    return v if isinstance(v, int) else None


def matching(text, i, open_ch='(', close_ch=')'):
    """Index of the bracket closing the one at text[i]."""
    depth = 0
    for j in range(i, len(text)):
        c = text[j]
        if c == open_ch:
            depth += 1
        elif c == close_ch:
            depth -= 1
            if depth == 0:
                return j
    raise Fallback('unbalanced')


def statement_end(text, i):
    """End (exclusive) of the statement starting at text[i]: a braced block, or up to the `;` at
    depth 0 (an `if (...) stmt;` included)."""
    while text[i] == ' ':
        i += 1
    if text[i] == '{':
        return matching(text, i, '{', '}') + 1
    depth = 0
    for j in range(i, len(text)):
        c = text[j]
        if c in '([{':
            depth += 1
        elif c in ')]}':
            depth -= 1
            if depth < 0:
                raise Fallback('statement end')
        elif c == ';' and depth == 0:
            return j + 1
    raise Fallback('no statement end')


FOR = re.compile(r'for \(int ([a-z]) = ([^;]+); \1 < ([^;]+); (?:\+\+\1|\1 \+= ([^)]+))\) ')


def unroll(text):
    """Unrolls every `for (int v = A; v < B; ++v)` loop, innermost first."""
    for _ in range(64):
        loops = list(FOR.finditer(text))
        if not loops:
            return text
        # The last loop that has no loop inside its body is innermost.
        done = False
        for m in reversed(loops):
            body_start = m.end()
            body_end = statement_end(text, body_start)
            body = text[body_start:body_end]
            if FOR.search(body):
                continue
            var = m.group(1)
            a, b = const_value(m.group(2)), const_value(m.group(3))
            step = 1 if m.group(4) is None else const_value(m.group(4))
            if a is None or b is None or not step or (b - a) // step > 64:
                raise Fallback('loop bounds')
            copies = []
            for k in range(a, b, step):
                copies.append(re.sub(r'\b' + var + r'\b', '(%d)' % k, body))
            text = text[:m.start()] + '{ ' + ' '.join(copies) + ' }' + text[body_end:]
            done = True
            break
        if not done:
            raise Fallback('loop nesting')
    raise Fallback('too many loops')


PTR_DECL = re.compile(r'const (?:float|double|u?int(?:8|16|32|64)_t) \*([a-z]\w*) = RC_PTR\((\w+), (' + LANES +
                      r')\)( \+ [^,;]+)?((?:, \*[a-z]\w* = RC_PTR\(\w+, (?:' + LANES + r')\)(?: \+ [^,;]+)?)*);')
PTR_MORE = re.compile(r', \*([a-z]\w*) = RC_PTR\((\w+), (' + LANES + r')\)( \+ [^,;]+)?')


def lane_pointers(text):
    """`const float *x = RC_PTR(a, f) + E, *y = ...;` then `x[J]` in the same block -> a.f[E + J]."""
    for _ in range(256):
        m = PTR_DECL.search(text)
        if not m:
            return text
        decls = [(m.group(1), m.group(2), m.group(3), m.group(4))]
        decls += [(n.group(1), n.group(2), n.group(3), n.group(4)) for n in PTR_MORE.finditer(m.group(5) or '')]
        # The rest of the enclosing block.
        depth, end = 0, len(text)
        for j in range(m.end(), len(text)):
            if text[j] == '{':
                depth += 1
            elif text[j] == '}':
                if depth == 0:
                    end = j
                    break
                depth -= 1
        rest = text[m.end():end]
        for name, var, lane, off in decls:
            base = (off or ' + 0')[3:]
            rest = re.sub(r'\b' + name + r'\[([^\]]+)\]', lambda u: '%s.%s[(%s) + (%s)]' % (var, lane, base, u.group(1)), rest)
            if re.search(r'\b' + name + r'\b', rest):
                raise Fallback('pointer used otherwise')
        text = text[:m.start()] + rest.lstrip() + text[end:]
    raise Fallback('too many pointers')


PTR_OFF = r'RC_PTR\((\w+), b\)(?: \+ ([^,]+))?'
MEMCPY = re.compile(r'memcpy\(' + PTR_OFF + r', ' + PTR_OFF + r', ([^;]+?)\);')
MEMSET_PTR = re.compile(r'memset\(' + PTR_OFF + r', 0, ([^;]+?)\);')
MEMSET_ALL = re.compile(r'memset\(&(\w+), 0, sizeof\(\1\)\);')


def half_of(off):
    return 'lo' if off < 16 else 'hi'


def copies(text):
    def cp(m):
        d, o1, s, o2, size = m.group(1), m.group(2), m.group(3), m.group(4), m.group(5)
        o1 = const_value(o1 or '0'); o2 = const_value(o2 or '0'); size = const_value(size)
        if None in (o1, o2, size):
            raise Fallback('copy offsets')
        if size == 32 and o1 == o2 == 0:
            return '%s = %s;' % (d, s)
        if size == 16 and o1 % 16 == 0 and o2 % 16 == 0:
            return '%s.%s = %s.%s;' % (d, half_of(o1), s, half_of(o2))
        if size in SIZE_LANE and o1 % size == 0 and o2 % size == 0 and o1 + size <= 32 and o2 + size <= 32:
            lane = SIZE_LANE[size]
            n = 16 // size
            return '%s.%s.%s[%d] = %s.%s.%s[%d];' % (d, half_of(o1), lane, (o1 // size) % n,
                                                     s, half_of(o2), lane, (o2 // size) % n)
        raise Fallback('copy shape')

    def zero(m):
        x, o, size = m.group(1), const_value(m.group(2) or '0'), const_value(m.group(3))
        if None in (o, size):
            raise Fallback('memset offsets')
        if o % 16 == 0 and size % 16 == 0 and o + size <= 32:
            return ' '.join('%s.%s = RC_HZERO;' % (x, half_of(k)) for k in range(o, o + size, 16))
        if size in SIZE_LANE and o % size == 0 and o + size <= 32:
            return '%s.%s.%s[%d] = 0;' % (x, half_of(o), SIZE_LANE[size], (o // size) % (16 // size))
        raise Fallback('memset shape')

    text = MEMCPY.sub(cp, text)
    text = MEMSET_PTR.sub(zero, text)
    text = MEMSET_ALL.sub(lambda m: '%s = RC_VZERO;' % m.group(1), text)
    return text


LANE_REF = re.compile(r'(?<![\w.>\]])([A-Za-z_]\w*)\.(' + LANES + r')\[')


def lanes(text):
    out, pos = [], 0
    for m in LANE_REF.finditer(text):
        if m.start() < pos:
            continue
        open_i = m.end() - 1
        close_i = matching(text, open_i, '[', ']')
        idx = const_value(text[open_i + 1:close_i])
        if idx is None:
            raise Fallback('lane index')
        lane = m.group(2)
        n = 16 // LANE_BYTES[lane]
        if not 0 <= idx < 2 * n:
            raise Fallback('lane range')
        out.append(text[pos:m.start()])
        out.append('%s.%s.%s[%d]' % (m.group(1), 'lo' if idx < n else 'hi', lane, idx % n))
        pos = close_i + 1
    out.append(text[pos:])
    return ''.join(out)


HALF_REF = re.compile(r'\b(\w+)\.(lo|hi)\.(' + LANES + r')\[(\d+)\]')


def expression_end(text, i):
    """End of the expression starting at text[i]: the `;` (or closing bracket) at depth 0."""
    depth = 0
    for j in range(i, len(text)):
        c = text[j]
        if c in '([{':
            depth += 1
        elif c in ')]}':
            if depth == 0:
                return j
            depth -= 1
        elif c == ';' and depth == 0:
            return j
    raise Fallback('expression end')


def accessors(text):
    """X.lo.f[1] -> RC_GET(X.lo, f, 1); `X.lo.f[1] = E;` -> `RC_SET(X.lo, f, 1, E);`."""
    out, pos = [], 0
    while True:
        m = HALF_REF.search(text, pos)
        if not m:
            out.append(text[pos:])
            return ''.join(out)
        out.append(text[pos:m.start()])
        half = '%s.%s' % (m.group(1), m.group(2))
        j = m.end()
        while j < len(text) and text[j] == ' ':
            j += 1
        if j < len(text) and text[j] == '=' and text[j + 1:j + 2] != '=':
            end = expression_end(text, j + 1)
            value = accessors(text[j + 1:end]).strip()
            out.append('RC_SET(%s, %s, %s, %s)' % (half, m.group(3), m.group(4), value))
            pos = end
        else:
            out.append('RC_GET(%s, %s, %s)' % (half, m.group(3), m.group(4)))
            pos = m.end()


XMM = re.compile(r'\bxmm_(\d+)\b')
RENAMES = [(re.compile(r'\bBbVec\b'), 'BbVecA'), (re.compile(r'\brc_vld\('), 'rc_vlda('),
           (re.compile(r'\brc_vst\('), 'rc_vsta('), (re.compile(r'\brc_vset\('), 'rc_vseta('),
           (re.compile(r'\brc_vgpr\('), 'rc_vgpra('), (re.compile(r'\brc_vld_relaxed\('), 'rc_vlda('),
           (re.compile(r'\brc_vst_relaxed\('), 'rc_vsta(')]


def fallback(stmt, stats):
    """The original statement on old-layout copies of the registers it names."""
    if re.search(r'\b(goto|return)\b|c->v\[', stmt):
        raise RuntimeError('cannot wrap: ' + stmt[:200])
    regs = sorted(set(int(n) for n in XMM.findall(stmt)))
    body = XMM.sub(lambda m: 'xa_' + m.group(1), stmt)
    for rx, name in RENAMES:
        body = rx.sub(name, body)
    stats['fallback'] += 1
    pre = ' '.join('BbVecA xa_%d = RC_TOA(xmm_%d);' % (n, n) for n in regs)
    post = ' '.join('xmm_%d = RC_FROMA(xa_%d);' % (n, n) for n in regs)
    return '{ %s %s %s }' % (pre, body, post)


PAREN_LANE = re.compile(r'\((\w+)\)\.(' + LANES + r')\[')
# Any lane access in the old form (after a name, a parenthesis or a subscript), not lo/hi's.
OLD_LANE = re.compile(r'(?<!\.lo)(?<!\.hi)\.(?:' + LANES + r')\[')


def rewrite_statement(stmt, stats):
    try:
        t = PAREN_LANE.sub(lambda m: '%s.%s[' % (m.group(1), m.group(2)), stmt)
        t = unroll(t)
        t = lane_pointers(t)
        t = copies(t)
        t = lanes(t)
        if 'RC_PTR(' in t or LANE_REF.search(t) or OLD_LANE.search(t):
            raise Fallback('left over')
        t = accessors(t)
        if HALF_REF.search(t):
            raise Fallback('accessor')
        if t != stmt:
            stats['rewritten'] += 1
        return t
    except Fallback as e:
        stats['why ' + str(e)] += 1
        return fallback(stmt, stats)


LABEL = re.compile(r'^((?:L_[0-9a-f]+: )*)(.*)$')


def rewrite_line(line, stats):
    if MARK in line or ('xmm_' not in line and 'BbVec' not in line and 'RC_PTR' not in line):
        return line
    if line.startswith('    ') or line.startswith('case ') or line.startswith('__attribute__'):
        return line  # declarations, loads from c->v at entry
    m = LABEL.match(line)
    label, stmt = m.group(1), m.group(2)
    if not OLD_LANE.search(stmt) and 'RC_PTR(' not in stmt and 'memset(&' not in stmt:
        return line  # whole-register moves and helper calls only
    stats['statements'] += 1
    return label + rewrite_statement(stmt, stats) + ' ' + MARK


FUNC = re.compile(r'^(?:/\*[^\n]*\*/\n)?__attribute__\(\(visibility\("hidden"\)\)\) void f_[0-9a-f]+\(BbCpu \*c\) \{$', re.M)
VHELPER = re.compile(r'\brc_v(?:set|ld|st)(?:_relaxed)?\(')
HI_USE = re.compile(r'\.hi\b(?! = RC_HZERO;)')
LOAD_V = re.compile(r'\b(xmm_\d+) = c->v\[(\d+)\];')
STORE_V = re.compile(r'\bc->v\[(\d+)\] = (xmm_\d+);')
LO_MARK = '/* r56: low halves only */'


def args_of(text, open_i):
    """The top-level arguments of the call whose `(` is at text[open_i]."""
    close_i = matching(text, open_i)
    inner, parts, depth, start = text[open_i + 1:close_i], [], 0, 0
    for j, ch in enumerate(inner):
        if ch in '([{':
            depth += 1
        elif ch in ')]}':
            depth -= 1
        elif ch == ',' and depth == 0:
            parts.append(inner[start:j].strip())
            start = j + 1
    parts.append(inner[start:].strip())
    return parts


def low_halves_only(body):
    """No 256-bit access: no upper-half lane, copy or 32-byte load, store or register write, and
    no statement left in the old layout."""
    if 'BbVecA' in body or HI_USE.search(body):
        return False
    for m in VHELPER.finditer(body):
        try:
            parts = args_of(body, m.end() - 1)
        except Fallback:
            return False
        size = parts[2] if m.group(0).startswith('rc_vset') else parts[1]
        if size.strip() != '16' and const_value(size) in (None, 32) or const_value(size) == 32:
            return False
    return True


def lower_halves(text, stats):
    """In functions with no 256-bit operation, the registers' upper halves are not loaded
    from, or stored to, the CPU state at entry, calls and exits. SSE code never reads them; a VEX
    operation only zeroes them, and the System V ABI leaves the upper halves (as the registers)
    to the callee, so no caller can count on them. Half the vector traffic at every call."""
    starts = [m.start() for m in FUNC.finditer(text)]
    if not starts:
        return text
    out = [text[:starts[0]]]
    for i, a in enumerate(starts):
        b = starts[i + 1] if i + 1 < len(starts) else len(text)
        body = text[a:b]
        if LO_MARK not in body and ('c->v[' in body) and low_halves_only(body):
            stats['low-half functions'] += 1
            body = LOAD_V.sub(lambda m: '%s.lo = c->v[%s].lo;' % (m.group(1), m.group(2)), body)
            body = STORE_V.sub(lambda m: 'c->v[%s].lo = %s.lo;' % (m.group(1), m.group(2)), body)
            body = body.replace(') {\n', ') { ' + LO_MARK + '\n', 1)
        elif 'c->v[' in body:
            stats['full-register functions'] += 1
        out.append(body)
    return ''.join(out)


def rewrite(text, stats):
    text = '\n'.join(rewrite_line(l, stats) for l in text.split('\n'))
    return lower_halves(text, stats) if LOWER_HALVES else text


# BB_HALVES_LOW=1 turns it on: ~1% fewer instructions, not worth the ABI assumption by default.
import os
LOWER_HALVES = os.environ.get('BB_HALVES_LOW') == '1'


def main():
    from collections import Counter
    args = sys.argv[1:]
    stats = Counter()
    if len(args) == 2:
        Path(args[1]).write_text(rewrite(Path(args[0]).read_text(), stats))
    elif len(args) == 1:
        files = sorted(Path(args[0]).glob('recomp*.c'))
        changed = 0
        for f in files:
            old = f.read_text()
            new = rewrite(old, stats)
            if new != old:
                f.write_text(new)
                changed += 1
        print(f'vector halves: {changed} of {len(files)} files rewritten')
    else:
        raise SystemExit(__doc__)
    print('vector halves: ' + ', '.join(f'{k} {v}' for k, v in sorted(stats.items())))


if __name__ == '__main__':
    main()
