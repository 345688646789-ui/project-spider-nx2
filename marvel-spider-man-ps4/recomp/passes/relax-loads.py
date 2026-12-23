#!/usr/bin/env python3
"""Plain loads in the hottest recompiled functions that do no synchronization of their own.

Every heap load of the generated code is a load-acquire (x86 orders loads after loads) with an
alignment test in front of it (ldapr faults on an unaligned address); in a host profile of the
main thread over a third of the game code's samples sit on an ldapr or the instruction after
one. Stores keep their order (store-release and the write watch, inline here as
inline-stores.py does), so a thread publishing data still publishes it in order; a reader is
ordered by the acquire of whatever it synchronized with (the job system's waits, locks, atomics),
and those functions keep their acquire loads:

    #define rc_ld rc_ld_relaxed / rc_st rc_st_inl / rc_vst rc_vst_inl
    <the function>
    #undef ...

Atomics (rc_cas, xchg) are sequentially consistent and fences stay fences, so no load moves across
them. Left alone: any function with pause, a loop whose guest heap accesses all use addresses the
loop does not change (a wait on a flag, with or without a call in it), or a name in
annotations/functions.tsv with a word that says it synchronizes. Those still get the inline store
checks (#define rc_st rc_st_inl / rc_vst rc_vst_inl), which change no ordering. Run last (after
indirect-calls.py) on a fresh copy of its output.

  python3 -I recomp/passes/relax-loads.py [--all] GEN_DIR LIST [ANNOTATIONS]   (LIST: image offsets, 0x...)

--all: every other function too, loads only (its stores unchanged), unless it waits, pauses,
has a synchronizing name, or uses an atomic or a fence of its own.
"""
import re
import sys
from pathlib import Path

MARK = '/* relaxed loads (recomp/relax-loads.py) */'
STORES = '/* inline stores (recomp/relax-loads.py) */'
LOADS = '/* relaxed loads only (recomp/relax-loads.py --all) */'
ATOMIC = ('rc_cas(', '__atomic_', 'rc_mfence(', 'rc_lfence(', 'rc_sfence(')
HEADER = re.compile(r'^__attribute__\(\(visibility\("hidden"\)\)\) void f_([0-9a-f]+)\(BbCpu \*c\) \{$')
FORBIDDEN = ('rc_pause(',)
SYNC_WORDS = {'lock', 'locks', 'unlock', 'mutex', 'atomic', 'atomics', 'spin', 'spinlock', 'sema', 'semaphore',
              'signal', 'signals', 'event', 'events', 'queue', 'deque', 'job', 'jobs', 'thread', 'threads', 'wait',
              'waits', 'sync', 'interlock', 'interlocked', 'cond', 'condition', 'fiber', 'task', 'tasks', 'fence',
              'barrier', 'critical'}
# Reviewed: game event flags, GPU resource states and command-buffer writers, thread-local lookups.
NOT_SYNC = ('CG::ResourceSyncContext::', 'CGResourceSyncContext_gnm::', 'Gnm::DrawCommandBuffer::',
            'Gnm::ConstantCommandBuffer::', 'Sprj::EventFlagManager::', 'Sprj::World::updateEventRegions',
            'DL::threadContext', 'DL::TemporaryHeap::getForThread')
# The job system's run-and-wait and its queue pops, the game's light mutex lock and unlock.
NEVER = {'21b8710', '21b9980', 'e47b60', 'e47d20', '207ee90', '207f070'}
LABEL = re.compile(r'^(L_[0-9a-f]+):')
GOTO = re.compile(r'goto (L_[0-9a-f]+);')
REG = re.compile(r'r\[(\w+)\]')
WRITE = re.compile(r'(?<![>\w])r\[(\w+)\]\s*(?:=(?!=)|\+=|-=|\+\+|--)')


def synchronizes(name):
    if name.startswith(NOT_SYNC):
        return False
    words = re.findall(r'[A-Z]+(?=[A-Z][a-z])|[A-Z]?[a-z]+|[A-Z]+', name)
    return any(w.lower() in SYNC_WORDS for w in words)


def access_addresses(line):
    """The address expressions of the guest heap accesses on one line of generated C."""
    out = []
    for m in re.finditer(r'\brc_v?(?:ld|st)\(', line):
        k, depth = m.end(), 1
        start = k
        while k < len(line) and depth:
            if line[k] == '(':
                depth += 1
            elif line[k] == ')':
                depth -= 1
            elif line[k] == ',' and depth == 1:
                break
            k += 1
        arg = line[start:k].strip()
        if re.fullmatch(r'\w+', arg) and not arg.startswith('0x'):
            d = re.search(r'\b' + arg + r'\s*=\s*(\(.*?\));', line[:m.start()])
            arg = d.group(1) if d else arg
        out.append(arg)
    return out


