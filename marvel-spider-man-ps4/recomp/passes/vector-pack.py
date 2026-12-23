#!/usr/bin/env python3
"""Packed SSE operations as whole NEON vector operations, run after vector-halves.py.

vector-halves.py leaves a packed operation as one statement per lane (RC_SET(rr.lo, f, i, x * y)
for i = 0..3) and GCC builds the result a lane at a time: four scalar operations and four lane
inserts, often through general registers and the stack. This rewrites the common forms of a
statement's body as one vector expression on the low half:
  - packed float and double add, subtract, multiply, divide, min and max;
  - packed float compares (predicates 0-7);
  - bitwise and, or, xor and andn;
  - lane moves from at most two registers (pshufd, shufps, unpck*, movlhps, broadcasts) as
    __builtin_shufflevector;
  - blendvps, cvtdq2ps and dpps.
A statement that matches none stays as it is. Checked by vector-difftest.py --halves --pack.

  python3 -I recomp/passes/vector-pack.py GEN_DIR        (rewrites recomp*.c in place; idempotent)
  python3 -I recomp/passes/vector-pack.py IN.c OUT.c     (one file)
"""
import re
import sys
from collections import Counter
from pathlib import Path

HALVES_MARK = '/*h*/'
MARK = '/*p*/'
LABEL = re.compile(r'^((?:L_[0-9a-f]+: )*)(.*)$')
DECL = re.compile(r'(?:const BbVec [^;]*;|BbVec rr(?: = [^;]*)?;|rr = RC_VZERO;|const u?int64_t \w+ = [^;]*;)\s*')
TAIL = re.compile(r'\s*(rc_vset\(&xmm_\d+, rr, (?:16|32), [01]\);|xmm_\d+\.lo = rr\.lo;)')
LANE_VT = {'b': 'BbH16qu', 'w': 'BbH8hu', 'd': 'BbH4su', 'f': 'BbH4su', 'q': 'BbH2du', 'fd': 'BbH2du'}
LANE_N = {'b': 16, 'w': 8, 'd': 4, 'f': 4, 'q': 2, 'fd': 2}
NAME = r'[a-z]\w*'


def split(stmt):
    """'{ DECLS BODY TAIL REST }' -> (head, body, tail_and_rest), or None."""
    if not stmt.startswith('{ '):
        return None
    i = 2
    while True:
        m = DECL.match(stmt, i)
        if not m:
            break
        i = m.end()
    t = TAIL.search(stmt, i)
    if not t or i == 2:
        return None
    return stmt[:i], stmt[i:t.start()], stmt[t.start():]


def flat(body):
    return re.sub(r'\s+', ' ', re.sub(r'[{}]', ' ', body)).strip()


def binop_float(b):
    for ty, lane, n, vt in (('float', 'f', 4, 'BbH4sf'), ('double', 'fd', 2, 'BbH2df')):
        lanes = re.findall(r'const ' + ty + r' x = RC_GET\((' + NAME + r')\.lo, ' + lane + r', (\d+)\), y = RC_GET\((' +
                           NAME + r')\.lo, ' + lane + r', (\d+)\); RC_SET\(rr\.lo, ' + lane + r', (\d+), (x [*+/-] y|x [<>] y \? x : y)\);', b)
        if len(lanes) != n:
            continue
        rebuilt = ' '.join(f'const {ty} x = RC_GET({s}.lo, {lane}, {i}), y = RC_GET({t}.lo, {lane}, {j}); '
                           f'RC_SET(rr.lo, {lane}, {k}, {e});' for s, i, t, j, k, e in lanes)
        if rebuilt != b:
            return None
        srcs = {(s, t, e) for s, _, t, _, _, e in lanes}
        if len(srcs) != 1 or any(not (i == j == k == str(q)) for q, (_, i, _, j, k, _) in enumerate(lanes)):
            return None
        s, t, e = srcs.pop()
        if s == 'rr' or t == 'rr':
            return None
        x, y = f'({vt}){s}.lo', f'({vt}){t}.lo'
        if e in ('x * y', 'x + y', 'x - y', 'x / y'):
            return f'rr.lo = (BbH)({x} {e[2]} {y});'
        ut = 'BbH4su' if lane == 'f' else 'BbH2du'
        cmp = '>' if '>' in e else '<'
        return (f'{{ const {vt} x = {x}, y = {y}; const {ut} m = ({ut})(x {cmp} y); '
                f'rr.lo = (BbH)((m & ({ut})x) | (~m & ({ut})y)); }}')
    return None


