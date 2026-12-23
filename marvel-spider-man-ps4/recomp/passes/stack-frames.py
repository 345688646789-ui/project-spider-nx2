#!/usr/bin/env python3
"""Guest stack accesses as plain loads and stores (-DBB_RECOMP_STACK_FAST, rc.h).

Without it every guest store goes through the store stub (an x86-ordered store-release, then the
renderer's write-watch lookup: ~20 instructions and three global loads), and every load is a
load-acquire.
More than half of the stores in the generated code are to the thread's own stack: pushes (rc_sts),
return addresses of calls, and locals addressed from rbp. Those become rc_ldf/rc_stf: plain
loads and stores, no write watch (the GPU never keeps a copy of a stack page).

Ordering stays right for the stack's real cross-thread use (a job descriptor or result in a
frame, handed over through a queue or a counter): the hand-over itself is a heap access or an
atomic, still ordered, and a store-release or acquire there orders the frame's plain accesses.

rbp is the frame only in functions that open with `push rbp; mov rbp, rsp` and never set rbp
otherwise (only reloads after calls, which keep it, and pops of what was pushed). In others rbp
may hold anything (the game's code mostly keeps frame pointers), and those are left alone.

  python3 -I recomp/passes/stack-frames.py GEN_DIR        (rewrites recomp*.c in place; idempotent)
"""
import re
import sys
from pathlib import Path

FUNC = re.compile(r'^(?:/\*[^\n]*\*/\n)?__attribute__\(\(visibility\("hidden"\)\)\) void f_[0-9a-f]+\(BbCpu \*c\) \{$',
                  re.M)
PROLOGUE = re.compile(r'\nL_[0-9a-f]+: \{ const uint64_t v = r\[5\]; r\[RSP\] -= 8; rc_sts\(r\[RSP\], 8, v\); \}\n'
                      r'r\[5\] = \(r\[(?:4|RSP)\]\);\n')
# Writes of rbp a frame function may have.
ASSIGN = re.compile(r'(?<![>\w.\]])r\[5\] = ([^;]*);')  # not c->r[5] = (spills)
OK_VALUES = {'c->r[5]', '(r[4])', '(r[RSP])', 'r[4]', 'r[RSP]'}
POP_RBP = re.compile(r'\{ const uint64_t v = rc_lds\(r\[RSP\], 8\); r\[RSP\] \+= 8; r\[5\] = v; \}')
# A stack address: rbp (in frame functions) or rsp, plus a constant, optionally an index.
def addr(base):
    return r'\((?:0x[0-9a-f]+ull \+ )?' + base + r'(?: \+ r\[\d+\] \* \d)?\)'
RBP_LD = re.compile(r'\brc_ld\(' + addr(r'r\[5\]') + ', ')
RBP_ST = re.compile(r'\brc_st\(' + addr(r'r\[5\]') + ', ')
RSP_LD = re.compile(r'\brc_ld\(' + addr(r'r\[(?:4|RSP)\]') + ', ')
RSP_ST = re.compile(r'\brc_st\(' + addr(r'r\[(?:4|RSP)\]') + ', ')
# Vector stores to the stack too (rc_vstf: no write-watch check, as the scalar ones).
RBP_VST = re.compile(r'\brc_vst\(' + addr(r'r\[5\]') + ', ')
RSP_VST = re.compile(r'\brc_vst\(' + addr(r'r\[(?:4|RSP)\]') + ', ')
RET_PUSH = 'rc_st(c->r[RSP], 8, '


def is_frame(body):
    if not PROLOGUE.search(body[:4000]):
        return False
    rest = POP_RBP.sub('', body)
    for m in ASSIGN.finditer(rest):
        if m.group(1) not in OK_VALUES:
            return False
    return True


def rewrite_function(body, stats):
    def sub(rx, name, text, key):
        new, n = rx.subn(lambda m: name + m.group(0)[len(m.group(0).split('(')[0]):], text)
        stats[key] += n
        return new
    frame = is_frame(body)
    stats['functions'] += 1
    if frame:
        stats['frame functions'] += 1
        body = sub(RBP_LD, 'rc_ldf', body, 'rbp loads')
        body = sub(RBP_ST, 'rc_stf', body, 'rbp stores')
        body = sub(RBP_VST, 'rc_vstf', body, 'rbp vector stores')
    body = sub(RSP_LD, 'rc_ldf', body, 'rsp loads')
    body = sub(RSP_ST, 'rc_stf', body, 'rsp stores')
    body = sub(RSP_VST, 'rc_vstf', body, 'rsp vector stores')
    n = body.count(RET_PUSH)
    stats['return addresses'] += n
    return body.replace(RET_PUSH, 'rc_stf(c->r[RSP], 8, ')


def rewrite(text, stats):
    starts = [m.start() for m in FUNC.finditer(text)]
    if not starts:
        return text
    out = [text[:starts[0]]]
    for i, s in enumerate(starts):
        e = starts[i + 1] if i + 1 < len(starts) else len(text)
        out.append(rewrite_function(text[s:e], stats))
    return ''.join(out)


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    from collections import Counter
    stats = Counter()
    files = sorted(Path(sys.argv[1]).glob('recomp*.c'))
    changed = 0
    for f in files:
        old = f.read_text()
        new = rewrite(old, stats)
        if new != old:
            f.write_text(new)
            changed += 1
    print(f'stack frames: {changed} of {len(files)} files rewritten; ' +
          ', '.join(f'{k} {v}' for k, v in sorted(stats.items())))


if __name__ == '__main__':
    main()