def polls(loop):
    """True when the loop reads the heap and every heap access in it uses an address the loop does
    not change."""
    written = set()
    for line in loop:
        written.update(WRITE.findall(line))
    if not any(re.search(r'\brc_v?ld\(', line) for line in loop):
        return False
    addresses = [a for line in loop for a in access_addresses(line)]
    for a in addresses:
        regs = set(REG.findall(a))
        if re.search(r'\b(?!0x)[a-z_]\w*\b', REG.sub('', a).replace('ull', '')):
            return False  # a temporary the line computed: treat as moving
        if regs & written:
            return False
    return True


def unsafe(body):
    text = '\n'.join(body)
    for token in FORBIDDEN:
        if token in text:
            return token
    labels = {}
    for k, line in enumerate(body):
        m = LABEL.match(line)
        if m:
            labels[m.group(1)] = k
    for k, line in enumerate(body):
        if line.startswith('    case 0x'):
            continue  # the indirect-jump dispatch table
        for target in GOTO.findall(line):
            start = labels.get(target)
            if start is None or start > k:
                continue
            if polls(body[start:k + 1]):
                return 'polling loop'
    return None


def main():
    args = sys.argv[1:]
    everything = args[:1] == ['--all']
    if everything:
        args = args[1:]
    if len(args) not in (2, 3):
        raise SystemExit(__doc__)
    gen, listing = Path(args[0]), Path(args[1])
    wanted = {format(int(w, 16), 'x') for w in listing.read_text().split() if w.strip()}
    names = {}
    if len(args) == 3:
        for line in Path(args[2]).read_text().split('\n'):
            p = line.split('\t')
            if len(p) >= 2 and p[0].startswith('0x'):
                names[format(int(p[0], 16), 'x')] = p[1]
    skipped, relaxed, files = {}, set(), 0
    others, others_skipped = 0, {}
    for path in sorted(gen.glob('recomp*.c')):
        lines = path.read_text().split('\n')
        out, changed, i = [], False, 0
        while i < len(lines):
            m = HEADER.match(lines[i])
            if not m or (m.group(1) not in wanted and not everything):
                out.append(lines[i])
                i += 1
                continue
            f = m.group(1)
            j = i
            while j < len(lines) and lines[j] != '}':
                j += 1
            body = lines[i:j + 1]
            if out and out[-1] in (MARK, STORES, LOADS):
                raise SystemExit(f'{path.name}: already processed; run on a fresh copy')
            if f not in wanted:
                text = '\n'.join(body)
                why = ('listed' if f in NEVER else 'name' if synchronizes(names.get(f, '')) else
                       'atomic' if any(a in text for a in ATOMIC) else
                       None if 'rc_ld(' not in text else unsafe(body))
                if 'rc_ld(' not in text and not why:
                    why = 'no loads'
                if why:
                    others_skipped[why] = others_skipped.get(why, 0) + 1
                    out += body
                else:
                    out += ['#define rc_ld rc_ld_relaxed', LOADS] + body + ['#undef rc_ld']
                    others += 1
                    changed = True
                i = j + 1
                continue
            if out and out[-1] in (MARK, STORES):
                raise SystemExit(f'{path.name}: already processed; run on a fresh copy')
            why = 'listed' if f in NEVER else ('name' if synchronizes(names.get(f, '')) else unsafe(body))
            if why:
                skipped[f] = why
                out += ['#define rc_st rc_st_inl', '#define rc_vst rc_vst_inl', STORES]
                out += body
                out += ['#undef rc_vst', '#undef rc_st']
            else:
                out += ['#define rc_ld rc_ld_relaxed', '#define rc_st rc_st_inl', '#define rc_vst rc_vst_inl', MARK]
                out += body
                out += ['#undef rc_vst', '#undef rc_st', '#undef rc_ld']
                relaxed.add(f)
            changed = True
            i = j + 1
        if changed:
            path.write_text('\n'.join(out))
            files += 1
    reasons = {}
    for why in skipped.values():
        reasons[why] = reasons.get(why, 0) + 1
    print(f'relaxed loads: {len(relaxed)} of {len(wanted)} functions in {files} files; left alone: '
          + ', '.join(f'{n} {w}' for w, n in sorted(reasons.items(), key=lambda x: -x[1])))
    if everything:
        print(f'relaxed loads only: {others} other functions; left alone: '
              + ', '.join(f'{n} {w}' for w, n in sorted(others_skipped.items(), key=lambda x: -x[1])))


if __name__ == '__main__':
    main()
