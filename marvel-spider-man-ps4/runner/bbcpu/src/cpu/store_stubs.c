/* Guest stores of the recompiled library (BB_RECOMP_STORE_STUBS,
 * cpu_internal.h) as calls with their own convention: address in x14, value (or size) in x15;
 * the stub may change x14-x17, x30 and the flags and keeps every other register. A store
 * compiled as a C call made GCC save and reload the registers it keeps live around each of the
 * thousands of stores in a large generated function (and around the write-watch call, which
 * almost never runs); this way a store is one branch for the code around it.
 *
 *   bbcpu_st{1,2,4,8}    x86-ordered store (release), then the renderer's write watch
 *   bbcpu_st{1,2,4,8}r   the same without ordering (relax-functions.py's functions)
 *   bbcpu_note           the write watch only (vector stores: x15 = size)
 *
 * The fast path is the aligned store and a check of one page bit. Unaligned stores and page bits
 * that are set go to C after saving every register the C code may change (x0-x13, x18, x30 and
 * all of q0-q31). x16/x17 are free for linker veneers between the code and here. */
/* The C paths here are the plain ones, never the stubs themselves (that would recurse). */
#undef BB_RECOMP_STORE_STUBS
#undef BB_RECOMP_SPLIT_STORES
#undef BB_RECOMP_INLINE_LOADS
#include "cpu_internal.h"
#include <string.h>

/* The slow paths, in C (called from the stubs with every register saved). */
void bbcpu_store_slow(uint64_t address, uint64_t value, uint64_t size, uint64_t relaxed);
void bbcpu_store_slow(uint64_t address, uint64_t value, uint64_t size, uint64_t relaxed) {
#if defined(__aarch64__)
    if (!relaxed) bb_fence_store();
#else
    (void)relaxed;
#endif
    memcpy((void *)address, &value, (size_t)size);
    bb_note_store(address, size);
}
void bbcpu_note_slow(uint64_t address, uint64_t size);
void bbcpu_note_slow(uint64_t address, uint64_t size) { bb_note_store(address, size); }

#if defined(__aarch64__)
#ifdef __APPLE__
#define SYM(n) "_" #n
#define PAGE(n) "_" #n "@PAGE"
#define PAGEOFF(n) "_" #n "@PAGEOFF"
#define LOCAL(n) "L" #n
#else
#define SYM(n) #n
#define PAGE(n) #n
#define PAGEOFF(n) ":lo12:" #n
#define LOCAL(n) ".L" #n
#endif

