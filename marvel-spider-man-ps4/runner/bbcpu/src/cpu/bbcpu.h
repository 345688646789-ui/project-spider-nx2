/* bbcpu: runs a PS4 game's x86-64 code on an arm64 host (docs/ARCHITECTURE.md, docs/API.md). Guest memory is the
 * host's (identity-mapped); a guest call or jump to an address outside the guest code ranges is a
 * call of a host function (SysV arguments bridged to the host ABI). */
#ifndef BB_CPU_H
#define BB_CPU_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bbcpu is built on macOS (src/cpu, build.sh); elsewhere guest code runs natively. */
#if defined(__APPLE__)
#define BB_HAVE_BBCPU 1
#endif
#ifdef BB_HAVE_BBCPU

/* Whether guest code runs through bbcpu (BB_CPU=interp in x86-64 builds; always on arm64). */
int bbcpu_enabled(void);
/* The ranges holding guest code (the linked image); anything else is host code. */
void bbcpu_add_guest_code(uintptr_t start, size_t size);
/* Calls guest function `fn` on this thread with up to 6 integer arguments; returns rax. */
uint64_t bbcpu_call(uintptr_t fn, int count, const uint64_t *args);
/* Like bbcpu_call with SysV integer arguments (rdi rsi rdx rcx r8 r9) and vector ones (xmm0-7);
 * rax, rdx and xmm0, xmm1 back. */
void bbcpu_call_full(uintptr_t fn, const uint64_t gpr[6], const uint8_t xmm[8][16], uint64_t out_gpr[2],
                     uint8_t out_xmm[2][16]);
/* Native versions of game functions (bloodborne-recomp's docs/RECOMPILATION.md): a call of guest `address` runs host
 * function `fn` (SysV arguments bridged, like a host import). Set before guest code runs. */
void bbcpu_set_native(uint64_t address, const void *fn);
/* Called straight from recompiled code while *gate is 0: integer arguments and result only. */
void bbcpu_mark_fast_host(const void *fn);
/* The same for these signatures (F float, D double, I an integer or pointer, P a pointer). */
enum { BB_FAST_INT, BB_FAST_F_F, BB_FAST_F_FF, BB_FAST_F_FP, BB_FAST_F_FI, BB_FAST_LDIV, BB_FAST_D_DD,
       BB_FAST_D_DI };
void bbcpu_mark_fast_host_kind(const void *fn, int kind);
void bbcpu_set_fast_host_gate(const int *gate);
typedef void *(*BbHostEnter)(uintptr_t target, uintptr_t rip, uintptr_t sp);
typedef void (*BbHostLeave)(void *cookie);
/* Called after a host call with its target, first three arguments and the value
 * returned to the guest (rax); diagnostics only (the runner's save-data call trace). */
typedef void (*BbHostResult)(uintptr_t target, const uint64_t args[3], uint64_t rax);
void bbcpu_set_host_result_trace(BbHostResult fn);
/* Switch diagnostic: optional, bounded samples of guest block starts per thread. */
typedef void (*BbBlockTrace)(uint32_t epoch, uint64_t number, uintptr_t rip, uintptr_t sp);
void bbcpu_set_block_trace(BbBlockTrace trace);
void bbcpu_begin_block_trace(uint32_t epoch);
void bbcpu_set_host_trace(BbHostEnter enter, BbHostLeave leave, uintptr_t code_start, uintptr_t code_end);
/* Ends the recompiler's 10 s report thread (waits up to 1 s). */
void bbcpu_recomp_stop_report(void);
/* Probes (diagnostics): host function `fn` runs when guest code reaches `address`, with the
 * guest's registers (rax rcx rdx rbx rsp rbp rsi rdi r8-r15) and `tag`; the guest code then runs
 * as usual. Set before guest code runs. */
typedef void (*BbProbe)(const uint64_t regs[16], uint64_t address, uint32_t tag);
void bbcpu_set_probe(uint64_t address, BbProbe fn, uint32_t tag);
/* Guards: `enter` runs when guest code reaches `address` (a function's first instruction) and
 * returns a cookie; with a non-zero cookie, `leave(cookie)` runs when that call returns (its
 * return address is kept on a per-thread stack and the guest's slot holds BB_GUARD_RETURN until
 * then). Recompiled functions (BB_RECOMP_LIB) call each other directly: not guarded there. */