def compare(b):
    lanes = re.findall(r'RC_SET\(rr\.lo, d, (\d), rc_fcompare\(RC_GET\((' + NAME + r')\.lo, f, (\d)\), RC_GET\((' + NAME +
                       r')\.lo, f, (\d)\), (\d+)\) \? ~0u : 0\);', b)
    if len(lanes) != 4:
        return None
    rebuilt = ' '.join(f'RC_SET(rr.lo, d, {k}, rc_fcompare(RC_GET({s}.lo, f, {i}), RC_GET({t}.lo, f, {j}), {p}) ? ~0u : 0);'
                       for k, s, i, t, j, p in lanes)
    if rebuilt != b or len({(s, t, p) for _, s, _, t, _, p in lanes}) != 1:
        return None
    if any(not (k == i == j == str(q)) for q, (k, _, i, _, j, _) in enumerate(lanes)):
        return None
    _, s, _, t, _, p = lanes[0]
    p = int(p)
    if p > 7 or 'rr' in (s, t):
        return None
    expr = {0: 'x == y', 1: 'x < y', 2: 'x <= y', 3: '(x != x) | (y != y)', 4: '~(x == y)', 5: '~(x < y)',
            6: '~(x <= y)', 7: '(x == x) & (y == y)'}[p]
    return f'{{ const BbH4sf x = (BbH4sf){s}.lo, y = (BbH4sf){t}.lo; rr.lo = (BbH)(BbH4su)({expr}); }}'


BITOP = re.compile(r'RC_SET\(rr\.(lo|hi), q, (\d), (~?)RC_GET\((' + NAME + r')\.(lo|hi), q, (\d)\) ([&|^]) RC_GET\((' +
                   NAME + r')\.(lo|hi), q, (\d)\)\);')


def bitwise(b):
    lanes = BITOP.findall(b)
    if len(lanes) not in (2, 4) or ' '.join(m.group(0) for m in BITOP.finditer(b)) != b:
        return None
    if len({(neg, s, op, t) for _, _, neg, s, _, _, op, t, _, _ in lanes}) != 1:
        return None
    want = [('lo', '0'), ('lo', '1'), ('hi', '0'), ('hi', '1')][:len(lanes)]
    for (h, k, _, _, h1, i, _, _, h2, j), (wh, wk) in zip(lanes, want):
        if not (h == h1 == h2 == wh and k == i == j == wk):
            return None
    _, _, neg, s, _, _, op, t, _, _ = lanes[0]
    if 'rr' in (s, t):
        return None
    out = f'rr.lo = {neg}{s}.lo {op} {t}.lo;'
    if len(lanes) == 4:
        out += f' rr.hi = {neg}{s}.hi {op} {t}.hi;'
    return out


MOVE = re.compile(r'RC_SET\(rr\.lo, (b|w|d|f|q|fd), (\d+), RC_GET\((' + NAME + r')\.lo, \1, (\d+)\)\);')


def moves(b):
    sets = MOVE.findall(b)
    if not sets or ' '.join(m.group(0) for m in MOVE.finditer(b)) != b or len({s[0] for s in sets}) != 1:
        return None
    lane = sets[0][0]
    n = LANE_N[lane]
    pick = {}
    for _, k, src, j in sets:
        k, j = int(k), int(j)
        if src == 'rr' or k >= n or j >= n:
            return None
        pick[k] = (src, j)
    for k in range(n):
        pick.setdefault(k, ('rr', k))
    srcs = []
    for k in range(n):
        if pick[k][0] not in srcs:
            srcs.append(pick[k][0])
    if len(srcs) > 2:
        return None
    vt = LANE_VT[lane]
    if len(srcs) == 1 and all(pick[k][1] == k for k in range(n)):
        return f'rr.lo = {srcs[0]}.lo;'
    p, q = srcs[0], srcs[-1]
    idx = ', '.join(str(pick[k][1] + (n if pick[k][0] != p else 0)) for k in range(n))
    return f'rr.lo = (BbH)__builtin_shufflevector(({vt}){p}.lo, ({vt}){q}.lo, {idx});'


