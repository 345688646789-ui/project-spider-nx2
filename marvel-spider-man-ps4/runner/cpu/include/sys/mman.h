// SPDX-License-Identifier: GPL-2.0-or-later
// bbcpu's interpreter uses only these access flags to request a guest stack.
// This check provides the stack from malloc; it does not call mmap or mprotect.
#ifndef BB_SWITCH_INTERP_MMAN_H
#define BB_SWITCH_INTERP_MMAN_H
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#endif
