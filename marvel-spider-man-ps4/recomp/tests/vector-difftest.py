#!/usr/bin/env python3
"""Differential test of vector-types.py and -DBB_RECOMP_VECTOR_TYPES. Takes the generated
code's register-only vector statements (no guest memory, calls or jumps), runs each on random xmm
and general register values in two builds of the same harness (the original text with BbVec as
arrays; the rewritten text with BbVec as GCC vector types) and compares every output bit.

The harness is game-derived (it holds generated statements): it stays in OUT_DIR, which must be a
scratch directory, and is never committed or shared.

  python3 -I recomp/tests/vector-difftest.py GEN_DIR OUT_DIR [COUNT [FIRST]]
"""
import random
import re
import subprocess
import sys
from pathlib import Path

here = Path(__file__).resolve().parent.parent / 'passes'
root = here.parent.parent
import importlib.util
spec = importlib.util.spec_from_file_location('vector_types', here / 'vector-types.py')
vector_types = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vector_types)
# --halves compares the original against vector-halves.py's statements (BB_RECOMP_VECTOR_HALVES).
spec = importlib.util.spec_from_file_location('vector_halves', here / 'vector-halves.py')
vector_halves = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vector_halves)
HALVES = '--halves' in sys.argv
if HALVES:
    sys.argv.remove('--halves')
# --pack also runs vector-pack.py's rewrite after vector-halves.py's (needs --halves).
spec = importlib.util.spec_from_file_location('vector_pack', here / 'vector-pack.py')
vector_pack = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vector_pack)
PACK = '--pack' in sys.argv
if PACK:
    sys.argv.remove('--pack')

BBCPU = root / 'runner' / 'bbcpu' / 'src'
ZYDIS = root / 'third_party' / 'zydis' / 'include'
ZYCORE = root / 'third_party' / 'zydis' / 'dependencies' / 'zycore' / 'include'
# Anything that touches guest memory, the CPU state beyond the flags, or control flow.
BANNED = re.compile(r'rc_ld|rc_st\b|rc_st_|rc_lds|rc_sts|rc_cas|rc->|goto|return|c->r\[|c->v\[|c->rip|B \+|bb_|rc_tsc')
# Vector loads and stores whose every address is a small offset from one register: the harness
# points every register at a scratch buffer (MEM below) and compares it too.
VMEM = re.compile(r'rc_v(?:ld|st)(?:_relaxed)?\(')
ADDR = re.compile(r'rc_v(?:ld|st)(?:_relaxed)?\(\((0x[0-9a-f]+)ull \+ r\[\d+\]\),')


def statements(gen_dir, limit):
    seen = set()
    for f in sorted(Path(gen_dir).glob('recomp_*.c')):
        for line in f.read_text().splitlines():
            line = re.sub(r'^L_[0-9a-f]+: ', '', line.strip())
            if not line.startswith('{') or 'xmm[' not in line or BANNED.search(line):
                continue
            mem = len(VMEM.findall(line))
            if mem and (len(ADDR.findall(line)) != mem or any(int(k, 16) > 0x700 for k in ADDR.findall(line))):
                continue
            if line not in seen:
                seen.add(line)
    picked = sorted(seen)
    random.Random(50).shuffle(picked)
    return picked[:limit]


