#!/usr/bin/env python3
"""Rewrites bbrecomp's generated C so GCC can keep the guest's xmm registers in NEON registers
(compiled with -DBB_RECOMP_VECTOR_TYPES: BbVec's lanes are GCC vector types, cpu_internal.h).

  * each function's `BbVec xmm[16]` becomes 16 variables (an array of them stayed in memory);
  * a lane array used as a pointer (`rr.b + 16`, `memcpy(rr.b, s.b, 4)`, `a.f + i * 4`) is spelled
    RC_PTR(rr, b) (rc.h): the address of the value, typed as its lanes, which is the same for both
    representations of BbVec, so the rewritten code also compiles and runs with the old one.

  python3 -I recomp/passes/vector-types.py GEN_DIR        (rewrites recomp*.c in place; idempotent)
  python3 -I recomp/passes/vector-types.py IN.c OUT.c     (one file)
"""
import re
import sys
from pathlib import Path

LANES = r'(?:b|sb|w|sw|d|sd|q|sq|f|fd)'
DECL = 'BbVec xmm[16];'
SPLIT = 'BbVec ' + ', '.join('xmm_%d' % i for i in range(16)) + ';'
XMM = re.compile(r'(?<![>.\w])xmm\[(\d+)\]')
# A lane array followed by '+' (pointer arithmetic) or used whole as a call argument.
PTR_ARITH = re.compile(r'\b([A-Za-z_]\w*)\.(' + LANES + r') \+ ')
PTR_ARG = re.compile(r'\b([A-Za-z_]\w*)\.(' + LANES + r')(?=[,)])')


def rewrite(text):
    text = text.replace(DECL, SPLIT)
    text = XMM.sub(r'xmm_\1', text)
    text = PTR_ARITH.sub(r'RC_PTR(\1, \2) + ', text)
    text = PTR_ARG.sub(r'RC_PTR(\1, \2)', text)
    return text


def main():
    args = sys.argv[1:]
    if len(args) == 2:
        Path(args[1]).write_text(rewrite(Path(args[0]).read_text()))
        return
    if len(args) != 1:
        raise SystemExit(__doc__)
    files = sorted(Path(args[0]).glob('recomp*.c'))
    changed = 0
    for f in files:
        old = f.read_text()
        new = rewrite(old)
        if new != old:
            f.write_text(new)
            changed += 1
    print(f'vector types: {changed} of {len(files)} files rewritten')


if __name__ == '__main__':
    main()
