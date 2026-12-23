#!/usr/bin/env python3
"""Calls of a constant target outside the library (the game's import stubs) through RC_XCALL
(recomp/rc.h): each call site keeps the host function its stub resolved to and calls it directly
while the stub's slot still holds it, without the lookup in RcApi.call. Calls of a computed target
are indirect-calls.py's (RC_ICALL).

Run after indirect-calls.py. Idempotent.

  python3 -I recomp/passes/import-calls.py GEN_DIR
"""
import re
import sys
from pathlib import Path

CONSTANT = re.compile(r'\{ const uint64_t t = B \+ 0x[0-9a-f]+ull; ')
CALL = 'rc->call(c, t, '


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    gen = Path(sys.argv[1])
    sites = files = 0
    for path in sorted(gen.glob('recomp_*.c')):
        lines = path.read_text().split('\n')
        changed = 0
        for i, line in enumerate(lines):
            if CALL not in line or line.count(CALL) != 1 or not CONSTANT.search(line):
                continue
            lines[i] = line.replace(CALL, 'RC_XCALL(c, t, ')
            changed += 1
        if changed:
            path.write_text('\n'.join(lines))
            sites += changed
            files += 1
    print(f'import-calls.py: {sites} call sites through RC_XCALL in {files} files')


if __name__ == '__main__':
    main()
