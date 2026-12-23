#!/usr/bin/env python3
"""Indirect calls (a computed target) through RC_ICALL (recomp/rc.h): each call site keeps the
table entry its last target had and calls that function directly while the target stays the same,
without the lookup in RcApi.call. Calls of a constant target are left as they are (the recompiler
already calls those directly when they are in the library).

Run after inline-stores.py. Idempotent.

  python3 -I recomp/passes/indirect-calls.py GEN_DIR
"""
import re
import sys
from pathlib import Path

CONSTANT = re.compile(r'\{ const uint64_t t = B \+ 0x[0-9a-f]+ull; ')
COMPUTED = re.compile(r'\{ const uint64_t t = ')
CALL = 'rc->call(c, t, '


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    gen = Path(sys.argv[1])
    sites = files = left = 0
    for path in sorted(gen.glob('recomp_*.c')):
        lines = path.read_text().split('\n')
        changed = 0
        for i, line in enumerate(lines):
            if CALL not in line:
                continue
            if line.count(CALL) != 1 or not COMPUTED.search(line) or CONSTANT.search(line):
                left += 1
                continue
            lines[i] = line.replace(CALL, 'RC_ICALL(c, t, ')
            changed += 1
        if changed:
            path.write_text('\n'.join(lines))
            sites += changed
            files += 1
    print(f'indirect-calls.py: {sites} call sites through RC_ICALL in {files} files ({left} left as they were)')


if __name__ == '__main__':
    main()