typedef uint64_t (*BbGuardEnter)(const uint64_t regs[16], uint32_t tag);
typedef void (*BbGuardLeave)(uint64_t cookie);
void bbcpu_set_guard(uint64_t address, BbGuardEnter enter, BbGuardLeave leave, uint32_t tag);
/* Active guards on this thread, filtered by owner; terminating diagnostics only. */
size_t bbcpu_guard_cookies(BbGuardLeave leave, uint64_t *cookies, size_t capacity);
/* BB_RECOMP_LIB: recompiled game functions replace the translated ones (recomp.c). */
void bbcpu_recomp_load(uint64_t image_base);
/* Code at [address, address + size) is rewritten while the game runs: the recompiled library
 * leaves the functions holding it to the translator. Set before bbcpu_recomp_load. */
void bbcpu_recomp_exclude(uint64_t address, size_t size);
/* Cheats switched while the game runs. Release: the recompiled functions over
 * [address, address + size) stop being used (the translator runs them, from the bytes as they are
 * then). Restore: each one whose bytes are as it was generated again is used again. Each returns
 * how many functions changed. */
size_t bbcpu_recomp_release(uint64_t address, size_t size);
size_t bbcpu_recomp_restore(uint64_t address, size_t size);
/* How many game functions the recompiled library replaced (0: none loaded). */
size_t bbcpu_recomp_functions(void);
/* Calls of the import stub `stub` (jmp [rip+x]) run the recompiled function at `to` while the
 * stub's pointer and each guard ({guest address, value it holds}, up to 3) are unchanged; otherwise
 * the import's own code. NEW: size 0 asks for 1, and a null result runs the import's own code.
 * DELETE: a null pointer returns at once. After bbcpu_recomp_load; 1: done. */
enum { BB_FORWARD_NEW, BB_FORWARD_DELETE };
int bbcpu_recomp_forward(uint64_t stub, uint64_t to, int kind, const uint64_t (*guards)[2], int guard_count);
/* Like bbcpu_call on a new guest stack [stack, stack + size) (thread entry, game entry). */
uint64_t bbcpu_call_on_stack(uintptr_t fn, int count, const uint64_t *args, void *stack,
                             size_t size);
/* The guest thread pointer (TCB, the guest's fs base) of this thread. */
void bbcpu_set_thread_pointer(uintptr_t tcb);
/* Optional diagnostic label for the calling thread. */
void bbcpu_set_thread_label(const char *name);
const char *bbcpu_get_thread_label(void);
/* The current rip of each thread with this label (up to max); for a sampling profiler. */
size_t bbcpu_thread_rips(const char *name, uint64_t *out, size_t max);
/* Calls fn with every thread's label, rip and rsp; returns how many. */
size_t bbcpu_thread_states(void (*fn)(const char *name, uint64_t rip, uint64_t rsp, void *arg), void *arg);
/* The guest's SSE and x87 control words (MXCSR, FCW) of this thread: get reads them (the defaults
 * before the thread ran guest code), set gives them to its guest code. A new thread starts with its
 * creator's, as FreeBSD's libthr does. */
void bbcpu_get_fp_control(uint32_t *mxcsr, uint16_t *fcw);
void bbcpu_set_fp_control(uint32_t mxcsr, uint16_t fcw);
/* Note a completed host memory write for opt-in JIT watch diagnostics. */
void bbcpu_watch_write(uintptr_t address, size_t size);
/* The GS displacement of the loader's rewritten `mov rax, fs:[0]` (relocation kind 3). */
void bbcpu_set_tls_displacement(uint32_t displacement);
/* Whether address is guest code. */
int bbcpu_is_guest(uintptr_t address);
/* Decoded code over [address, address + size) is dropped (guest code patched at run time). */
void bbcpu_invalidate(uintptr_t address, size_t size);
/* Block starts in [start, start + size) are counted (cheat code in the code page's tail);
 * bbcpu_probe_report prints and clears the counts, as offsets from label_base. */