BLEND = re.compile(r'if \(RC_GET\((' + NAME + r')\.lo, b, (\d+)\) & 0x80\) RC_SET\(rr\.lo, d, (\d), RC_GET\((' + NAME +
                   r')\.lo, d, (\d)\)\);')


def blend(b):
    lanes = BLEND.findall(b)
    if len(lanes) != 4 or ' '.join(m.group(0) for m in BLEND.finditer(b)) != b:
        return None
    if len({(mk, s) for mk, _, _, s, _ in lanes}) != 1:
        return None
    for q, (_, byte, k, _, j) in enumerate(lanes):
        if not (int(byte) == 4 * q + 3 and int(k) == int(j) == q):
            return None
    mk, _, _, s, _ = lanes[0]
    if 'rr' in (mk, s):
        return None
    return (f'{{ const BbH4su m = (BbH4su)((BbH4ss){mk}.lo >> 31); '
            f'rr.lo = (BbH)((m & (BbH4su){s}.lo) | (~m & (BbH4su)rr.lo)); }}')


def convert(b):
    lanes = re.findall(r'RC_SET\(rr\.lo, f, (\d), \(float\)RC_GET\((' + NAME + r')\.lo, sd, (\d)\)\);', b)
    if len(lanes) != 4 or ' '.join(f'RC_SET(rr.lo, f, {k}, (float)RC_GET({s}.lo, sd, {j}));' for k, s, j in lanes) != b:
        return None
    if len({s for _, s, _ in lanes}) != 1 or any(not (k == j == str(q)) for q, (k, _, j) in enumerate(lanes)):
        return None
    s = lanes[0][1]
    if s == 'rr':
        return None
    return f'rr.lo = (BbH)__builtin_convertvector((BbH4ss){s}.lo, BbH4sf);'


DP_P = re.compile(r'p\[\((\d)\)\] = \((\w+) & \(0x10 << \((\d)\)\)\) \? RC_GET\((' + NAME + r')\.lo, f, (\d)\) \* RC_GET\((' +
                  NAME + r')\.lo, f, (\d)\) : 0\.0f;')
DP_R = re.compile(r'RC_SET\(rr\.lo, f, (\d), \((\w+) & \(1 << \((\d)\)\)\) \? sum : 0\.0f\);')


def imm_value(text):
    try:
        return int(text, 0)
    except ValueError:
        return None


def dot(b):
    if not b.startswith('float p[4]; '):
        return None
    ps, rs = DP_P.findall(b), DP_R.findall(b)
    if len(ps) != 4 or len(rs) != 4:
        return None
    rebuilt = ('float p[4]; ' + ' '.join(m.group(0) for m in DP_P.finditer(b)) +
               ' const float sum = (p[0] + p[1]) + (p[2] + p[3]); ' + ' '.join(m.group(0) for m in DP_R.finditer(b)))
    if rebuilt != b:
        return None
    imms = {imm for _, imm, *_ in ps} | {imm for _, imm, _ in rs}
    srcs = {(s, t) for _, _, _, s, _, t, _ in ps}
    if len(imms) != 1 or len(srcs) != 1:
        return None
    imm = imm_value(imms.pop())
    if imm is None:
        return None
    for q, (k, _, sh, _, i, _, j) in enumerate(ps):
        if not (k == sh == i == j == str(q)):
            return None
    for q, (k, _, sh) in enumerate(rs):
        if not (k == sh == str(q)):
            return None
    s, t = srcs.pop()
    if 'rr' in (s, t):
        return None
    pm = ', '.join('0xffffffffu' if imm & (0x10 << q) else '0u' for q in range(4))
    om = ', '.join('0xffffffffu' if imm & (1 << q) else '0u' for q in range(4))
    return (f'{{ const BbH4sf p = (BbH4sf)((BbH4su)((BbH4sf){s}.lo * (BbH4sf){t}.lo) & (BbH4su){{{pm}}}); '
            f'const BbH4sf s1 = p + __builtin_shufflevector(p, p, 1, 0, 3, 2); '
            f'const BbH4sf s2 = s1 + __builtin_shufflevector(s1, s1, 2, 3, 0, 1); '
            f'rr.lo = (BbH)((BbH4su)__builtin_shufflevector(s2, s2, 0, 0, 0, 0) & (BbH4su){{{om}}}); }}')


