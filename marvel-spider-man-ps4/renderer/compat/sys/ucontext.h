// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-switch: signal context types for code that reads them in fault handlers. Switch
// delivers no POSIX signals, so those handlers never run; the layout only has to compile.
// Fields follow Linux (aarch64 regs/pc plus x86-64 gregs/REG_* used by the runtime's macros).
#pragma once
#include <stdint.h>
#include <signal.h>
enum {
    REG_R8 = 0, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15, REG_RDI, REG_RSI,
    REG_RBP, REG_RBX, REG_RDX, REG_RAX, REG_RCX, REG_RSP, REG_RIP, REG_EFL, REG_CSGSFS, REG_ERR,
    REG_TRAPNO, REG_OLDMASK, REG_CR2
};
typedef struct {
    uint64_t fault_address;
    uint64_t regs[31];
    uint64_t sp, pc, pstate;
    long long gregs[23];
    void *fpregs;
} mcontext_t;
typedef struct ucontext {
    unsigned long uc_flags;
    struct ucontext *uc_link;
    mcontext_t uc_mcontext;
} ucontext_t;