void bbcpu_probe_range(uintptr_t start, size_t size, uintptr_t label_base);
void bbcpu_probe_report(void);
/* At rip (a block start inside the probe range) the word at [reg + word_at] and the 32-bit
 * words at [reg + first_at], [reg + second_at] are tallied for the probe report (reg: 0 rax ..
 * 7 rdi .. 15 r15), while the code's first 4 bytes there are code_head (little-endian). */
void bbcpu_probe_watch(uintptr_t rip, uintptr_t label_base, int reg, int word_at, int first_at,
                       int second_at, uint32_t code_head);

/* int3 in guest code (hooks patched into the game): the handler gets the guest's registers as
 * the hardware would after the int3 (rip past it), may change them, and returns 1 if it handled
 * the trap. */
typedef struct {
    uint64_t r[16]; /* rax rcx rdx rbx rsp rbp rsi rdi r8-r15 */
    uint64_t rip;
} BbGuestRegs;
/* Handlers are tried in the order they were set (at most four) until one handles the trap. */
void bbcpu_set_trap_handler(int (*handler)(BbGuestRegs *regs));
/* In a trap handler: the rest of the thread's guest state, readable and writable until the
 * handler returns (rflags, MXCSR, ymm0-15 as 32 bytes each). Returns 0 outside a handler. */
typedef struct {
    uint64_t *flags;
    uint32_t *mxcsr;
    uint8_t (*ymm)[32];
} BbTrapState;
int bbcpu_trap_state(BbTrapState *state);

/* The guest's time stamp counter (rdtsc) and its frequency: 1.6 GHz like the PS4's. */
uint64_t bbcpu_tsc(void);
#define BBCPU_TSC_HZ UINT64_C(1600000000)

/* A fault in translated code that only needs an unaligned access emulated (arm64): handled. */
int bbcpu_handle_alignment_fault(void *context);
/* Registers at a translated fault; rip is exact with BB_JIT_FAULT_MAP=1, otherwise zero.
 * Returns 0 outside translated code. Called only by a terminating fault handler. */
int bbcpu_fault_guest_regs(void *context, BbGuestRegs *regs);
/* Describes a fault in translated code (guest block and registers); 0 when not one. */
int bbcpu_describe_fault(void *context, char *out, size_t size);

/* Statistics and the guest location of this thread, for logs. */
uint64_t bbcpu_guest_rip(void);
/* In a host import called from guest code: the guest return address (the game's call site,
 * past its call), read at the guest stack pointer; 0 when not known. */
uint64_t bbcpu_import_return(void);
/* A return address read from the guest stack, as the guest's code left it: where the recompiled
 * library entered the translator, a frame's own address stands there instead of the caller's
 * (recomp.c), and this gives the caller's back. Any other value is returned as it is. */
uint64_t bbcpu_guest_return(uint64_t value);
void bbcpu_report(void);

/* Site overrides for translated code (the recompiled library's frame rate
 * sites, applied where the translator runs that code). At `address`, either `call` runs before
 * the instruction with the guest's registers and ymm registers and returns whether the
 * instruction runs after it, or the instruction's rip-relative operand at `operand_from` is read
 * at `operand_to` while *gate is nonzero (always when gate is NULL). Set before guest code runs. */
typedef struct {
    uint64_t address;
    int (*call)(uint64_t r[16], uint8_t (*ymm)[32]);
    const int *gate;
    uint64_t operand_from, operand_to;
} BbJitSite;
void bbcpu_jit_set_sites(const BbJitSite *sites, size_t count);

