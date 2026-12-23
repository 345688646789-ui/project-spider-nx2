#!/usr/bin/env python3
"""The runner's spin wait (bb_spin_wait, bb_switch_sched.c) in FD4::JobSystem::runAndWait
(0x21b8710). Its loops have no pause: the queue loop calls the queue pop (0x21b9980, which takes
each worker queue's lock) for as long as jobs are pending; two others spin on a counter and on the
workers' states. Each back edge gets the call. Run on the generated C, after relax-loads.py.

  python3 -I recomp/passes/job-wait.py GEN_DIR
"""
import sys
from pathlib import Path

HEADER = '__attribute__((visibility("hidden"))) void f_21b8710(BbCpu *c) {'
DECL = 'void bb_spin_wait(void); /* recomp/job-wait.py */'
# (the label a loop starts at, the back edge in it): the jump back gets the call.
EDGES = (
    ('L_21b881b:', 'if (rc_cond(5, fk, fa, fb, fr, fz, fcf, c->flags)) goto L_21b8790;'),
    ('L_21b8890:', 'if (rc_cond(4, fk, fa, fb, fr, fz, fcf, c->flags)) goto L_21b8890;'),
    ('L_21b8960:', 'if (rc_cond(5, fk, fa, fb, fr, fz, fcf, c->flags)) goto L_21b8960;'),
)


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    paths = [p for p in sorted(Path(sys.argv[1]).glob('recomp*.c')) if HEADER in p.read_text()]
    if len(paths) != 1:
        raise SystemExit(f'f_21b8710 found in {len(paths)} files')
    path = paths[0]
    lines = path.read_text().split('\n')
    start = lines.index(HEADER)
    if DECL in lines[:start]:
        raise SystemExit(f'{path.name}: already processed; run on a fresh copy')
    end = lines.index('}', start)
    for label, edge in EDGES:
        at = next((k for k in range(start, end) if lines[k].startswith(label)), None)
        if at is None:
            raise SystemExit(f'{label} not found')
        k = next((k for k in range(at, end) if lines[k].strip() == edge), None)
        if k is None or k - at > 12:
            raise SystemExit(f'{label}: back edge not found')
        lines[k] = edge.replace('goto', '{ bb_spin_wait(); goto').rstrip(';') + '; }'
    lines.insert(start - 1 if lines[start - 1].startswith('/*') else start, DECL)
    path.write_text('\n'.join(lines))
    print(f'job wait: spin wait on {len(EDGES)} loops of f_21b8710 ({path.name})')


if __name__ == '__main__':
    main()