def matching(text, i):
    depth = 0
    for j in range(i, len(text)):
        if text[j] == '(':
            depth += 1
        elif text[j] == ')':
            depth -= 1
            if depth == 0:
                return j
    return -1


def top_args(text):
    args, depth, start = [], 0, 0
    for j, ch in enumerate(text):
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
        elif ch == ',' and depth == 0:
            args.append(text[start:j].strip())
            start = j + 1
    args.append(text[start:].strip())
    return args


def lane_sets(b):
    """The body as RC_SET(rr.lo, LANE, K, E); statements only: [(LANE, K, E)], or None."""
    out, i = [], 0
    while i < len(b):
        if not b.startswith('RC_SET(', i):
            return None
        j = matching(b, i + 6)
        if j < 0 or b[j + 1:j + 2] != ';':
            return None
        args = top_args(b[i + 7:j])
        if len(args) != 4 or args[0] != 'rr.lo':
            return None
        out.append((args[1], args[2], args[3]))
        i = j + 2
        while i < len(b) and b[i] == ' ':
            i += 1
    return out


GET0 = re.compile(r'RC_GET\((' + NAME + r')\.lo, (\w+), (\d+)\)')
UNIFORM = [
    # integer add, subtract and bitwise on 32- and 64-bit lanes
    (re.compile(r'RC_GET\((?P<a>\w+)\.lo, (?P<l>d|q), 0\) (?P<op>[-+&|^]) RC_GET\((?P<b>\w+)\.lo, (?P=l), 0\)'),
     lambda m, vt: f'rr.lo = (BbH)(({vt}){m["a"]}.lo {m["op"]} ({vt}){m["b"]}.lo);'),
    (re.compile(r'RC_GET\((?P<a>\w+)\.lo, d, 0\) == RC_GET\((?P<b>\w+)\.lo, d, 0\) \? ~0u : 0'),
     lambda m, vt: f'rr.lo = (BbH)(BbH4su)((BbH4su){m["a"]}.lo == (BbH4su){m["b"]}.lo);'),
    (re.compile(r'\(uint32_t\)\(RC_GET\((?P<a>\w+)\.lo, sd, 0\) > RC_GET\((?P<b>\w+)\.lo, sd, 0\) \? ~0u : 0\)'),
     lambda m, vt: f'rr.lo = (BbH)(BbH4su)((BbH4ss){m["a"]}.lo > (BbH4ss){m["b"]}.lo);'),
    (re.compile(r'\(int32_t\)\(RC_GET\((?P<a>\w+)\.lo, sd, 0\) (?P<op>[<>]) RC_GET\((?P<b>\w+)\.lo, sd, 0\) \? '
                r'RC_GET\((?P=a)\.lo, sd, 0\) : RC_GET\((?P=b)\.lo, sd, 0\)\)'),
     lambda m, vt: (f'{{ const BbH4ss x = (BbH4ss){m["a"]}.lo, y = (BbH4ss){m["b"]}.lo; const BbH4ss m = x {m["op"]} y; '
                    f'rr.lo = (BbH)((m & x) | (~m & y)); }}')),
    # shifts by a count (constant, or a register's value)
    (re.compile(r'n > (?P<w>31|63) \? 0 : RC_GET\((?P<a>\w+)\.lo, (?P<l>d|q), 0\) (?P<op><<|>>) n'),
     lambda m, vt: (f'rr.lo = n > {m["w"]} ? RC_HZERO : '
                    f'(BbH)(({vt}){m["a"]}.lo {m["op"]} ({"uint32_t" if m["l"] == "d" else "uint64_t"})n);')),
    (re.compile(r'RC_GET\((?P<a>\w+)\.lo, sd, 0\) >> \(n > 31 \? 31 : n\)'),
     lambda m, vt: f'rr.lo = (BbH)((BbH4ss){m["a"]}.lo >> (int32_t)(n > 31 ? 31 : n));'),
    # reciprocal and square root, exact (the generator's rcpps and rsqrtps)
    (re.compile(r'1\.0f / __builtin_sqrtf\(RC_GET\((?P<a>\w+)\.lo, f, 0\)\)'),
     lambda m, vt: f'rr.lo = (BbH)((BbH4sf){{1.0f, 1.0f, 1.0f, 1.0f}} / rc_vsqrtf({m["a"]}.lo));'),
    (re.compile(r'1\.0f / RC_GET\((?P<a>\w+)\.lo, f, 0\)'),
     lambda m, vt: f'rr.lo = (BbH)((BbH4sf){{1.0f, 1.0f, 1.0f, 1.0f}} / (BbH4sf){m["a"]}.lo);'),
    (re.compile(r'__builtin_sqrtf\(RC_GET\((?P<a>\w+)\.lo, f, 0\)\)'),
     lambda m, vt: f'rr.lo = (BbH)rc_vsqrtf({m["a"]}.lo);'),
]