#else
static inline int bbcpu_enabled(void) { return 0; }
static inline int bbcpu_is_guest(uintptr_t address) { (void)address; return 0; }
static inline void bbcpu_add_guest_code(uintptr_t start, size_t size) { (void)start; (void)size; }
static inline void bbcpu_recomp_exclude(uint64_t address, size_t size) { (void)address; (void)size; }
static inline size_t bbcpu_recomp_release(uint64_t address, size_t size) { (void)address; (void)size; return 0; }
static inline size_t bbcpu_recomp_restore(uint64_t address, size_t size) { (void)address; (void)size; return 0; }
static inline void bbcpu_invalidate(uintptr_t address, size_t size) { (void)address; (void)size; }
static inline void bbcpu_probe_range(uintptr_t start, size_t size, uintptr_t label_base) {
    (void)start; (void)size; (void)label_base;
}
static inline void bbcpu_probe_report(void) {}
static inline void bbcpu_probe_watch(uintptr_t rip, uintptr_t label_base, int reg, int word_at,
                                     int first_at, int second_at, uint32_t code_head) {
    (void)rip; (void)label_base; (void)reg; (void)word_at; (void)first_at; (void)second_at;
    (void)code_head;
}
static inline uint64_t bbcpu_call(uintptr_t fn, int count, const uint64_t *args) {
    (void)fn; (void)count; (void)args; return 0;
}
static inline void bbcpu_set_thread_pointer(uintptr_t tcb) { (void)tcb; }
static inline void bbcpu_set_thread_label(const char *name) { (void)name; }
static inline size_t bbcpu_thread_rips(const char *name, uint64_t *out, size_t max) {
    (void)name; (void)out; (void)max; return 0;
}
static inline size_t bbcpu_thread_states(void (*fn)(const char *, uint64_t, uint64_t, void *), void *arg) {
    (void)fn; (void)arg; return 0;
}
static inline void bbcpu_get_fp_control(uint32_t *mxcsr, uint16_t *fcw) { *mxcsr = 0x1f80; *fcw = 0x37f; }
static inline void bbcpu_set_fp_control(uint32_t mxcsr, uint16_t fcw) { (void)mxcsr; (void)fcw; }
static inline void bbcpu_watch_write(uintptr_t address, size_t size) { (void)address; (void)size; }
static inline uint64_t bbcpu_tsc(void) { return 0; }
static inline uint64_t bbcpu_import_return(void) { return 0; }
static inline uint64_t bbcpu_guest_return(uint64_t value) { return value; }
static inline int bbcpu_handle_alignment_fault(void *context) { (void)context; return 0; }
static inline int bbcpu_describe_fault(void *context, char *out, size_t size) { (void)context; (void)out; (void)size; return 0; }
#define BBCPU_TSC_HZ UINT64_C(1600000000)
typedef struct { uint64_t r[16]; uint64_t rip; } BbGuestRegs;
static inline int bbcpu_fault_guest_regs(void *context, BbGuestRegs *regs) { (void)context; (void)regs; return 0; }
static inline void bbcpu_set_trap_handler(int (*handler)(BbGuestRegs *regs)) { (void)handler; }
typedef struct { uint64_t *flags; uint32_t *mxcsr; uint8_t (*ymm)[32]; } BbTrapState;
static inline int bbcpu_trap_state(BbTrapState *state) { (void)state; return 0; }
#endif

/* Convenience for host code calling guest function pointers. */
static inline uint64_t bb_guest_call0(const void *fn) { return bbcpu_call((uintptr_t)fn, 0, NULL); }
static inline uint64_t bb_guest_call1(const void *fn, uint64_t a) {
    return bbcpu_call((uintptr_t)fn, 1, &a);
}
static inline uint64_t bb_guest_call2(const void *fn, uint64_t a, uint64_t b) {
    const uint64_t args[2] = {a, b};
    return bbcpu_call((uintptr_t)fn, 2, args);
}
static inline uint64_t bb_guest_call3(const void *fn, uint64_t a, uint64_t b, uint64_t c) {
    const uint64_t args[3] = {a, b, c};
    return bbcpu_call((uintptr_t)fn, 3, args);
}
static inline uint64_t bb_guest_call4(const void *fn, uint64_t a, uint64_t b, uint64_t c,
                                      uint64_t d) {
    const uint64_t args[4] = {a, b, c, d};
    return bbcpu_call((uintptr_t)fn, 4, args);
}
static inline uint64_t bb_guest_call5(const void *fn, uint64_t a, uint64_t b, uint64_t c,
                                      uint64_t d, uint64_t e) {
    const uint64_t args[5] = {a, b, c, d, e};
    return bbcpu_call((uintptr_t)fn, 5, args);
}

#ifdef __cplusplus
}
#endif
#endif
