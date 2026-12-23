#!/usr/bin/env python3
"""Guest stores written inline in the hottest recompiled functions only.

Every heap store of the generated code calls a store stub (bbcpu_stN: the ordered store, then the
write watch's filter load). Inline (rc_st_inl, cpu_internal.h bb_store_inl) the same work is ~7
instructions with no call; for the whole library it is about +27% code, so only the functions a
profile lists are wrapped:

    #define rc_st rc_st_inl
    <the function>
    #undef rc_st

Run last, after stack-frames.py. Idempotent.

  python3 -I recomp/passes/inline-stores.py GEN_DIR LIST     (LIST: one image offset per line, 0x...)
"""
import re
import sys
from pathlib import Path

MARK = '/* inline stores (recomp/inline-stores.py) */'
HEADER = re.compile(r'^__attribute__\(\(visibility\("hidden"\)\)\) void f_([0-9a-f]+)\(BbCpu \*c\) \{$')


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    gen, listing = Path(sys.argv[1]), Path(sys.argv[2])
    wanted = {format(int(w, 16), 'x') for w in listing.read_text().split() if w.strip()}
    found, files = set(), 0
    for path in sorted(gen.glob('recomp*.c')):
        lines = path.read_text().split('\n')
        out, changed, i = [], False, 0
        while i < len(lines):
            m = HEADER.match(lines[i])
            if m and m.group(1) in wanted:
                found.add(m.group(1))
                if out and out[-1] == MARK:
                    out.append(lines[i])
                    i += 1
                    continue
                out += ['#define rc_st rc_st_inl', MARK]
                j = i
                while j < len(lines) and lines[j] != '}':
                    out.append(lines[j])
                    j += 1
                out += ['}', '#undef rc_st']
                i = j + 1
                changed = True
                continue
            out.append(lines[i])
            i += 1
        if changed:
            path.write_text('\n'.join(out))
            files += 1
    print(f'inline stores: {len(found)} of {len(wanted)} functions in {files} files')


if __name__ == '__main__':
    main()