def uniform(b):
    """Every lane the same expression of the same lane of its sources."""
    sets = lane_sets(b)
    if not sets or len({lane for lane, _, _ in sets}) != 1:
        return None
    lane = sets[0][0]
    n = {'d': 4, 'sd': 4, 'f': 4, 'q': 2, 'sq': 2}.get(lane)
    if not n or len(sets) != n or [k for _, k, _ in sets] != [str(q) for q in range(n)]:
        return None
    e0 = sets[0][2]
    if any(g.group(3) != '0' or g.group(1) == 'rr' for g in GET0.finditer(e0)):
        return None
    for q, (_, _, e) in enumerate(sets):
        if GET0.sub(lambda g: f'RC_GET({g.group(1)}.lo, {g.group(2)}, {q})', e0) != e:
            return None
    for pattern, make in UNIFORM:
        m = pattern.fullmatch(e0)
        if m:
            lt = m.groupdict().get('l') or lane
            if {'d': 4, 'sd': 4, 'f': 4, 'q': 2}.get(lt) != n:
                return None
            return make(m, {'d': 'BbH4su', 'q': 'BbH2du'}.get(lt, 'BbH4su'))
    return None


HADD = re.compile(r'RC_SET\(rr\.lo, f, 0, RC_GET\((\w+)\.lo, f, 0\) \+ RC_GET\(\1\.lo, f, 1\)\); '
                  r'RC_SET\(rr\.lo, f, 1, RC_GET\(\1\.lo, f, 2\) \+ RC_GET\(\1\.lo, f, 3\)\); '
                  r'RC_SET\(rr\.lo, f, 2, RC_GET\((\w+)\.lo, f, 0\) \+ RC_GET\(\2\.lo, f, 1\)\); '
                  r'RC_SET\(rr\.lo, f, 3, RC_GET\(\2\.lo, f, 2\) \+ RC_GET\(\2\.lo, f, 3\)\);')


def hadd(b):
    m = HADD.fullmatch(b)
    if not m or 'rr' in (m.group(1), m.group(2)):
        return None
    a, c = m.group(1), m.group(2)
    return (f'{{ const BbH4sf x = (BbH4sf){a}.lo, y = (BbH4sf){c}.lo; '
            f'rr.lo = (BbH)(__builtin_shufflevector(x, y, 0, 2, 4, 6) + __builtin_shufflevector(x, y, 1, 3, 5, 7)); }}')


FORMS = (('binop', binop_float), ('compare', compare), ('bitwise', bitwise), ('move', moves), ('blend', blend),
         ('convert', convert), ('dot', dot), ('uniform', uniform), ('hadd', hadd))


def rewrite_line(line, stats):
    if MARK in line or not line.endswith(HALVES_MARK) or 'RC_SET(rr.' not in line:
        return line
    m = LABEL.match(line)
    label, rest = m.group(1), m.group(2)
    stmt = rest[:-len(HALVES_MARK)].rstrip()
    parts = split(stmt)
    if not parts:
        return line
    head, body, tail = parts
    b = flat(body)
    for name, form in FORMS:
        new = form(b)
        if new:
            stats[name] += 1
            return f'{label}{head}{new} {tail} {HALVES_MARK}{MARK}'
    return line


def rewrite(text, stats):
    return '\n'.join(rewrite_line(l, stats) for l in text.split('\n'))


def main():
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
        print(f'vector pack: {changed} of {len(files)} files rewritten')
    else:
        raise SystemExit(__doc__)
    print('vector pack: ' + ', '.join(f'{k} {v}' for k, v in sorted(stats.items())))


if __name__ == '__main__':
    main()