__asm__(
    ".text\n"
    ".p2align 4\n"
    /* Both saving entries keep x0-x13, x18, x30 and q0-q31 (640 bytes) around a C call. */
    /* x14 = address, x15 = size: the page's bit is set (or the access crosses a page). */
    LOCAL(bbcpu_note_saving) ":\n"
    "  sub sp, sp, #640\n"
    "  stp x0, x1, [sp, #0]\n  stp x2, x3, [sp, #16]\n  stp x4, x5, [sp, #32]\n"
    "  stp x6, x7, [sp, #48]\n  stp x8, x9, [sp, #64]\n  stp x10, x11, [sp, #80]\n"
    "  stp x12, x13, [sp, #96]\n  stp x18, x30, [sp, #112]\n"
    "  stp q0, q1, [sp, #128]\n  stp q2, q3, [sp, #160]\n  stp q4, q5, [sp, #192]\n"
    "  stp q6, q7, [sp, #224]\n  stp q8, q9, [sp, #256]\n  stp q10, q11, [sp, #288]\n"
    "  stp q12, q13, [sp, #320]\n  stp q14, q15, [sp, #352]\n  stp q16, q17, [sp, #384]\n"
    "  stp q18, q19, [sp, #416]\n  stp q20, q21, [sp, #448]\n  stp q22, q23, [sp, #480]\n"
    "  stp q24, q25, [sp, #512]\n  stp q26, q27, [sp, #544]\n  stp q28, q29, [sp, #576]\n"
    "  stp q30, q31, [sp, #608]\n"
    "  mov x0, x14\n  mov x1, x15\n"
    "  bl " SYM(bbcpu_note_slow) "\n"
    "  b " LOCAL(bbcpu_restore_return) "\n"

    /* x14 = address, x15 = value, x16 = size, x17 = relaxed: an unaligned store. */
    LOCAL(bbcpu_store_saving) ":\n"
    "  sub sp, sp, #640\n"
    "  stp x0, x1, [sp, #0]\n  stp x2, x3, [sp, #16]\n  stp x4, x5, [sp, #32]\n"
    "  stp x6, x7, [sp, #48]\n  stp x8, x9, [sp, #64]\n  stp x10, x11, [sp, #80]\n"
    "  stp x12, x13, [sp, #96]\n  stp x18, x30, [sp, #112]\n"
    "  stp q0, q1, [sp, #128]\n  stp q2, q3, [sp, #160]\n  stp q4, q5, [sp, #192]\n"
    "  stp q6, q7, [sp, #224]\n  stp q8, q9, [sp, #256]\n  stp q10, q11, [sp, #288]\n"
    "  stp q12, q13, [sp, #320]\n  stp q14, q15, [sp, #352]\n  stp q16, q17, [sp, #384]\n"
    "  stp q18, q19, [sp, #416]\n  stp q20, q21, [sp, #448]\n  stp q22, q23, [sp, #480]\n"
    "  stp q24, q25, [sp, #512]\n  stp q26, q27, [sp, #544]\n  stp q28, q29, [sp, #576]\n"
    "  stp q30, q31, [sp, #608]\n"
    "  mov x0, x14\n  mov x1, x15\n  mov x2, x16\n  mov x3, x17\n"
    "  bl " SYM(bbcpu_store_slow) "\n"
    LOCAL(bbcpu_restore_return) ":\n"
    "  ldp x0, x1, [sp, #0]\n  ldp x2, x3, [sp, #16]\n  ldp x4, x5, [sp, #32]\n"
    "  ldp x6, x7, [sp, #48]\n  ldp x8, x9, [sp, #64]\n  ldp x10, x11, [sp, #80]\n"
    "  ldp x12, x13, [sp, #96]\n  ldp x18, x30, [sp, #112]\n"
    "  ldp q0, q1, [sp, #128]\n  ldp q2, q3, [sp, #160]\n  ldp q4, q5, [sp, #192]\n"
    "  ldp q6, q7, [sp, #224]\n  ldp q8, q9, [sp, #256]\n  ldp q10, q11, [sp, #288]\n"
    "  ldp q12, q13, [sp, #320]\n  ldp q14, q15, [sp, #352]\n  ldp q16, q17, [sp, #384]\n"
    "  ldp q18, q19, [sp, #416]\n  ldp q20, q21, [sp, #448]\n  ldp q22, q23, [sp, #480]\n"
    "  ldp q24, q25, [sp, #512]\n  ldp q26, q27, [sp, #544]\n  ldp q28, q29, [sp, #576]\n"
    "  ldp q30, q31, [sp, #608]\n"
    "  add sp, sp, #640\n"
    "  ret\n"

    /* The write watch for an access of x15 bytes at x14 that does not cross a page:
     * returns at once unless the page's bit is set. */
    /* Through the filter (cpu_internal.h): one load; a set bit goes to the exact check in C
     * (bbcpu_note_slow -> bb_note_store: the watch's bounds and table). */
    LOCAL(bbcpu_watch_page) ":\n"
    "  adrp x16, " PAGE(bbcpu_watch_filter) "\n"
    "  add x16, x16, " PAGEOFF(bbcpu_watch_filter) "\n"
    "  ubfx x17, x14, #18, #15\n"     /* the 64-page word in the 8 GiB window */
    "  ldr x16, [x16, x17, lsl #3]\n"
    "  lsr x17, x14, #12\n"           /* the page: lsr by a register uses its low 6 bits */
    "  lsr x16, x16, x17\n"
    "  tbnz x16, #0, " LOCAL(bbcpu_note_saving) "\n"
    "  ret\n"

    /* bbcpu_note: x14 = address, x15 = size (nonzero). */
    ".globl " SYM(bbcpu_note) "\n"
    SYM(bbcpu_note) ":\n"
    "  and x16, x14, #4095\n"
    "  add x16, x16, x15\n"
    "  cmp x16, #4096\n"
    "  b.hi " LOCAL(bbcpu_note_saving) "\n"
    "  b " LOCAL(bbcpu_watch_page) "\n"

#define STORE(name, insn, reg, mask, size, relaxed)                                     \
    ".globl " SYM(name) "\n"                                                            \
    SYM(name) ":\n"                                                                     \
    "  tst x14, #" #mask "\n"                                                           \
    "  b.ne 2f\n"                                                                       \
    "  " insn " " reg "15, [x14]\n"                                                     \
    "  mov x15, #" #size "\n"                                                           \
    "  b " LOCAL(bbcpu_watch_page) "\n"                                                   \
    "2: mov x16, #" #size "\n"                                                          \
    "  mov x17, #" #relaxed "\n"                                                        \
    "  b " LOCAL(bbcpu_store_saving) "\n"
#define STORE1(name, insn)                                                              \
    ".globl " SYM(name) "\n"                                                            \
    SYM(name) ":\n"                                                                     \
    "  " insn " w15, [x14]\n"                                                           \
    "  mov x15, #1\n"                                                                   \
    "  b " LOCAL(bbcpu_watch_page) "\n"
    /* A byte is never unaligned. */
    STORE1(bbcpu_st1, "stlrb")
    STORE1(bbcpu_st1r, "strb")
    STORE(bbcpu_st2, "stlrh", "w", 1, 2, 0)
    STORE(bbcpu_st4, "stlr", "w", 3, 4, 0)
    STORE(bbcpu_st8, "stlr", "x", 7, 8, 0)
    STORE(bbcpu_st2r, "strh", "w", 1, 2, 1)
    STORE(bbcpu_st4r, "str", "w", 3, 4, 1)
    STORE(bbcpu_st8r, "str", "x", 7, 8, 1)
#undef STORE
#undef STORE1
);
#endif