def harness(stmts, halves=False):
    out = ['#include "recomp/rc.h"', '#include <stdio.h>', '#include <stdlib.h>', '',
           '_Atomic(uint64_t) *volatile bbcpu_write_watch; uint64_t bbcpu_write_watch_lo, bbcpu_write_watch_hi;',
           'void bbcpu_write_watch_hit(uint64_t address, uint64_t size) { (void)address; (void)size; }',
           'typedef struct { uint8_t x[16][32]; uint64_t r[16]; uint64_t flags; uint8_t mem[4096]; } State;']
    for k, s in enumerate(stmts):
        out.append(f'__attribute__((noinline)) static void t{k}(State *st) {{')
        out.append('    BbCpu cpu; BbCpu *c = &cpu; memset(&cpu, 0, sizeof(cpu)); c->flags = st->flags;')
        out.append('    uint64_t r[16]; memcpy(r, st->r, sizeof(r));')
        if VMEM.search(s):  # every register at the buffer (+0x800: offsets up to 0x700, 32 bytes)
            out.append('    for (int i = 0; i < 16; ++i) r[i] = (uint64_t)(uintptr_t)(st->mem + 0x800);')
        out.append('    BbVec xmm[16];')
        out += [f'    memcpy(&xmm[{i}], st->x[{i}], 32);' for i in range(16)]
        out.append('    int fk = FK_CPU, fz = 8, fcf = 0; uint64_t fa = 0, fb = 0, fr = 0, dn = 0;')
        out.append('    (void)fk; (void)fz; (void)fcf; (void)fa; (void)fb; (void)fr; (void)dn;')
        if halves:
            from collections import Counter
            s = vector_halves.rewrite_line(vector_types.rewrite(s), Counter())
            if PACK:
                s = vector_pack.rewrite_line(s, Counter())
        out.append('    ' + s)
        out += [f'    memcpy(st->x[{i}], &xmm[{i}], 32);' for i in range(16)]
        if VMEM.search(s):  # registers relative to the buffer: its address changes every run
            out.append('    for (int i = 0; i < 16; ++i) r[i] -= (uint64_t)(uintptr_t)(st->mem + 0x800);')
        out.append('    memcpy(st->r, r, sizeof(r)); st->flags = c->flags;')
        out.append('}')
    out.append('static void (*const tests[])(State *) = {' + ', '.join(f't{k}' for k in range(len(stmts))) + '};')
    out.append('''static State st; /* static: 4.7 KB a statement round */
int main(int argc, char **argv) {
    const unsigned rounds = argc > 1 ? (unsigned)atoi(argv[1]) : 8;
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    for (unsigned k = 0; k < sizeof(tests) / sizeof(tests[0]); ++k)
        for (unsigned n = 0; n < rounds; ++n) {
            uint8_t *bytes = (uint8_t *)&st;
            for (size_t i = 0; i < sizeof(st); ++i) {
                seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
                bytes[i] = (uint8_t)seed;
            }
            /* Some rounds with ordinary floats and doubles rather than random bit patterns. */
            if (n % 2) for (int x = 0; x < 16; ++x) for (int l = 0; l < 8; ++l) {
                float f = (float)((int)(seed >> (l * 4)) % 2000 - 1000) / 7.0f;
                memcpy(st.x[x] + l * 4, &f, 4);
            }
            tests[k](&st);
            fwrite(&st, sizeof(st), 1, stdout);
        }
    return 0;
}''')
    return '\n'.join(out) + '\n'


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    gen, out = Path(sys.argv[1]), Path(sys.argv[2])
    limit = int(sys.argv[3]) if len(sys.argv) > 3 else 1 << 30
    out.mkdir(parents=True, exist_ok=True)
    offset = int(sys.argv[4]) if len(sys.argv) > 4 else 0
    stmts = statements(gen, 1 << 30)[offset:offset + limit]
    text = harness(stmts)
    (out / 'old.c').write_text(text)
    (out / 'new.c').write_text(vector_types.rewrite(harness(stmts, HALVES)))
    flags = ['-O2', '-w', '-ffp-contract=off', '-fno-strict-aliasing', '-DZYDIS_STATIC_BUILD',
             f'-I{BBCPU}', f'-I{ZYDIS}', f'-I{ZYCORE}', '-DZYCORE_STATIC_BUILD', '-DBB_RECOMP_INLINE_FLAGS', '-DBB_RECOMP_INLINE_LOADS']
    new_flags = ['-DBB_RECOMP_VECTOR_TYPES'] + (['-DBB_RECOMP_VECTOR_HALVES'] if HALVES else [])
    for name, extra in (('old', []), ('new', new_flags)):
        r = subprocess.run(['cc', *flags, *extra, str(out / f'{name}.c'), '-o', str(out / name)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stderr[-3000:])
            raise SystemExit(f'{name} build failed')
    a = subprocess.run([str(out / 'old')], capture_output=True).stdout
    b = subprocess.run([str(out / 'new')], capture_output=True).stdout
    size = 16 * 32 + 16 * 8 + 8 + 4096
    rounds = 8
    assert len(a) == len(b) == size * rounds * len(stmts), (len(a), len(b))
    bad = []
    for k in range(len(stmts)):
        chunk = slice(k * size * rounds, (k + 1) * size * rounds)
        if a[chunk] != b[chunk]:
            bad.append(k)
    print(f'{len(stmts)} distinct register-only vector statements, {rounds} random states each: '
          f'{len(bad)} differ')
    for k in bad[:10]:
        print('  DIFFERS: statement', k, '(see', out / 'old.c', 'function t%d)' % k)
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
