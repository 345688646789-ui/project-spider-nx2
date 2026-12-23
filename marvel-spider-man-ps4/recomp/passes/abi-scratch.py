#!/usr/bin/env python3
"""Drops register copies the x86-64 calling convention makes dead. A `ret` stores every
register the function changed into c->r / c->v, and each call site reloads the ones read later,
so a caller-saved register a function only clobbers costs a store at the return and a load after
every call of it. Returns keep rax, rdx, rsp, the callee-saved registers and xmm0/xmm1 (the
return value registers); call sites drop r10, r11 and xmm8-xmm15, which carry no argument.
The reloads left unread are deleted by the compiler. Run on the generated C, last.

  python3 -I recomp/passes/abi-scratch.py GEN_DIR
"""
import re
import sys
from pathlib import Path

MARK = '/* scratch registers (recomp/abi-scratch.py) */'
RET = re.compile(r'^((?:L_[0-9a-f]+: )?\{ const uint64_t t = rc_lds\(r\[RSP\], 8\); r\[RSP\] \+= 8; )(.*)( c->rip = t; return; \})$')
RET_DROP = re.compile(r' c->r\[(?:1|6|7|8|9|10|11)\] = r\[(?:1|6|7|8|9|10|11)\];| c->v\[(?:[2-9]|1[0-5])\] = xmm_(?:[2-9]|1[0-5]);')
CALL = re.compile(r'^((?:L_[0-9a-f]+: )?\{ (?:extern RcFn d_[0-9a-f]+; |const uint64_t t = [^;]*; ))(.*?)( (?:if \(d_[0-9a-f]+\) \{|RC_ICALL\().*)$')
CALL_DROP = re.compile(r' c->r\[(?:10|11)\] = r\[(?:10|11)\];| c->v\[(?:[89]|1[0-5])\] = xmm_(?:[89]|1[0-5]);')


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    files = rets = calls = dropped = 0
    for path in sorted(Path(sys.argv[1]).glob('recomp*.c')):
        text = path.read_text()
        if MARK in text:
            raise SystemExit(f'{path.name}: already processed; run on a fresh copy')
        lines = text.split('\n')
        changed = False
        for i, line in enumerate(lines):
            m = RET.match(line)
            drop, count = RET_DROP, 'ret'
            if not m:
                m = CALL.match(line)
                drop, count = CALL_DROP, 'call'
                if not m:
                    continue
            body, n = drop.subn('', m.group(2))
            if not n:
                continue
            lines[i] = m.group(1) + body + m.group(3)
            dropped += n
            changed = True
            if count == 'ret':
                rets += 1
            else:
                calls += 1
        if changed:
            path.write_text(MARK + '\n' + '\n'.join(lines))
            files += 1
    print(f'abi scratch: {dropped} register copies dropped at {rets} returns and {calls} call sites ({files} files)')


if __name__ == '__main__':
    main()
