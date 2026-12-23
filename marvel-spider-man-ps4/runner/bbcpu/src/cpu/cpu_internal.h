/* bbcpu internals: guest state, decoded instructions, helpers shared by the interpreter parts. */
#ifndef BB_CPU_INTERNAL_H
#define BB_CPU_INTERNAL_H
#include "bbcpu.h"
#include <Zydis/Zydis.h>
#include <setjmp.h>
#include <stdint.h>
#include <string.h>

/* General registers in x86 encoding order. */
enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
/* RFLAGS bits. */
enum {
    F_CF = 1u << 0, F_PF = 1u << 2, F_AF = 1u << 4, F_ZF = 1u << 6, F_SF = 1u << 7,
    F_DF = 1u << 10, F_OF = 1u << 11,
    F_ARITH = F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF,
};

/* The interpreter's view of a vector register (and the recompiled library's for statements
 * vector-halves.py leaves as they were): a union of arrays. */
typedef union {
    uint8_t b[32];
    int8_t sb[32];
    uint16_t w[16];
    int16_t sw[16];
    uint32_t d[8];
    int32_t sd[8];
    uint64_t q[4];
    int64_t sq[4];
    float f[8];
    double fd[4];
} BbVecA;
_Static_assert(sizeof(BbVecA) == 32 && _Alignof(BbVecA) == 8, "BbVecA layout");
#if defined(BB_RECOMP_VECTOR_HALVES)
/* The recompiled library's view as two 16-byte halves, each a union of 16-byte GCC vector types:
 * GCC keeps a half in one NEON register, where it would keep a 32-byte vector in general
 * registers and the stack. The generated code's lanes are constants by then
 * (recomp/vector-halves.py): a.f[5] is RC_GET(a.hi, f, 1). Same 32 bytes as BbVecA; BbCpu's v[]
 * stays at offset 144 (asserted below). */
#define BB_HT(t) t __attribute__((vector_size(16), may_alias))
typedef BB_HT(uint8_t) BbH16qu; typedef BB_HT(int8_t) BbH16qs;
typedef BB_HT(uint16_t) BbH8hu; typedef BB_HT(int16_t) BbH8hs;
typedef BB_HT(uint32_t) BbH4su; typedef BB_HT(int32_t) BbH4ss;
typedef BB_HT(uint64_t) BbH2du; typedef BB_HT(int64_t) BbH2ds;
typedef BB_HT(float) BbH4sf; typedef BB_HT(double) BbH2df;
#undef BB_HT
/* One vector type, not a union of them: GCC gives a union of vector types an integer mode and
 * keeps it in two general registers. Lanes are read and written through casts (RC_GET/RC_SET,
 * rc.h), which stay in the NEON register. */
typedef BbH16qu BbH;
typedef struct {
    BbH lo, hi;
} BbVec;
_Static_assert(sizeof(BbVec) == 32, "BbVec is shared by both views");
#elif defined(BB_RECOMP_VECTOR_TYPES)
/* The recompiled library's view of a vector register: the same 32 bytes and 8-byte alignment as
 * below (BbCpu is shared with the interpreter), but GCC vector types, which it keeps in NEON
 * registers (a union of arrays is memory to GCC). Lanes are still read and written as a.f[i].
 * BB_RECOMP_VECTOR_ALIGN (8, or 16): BbCpu's v[] is at offset 144 either way (asserted below), so
 * the interpreter's view of it is unchanged. */
#ifndef BB_RECOMP_VECTOR_ALIGN
#define BB_RECOMP_VECTOR_ALIGN 8
#endif
#define BB_VT(t, n) t __attribute__((vector_size(32), aligned(BB_RECOMP_VECTOR_ALIGN), may_alias))
typedef BB_VT(uint8_t, 32) BbV32qu; typedef BB_VT(int8_t, 32) BbV32qs;
typedef BB_VT(uint16_t, 16) BbV16hu; typedef BB_VT(int16_t, 16) BbV16hs;
typedef BB_VT(uint32_t, 8) BbV8su; typedef BB_VT(int32_t, 8) BbV8ss;
typedef BB_VT(uint64_t, 4) BbV4du; typedef BB_VT(int64_t, 4) BbV4ds;
typedef BB_VT(float, 8) BbV8sf; typedef BB_VT(double, 4) BbV4df;
#undef BB_VT
typedef union __attribute__((aligned(BB_RECOMP_VECTOR_ALIGN))) {
    BbV32qu b;
    BbV32qs sb;
    BbV16hu w;
    BbV16hs sw;
    BbV8su d;
    BbV8ss sd;
    BbV4du q;
    BbV4ds sq;
    BbV8sf f;
    BbV4df fd;
} BbVec;
#else
typedef BbVecA BbVec;
#endif
#if defined(BB_RECOMP_VECTOR_HALVES)
#elif defined(BB_RECOMP_VECTOR_TYPES)
_Static_assert(sizeof(BbVec) == 32 && _Alignof(BbVec) == BB_RECOMP_VECTOR_ALIGN, "BbVec is shared by both views");
#else
_Static_assert(sizeof(BbVec) == 32 && _Alignof(BbVec) == 8, "BbVec is shared by both views");
#endif

enum { WATCH_RECORDS = 64 };
typedef struct { uint64_t tick, rip, address, value, sequence, reserved[3]; } BbWatchRecord;
_Static_assert(sizeof(BbWatchRecord) == 64 && WATCH_RECORDS == 64, "JIT watch ring addressing");
typedef struct BbWatch {
    uint64_t count;
    BbWatchRecord records[WATCH_RECORDS];
    struct BbWatch *next;
    char name[32];
} BbWatch;
void bbcpu_watch_dump(void);

typedef struct BbCpu {
    uint64_t r[16];
    uint64_t rip;
    uint64_t flags;
    BbVec v[16];
    uint32_t mxcsr;
    uint64_t fs_base, gs_base;
    /* GS-relative slot the loader's rewritten TLS loads read: gs_base + displacement = &tcb. */
    uint64_t tcb;
    /* x87: values as doubles (the game uses x87 for few, plain computations). */
    double st[8];
    int top;
    uint16_t fcw, fsw;
    /* Nesting of host -> guest calls on this thread. */
    int depth;
    /* The guest stack's end (stack arguments of host calls are copied up to it). */
    uint64_t stack_top;
    /* JIT flag state (jit_arm64.c): bits 31-28 NZCV with C = !CF, the other bits RFLAGS's;
     * PF and AF from the last result (low byte parity) and its operands' xor (bit 4). */
    uint64_t jf_flags, jf_res, jf_ab;
    /* JIT: the direct branch of the block exit just taken (patched to the next block's code), and
     * this thread's indirect branch cache (guest rip -> translated code). */
    uint64_t jit_link;
    struct BbJitCacheEntry *jit_cache;
    uint64_t instructions;
    BbWatch *watch; /* allocated only for BB_JIT_WATCH diagnostics */
    /* Calls of recompiled functions not yet added to bbcpu_recomp_calls (trace.h). Last: libraries
     * built before it read the fields above at the same offsets. */
    uint32_t recomp_pending;
    /* Host calls not yet added to the shared count (recomp.c), here rather than in TLS. */
    uint32_t host_pending;
} BbCpu;
_Static_assert(__builtin_offsetof(BbCpu, v) == 144 && __builtin_offsetof(BbCpu, mxcsr) == 656,
               "BbCpu layout shared by the interpreter and the recompiled library");
/* This thread's guest CPU (NULL before it first runs guest code). */
BbCpu *bbcpu_tls_cpu(void);

/* Operand of a decoded instruction (compact copy of Zydis's). */
enum { OP_NONE, OP_REG, OP_MEM, OP_IMM, OP_AGEN };
enum { RK_GPR, RK_VEC, RK_X87, RK_OTHER };
typedef struct {
    uint8_t type;
    uint8_t size;      /* bytes */
    uint8_t kind;      /* register kind */
    uint8_t reg;       /* GPR 0-15, vector 0-15, x87 0-7 */
    uint8_t high8;     /* AH, CH, DH, BH */
    uint8_t base, index, scale; /* memory: 0xff = none, base 0xfe = rip */
    uint8_t segment;   /* 0 none, 1 fs, 2 gs */
    int64_t disp;      /* memory displacement or immediate */
} BbOp;

typedef struct BbInsn {
    uint16_t mnemonic;    /* ZydisMnemonic */
    uint8_t length;
    uint8_t count;        /* visible operands */
    uint8_t opsize;       /* operand width, bytes */
    uint8_t vex;          /* VEX/EVEX encoded */
    uint8_t vl;           /* vector length, bytes (VEX) */
    uint8_t lock, rep, repne;
    uint8_t branch;       /* ends a block */
    uint8_t site;         /* has a site override (bbcpu_site_at) */
    uint16_t freads;      /* arithmetic flags read (RFLAGS bits) */
    uint16_t fwrites;     /* arithmetic flags written, defined or not */
    BbOp op[5];
} BbInsn;

/* A decoded run of instructions ending at a branch (or a size cap). */
typedef struct BbBlock {
    uint64_t start;
    void *jit_code;        /* arm64 translation (jit_arm64.c), or null */
    uint8_t jit_failed;    /* its first instruction is interpreted */
    uint8_t jit_retired;   /* unlinked by bbcpu_invalidate (bbcpu_jit_retire) */
    uint32_t count;
    struct BbBlock *next;  /* hash chain */
    BbInsn insn[];
} BbBlock;

/* A block bbcpu_invalidate unlinked: its translation sends its callers to the dispatcher. */
void bbcpu_jit_retire(BbBlock *block);

/* Stops guest execution of the current thread with a message (an unsupported instruction). */
_Noreturn void bbcpu_fatal(BbCpu *cpu, const BbInsn *in, const char *what);
/* An int3's trap handlers for `cpu` (regs: its registers, rip past the int3); 0: none took it. */
int bbcpu_trap(BbCpu *cpu, BbGuestRegs *regs);
/* Host function call bridge (hostcall_<arch>.S): integer args, then 16-byte vector args. */
typedef struct {
    uint64_t gpr[8];      /* rdi rsi rdx rcx r8 r9, then the first two stack slots */
    uint64_t stack[16];   /* the guest's stack arguments */
    BbVec xmm[8];         /* low 16 bytes used */
    uint64_t rax, rdx;
    BbVec xmm0, xmm1;
} BbHostArgs;
void bbcpu_hostcall(const void *fn, BbHostArgs *args);

/* Decode cache. */
const BbBlock *bbcpu_block(uint64_t rip);
int bbcpu_is_guest_code(uint64_t address);

/* Interpreter: runs from cpu->rip until rip == stop (the sentinel return address). */
void bbcpu_run(BbCpu *cpu, uint64_t stop);
/* Called by bbcpu_run when the guest reaches host code other than `stop` (recomp.c: the return
 * address of an outer frame of the runtime, after a longjmp or an exception; it does not return
 * then). NULL: none. */
extern void (*bbcpu_return_hook)(BbCpu *cpu);
/* Executes one instruction at cpu->rip; returns the next rip (interp.c). */
uint64_t bbcpu_step(BbCpu *cpu, const BbInsn *in);
/* A host function reached at cpu->rip with its return address on the guest stack (interp.c). */
void bbcpu_call_host_at_rip(BbCpu *cpu);
void bbcpu_host_boundary(uint64_t target, uint64_t rip, uint64_t sp);
BbBlock *bbcpu_block_uncached(uint64_t rip); /* decode.c: the caller frees it */
/* JIT (jit_arm64.c, arm64 hosts): runs like bbcpu_run; 0 when unavailable (BB_JIT=0). */
int bbcpu_jit_run(BbCpu *cpu, uint64_t stop);
/* The guest TSC as virtual counter * num / den (arm64; interp.c). */
void bbcpu_tsc_scale(uint64_t *num, uint64_t *den);
/* Whether the JIT translates the instruction itself (not through the interpreter). */
int bbcpu_jit_translates(const BbInsn *in, uint64_t rip);
/* Vector and x87 instructions (interp_vec.c, interp_x87.c); return 0 when not theirs. */
int bbcpu_exec_vec(BbCpu *cpu, const BbInsn *in);
int bbcpu_exec_x87(BbCpu *cpu, const BbInsn *in);

/* Operand helpers (interp.c). */
uint64_t bbcpu_addr(BbCpu *cpu, const BbInsn *in, const BbOp *op);
uint64_t bbcpu_read(BbCpu *cpu, const BbInsn *in, const BbOp *op);
void bbcpu_write(BbCpu *cpu, const BbInsn *in, const BbOp *op, uint64_t value);

/* Guest memory accesses. x86 orders stores after stores and loads after loads (TSO); arm64
 * does not, and the game publishes data between threads with plain stores (glyphs rendered by a
 * worker went missing). On arm64 guest loads acquire and stores release (bb_fence_* around the
 * accesses that cannot: unaligned and vector ones). */
#if defined(__aarch64__)
#define bb_fence_load() __atomic_thread_fence(__ATOMIC_ACQUIRE)
/* A store-store barrier (dmb ishst) instead of a full one (dmb ish). x86 keeps stores after
 * earlier loads and stores; every guest load here is an acquire load or is followed by
 * bb_fence_load (dmb ishld), which already keeps later stores after it, so only the store-store
 * order is left to this fence. */
#define bb_fence_store() __asm__ volatile("dmb ishst" ::: "memory")
#else
#define bb_fence_load() ((void)0)
#define bb_fence_store() ((void)0)
#endif
/* The recompiled library is built with BB_RECOMP_INLINE_LOADS: GCC inlines none of these inside
 * the large generated functions (its growth limits). Inlined, the size is known and both paths are
 * an instruction or two. */
#ifdef BB_RECOMP_INLINE_LOADS
__attribute__((always_inline))
#endif
static inline uint64_t bb_load(uint64_t address, int size) {
#if defined(__aarch64__)
    /* The aligned load on the straight path (GCC would make it the branch taken). */
    if (__builtin_expect(!(address & (uint64_t)(size - 1)), 1)) {
        switch (size) {
        case 1: return __atomic_load_n((const uint8_t *)address, __ATOMIC_ACQUIRE);
        case 2: return __atomic_load_n((const uint16_t *)address, __ATOMIC_ACQUIRE);
        case 4: return __atomic_load_n((const uint32_t *)address, __ATOMIC_ACQUIRE);
        default: return __atomic_load_n((const uint64_t *)address, __ATOMIC_ACQUIRE);
        }
    }
    uint64_t v = 0;
    memcpy(&v, (const void *)address, (size_t)size);
    bb_fence_load();
    return v;
#endif
    switch (size) {
    case 1: return *(const uint8_t *)address;
    case 2: { uint16_t v; memcpy(&v, (const void *)address, 2); return v; }
    case 4: { uint32_t v; memcpy(&v, (const void *)address, 4); return v; }
    default: { uint64_t v; memcpy(&v, (const void *)address, 8); return v; }
    }
}
/* bbgpu write watch (general renderer bridge): one bit per 4 KiB guest page the GPU side keeps
 * a copy of, biased so that index = address >> 18 selects the 64-page word. The runner's bridge
 * sets the table; a guest store touching a marked page tells the renderer after the write. NULL
 * (the default) costs one load per store. */
extern _Atomic(uint64_t) *volatile bbcpu_write_watch;
/* A filter of the same bits for the store stubs, in 8 GiB windows: word
 * (address >> 18) & (BB_WATCH_FILTER_WORDS - 1), bit (address >> 12) & 63. The guest arena (at
 * most 6 GiB, the bridge checks) maps onto it without overlap, so for arena pages it equals the
 * exact table; another address may find an arena page's bit and goes to the exact check in C. The
 * stub's check is one load (the exact table's pointer, bounds and word were four, and a range
 * check). The bridge sets both (bbcpu_watch_filter_set). */
#define BB_WATCH_FILTER_WORDS (UINT64_C(1) << 15)
extern _Atomic(uint64_t) bbcpu_watch_filter[];
/* The translator's copy of the filter, a byte per page: (address >> 12) & (2^21 - 1). Set
 * and cleared with the filter's bits (bbcpu_watch_bytes_set). */
#define BB_WATCH_BYTES (UINT64_C(1) << 21)
extern uint8_t bbcpu_watch_bytes[];
void bbcpu_watch_bytes_set(uint64_t address, uint64_t size, int on);
extern uint64_t bbcpu_write_watch_lo, bbcpu_write_watch_hi;
void bbcpu_write_watch_hit(uint64_t address, uint64_t size) __attribute__((cold));
/* The recompiled library's stores and write-watch checks call store_stubs.c
 * with its own convention (BB_RECOMP_STORE_STUBS): address in x14, value or size in x15, and only
 * x14-x17, x30 and the flags changed, so no register the code keeps live is saved around it. */
#if defined(BB_RECOMP_STORE_STUBS) && defined(__aarch64__)
#ifdef __APPLE__
#define BB_STUB_SYM(name) "_" #name
#else
#define BB_STUB_SYM(name) #name
#endif
#define BB_STUB_CALL(name, address, value)                                                  \
    do {                                                                                    \
        register uint64_t bb_x14 __asm__("x14") = (address);                                \
        register uint64_t bb_x15 __asm__("x15") = (value);                                  \
        __asm__ volatile("bl " BB_STUB_SYM(name)                                            \
                         : "+r"(bb_x14), "+r"(bb_x15) : : "x16", "x17", "x30", "cc", "memory"); \
    } while (0)
#endif
#if defined(BB_RECOMP_STORE_STUBS) && defined(__aarch64__)
/* BB_RECOMP_INLINE_STORES: the store stub's fast path at each store: the ordered store and the
 * filter's one load inline, ~7 instructions and no branch taken. Only an unaligned store (the
 * stub's saving path) and a page whose filter bit is set (bbcpu_note: the exact check in C) still
 * call store_stubs.c, with its convention, from a block GCC moves out of the way. The order is
 * the stub's: store-release first, then the plain filter load. */
extern _Atomic(uint64_t) bbcpu_watch_filter[] __attribute__((visibility("hidden")));
__attribute__((always_inline)) static inline void bb_watch_inline(uint64_t address, uint64_t size) {
    const uint64_t w = __atomic_load_n((uint64_t *)&bbcpu_watch_filter[(address >> 18) & (BB_WATCH_FILTER_WORDS - 1)],
                                       __ATOMIC_RELAXED);
    if (__builtin_expect((w >> ((address >> 12) & 63)) & 1, 0)) BB_STUB_CALL(bbcpu_note, address, size);
}
/* An access of `size` bytes that may cross a page (vector stores): the crossing ones to the stub. */
__attribute__((always_inline)) static inline void bb_note_inline(uint64_t address, uint64_t size) {
    if (__builtin_expect((address & 4095) + size > 4096, 0)) BB_STUB_CALL(bbcpu_note, address, size);
    else bb_watch_inline(address, size);
}
#endif
#ifdef BB_RECOMP_INLINE_LOADS
__attribute__((always_inline)) /* inside the per-size stores and the relaxed ones */
#endif
static inline void bb_note_store(uint64_t address, uint64_t size) {
#if defined(BB_RECOMP_STORE_STUBS) && defined(__aarch64__) && defined(BB_RECOMP_INLINE_STORES)
    if (size) bb_note_inline(address, size);
    return;
#elif defined(BB_RECOMP_STORE_STUBS) && defined(__aarch64__)
    if (size) BB_STUB_CALL(bbcpu_note, address, size);
    return;
#endif
    _Atomic(uint64_t) *watch = bbcpu_write_watch;
    if (!watch || !size || address < bbcpu_write_watch_lo || address >= bbcpu_write_watch_hi) return;
    const uint64_t first = address >> 12;
    const uint64_t last = (address + size - 1) >> 12;
    for (uint64_t page = first; page <= last; ++page) {
        /* A plain load: a store racing the renderer as it marks the page can miss the bit either
         * way, so acquire would buy nothing. */
        if (__atomic_load_n((uint64_t *)&watch[page >> 6], __ATOMIC_RELAXED) & (UINT64_C(1) << (page & 63))) {
            bbcpu_write_watch_hit(address, size);
            return;
        }
    }
}
static inline void bb_store_raw(uint64_t address, int size, uint64_t value);
#if defined(BB_RECOMP_STORE_STUBS) && defined(__aarch64__) && defined(BB_RECOMP_INLINE_STORES)
__attribute__((always_inline)) static inline void bb_store_inl(uint64_t address, int size, uint64_t value);
/* The fast path inline (bb_watch_inline above). */
__attribute__((always_inline)) static inline void bb_store(uint64_t address, int size, uint64_t value) {
    bb_store_inl(address, size, value);
}
#elif defined(BB_RECOMP_STORE_STUBS) && defined(__aarch64__)
__attribute__((always_inline)) static inline void bb_store(uint64_t address, int size, uint64_t value) {
    switch (size) {
    case 1: BB_STUB_CALL(bbcpu_st1, address, value); break;
    case 2: BB_STUB_CALL(bbcpu_st2, address, value); break;
    case 4: BB_STUB_CALL(bbcpu_st4, address, value); break;
    default: BB_STUB_CALL(bbcpu_st8, address, value); break;
    }
}
#endif
#if defined(BB_RECOMP_STORE_STUBS) && defined(__aarch64__)
/* Also for the hot functions inline-stores.py wraps (rc_st_inl), the rest calling the stubs. */
__attribute__((always_inline)) static inline void bb_store_inl(uint64_t address, int size, uint64_t value) {
    if (size == 1) { /* never unaligned */
        __atomic_store_n((uint8_t *)address, (uint8_t)value, __ATOMIC_RELEASE);
        bb_watch_inline(address, 1);
        return;
    }
    if (__builtin_expect(address & (uint64_t)(size - 1), 0)) {
        switch (size) {
        case 2: BB_STUB_CALL(bbcpu_st2, address, value); break;
        case 4: BB_STUB_CALL(bbcpu_st4, address, value); break;
        default: BB_STUB_CALL(bbcpu_st8, address, value); break;
        }
        return;
    }
    switch (size) {
    case 2: __atomic_store_n((uint16_t *)address, (uint16_t)value, __ATOMIC_RELEASE); break;
    case 4: __atomic_store_n((uint32_t *)address, (uint32_t)value, __ATOMIC_RELEASE); break;
    default: __atomic_store_n((uint64_t *)address, value, __ATOMIC_RELEASE); break;
    }
    bb_watch_inline(address, (uint64_t)size);
}
#elif defined(BB_RECOMP_SPLIT_STORES)
/* Stores stay calls in the recompiled library (the write-watch check inline
 * at every store doubled the code, which shares the memory the GPU driver needs), but one per
 * size (BB_RECOMP_SPLIT_STORES): no size argument and no switch on it at run time. */
#define BB_STORE_SIZED(n) \
    static __attribute__((noinline)) void bb_store_##n(uint64_t address, uint64_t value) { \
        bb_store_raw(address, n, value); \
        bb_note_store(address, n); \
    }
BB_STORE_SIZED(1) BB_STORE_SIZED(2) BB_STORE_SIZED(4) BB_STORE_SIZED(8)
__attribute__((always_inline)) static inline void bb_store(uint64_t address, int size, uint64_t value) {
    switch (size) {
    case 1: bb_store_1(address, value); break;
    case 2: bb_store_2(address, value); break;
    case 4: bb_store_4(address, value); break;
    default: bb_store_8(address, value); break;
    }
}
#else
static inline void bb_store(uint64_t address, int size, uint64_t value) {
    bb_store_raw(address, size, value);
    bb_note_store(address, (uint64_t)size);
}
#endif
static inline void bb_store_raw(uint64_t address, int size, uint64_t value) {
#if defined(__aarch64__)
    if (!(address & (uint64_t)(size - 1))) {
        switch (size) {
        case 1: __atomic_store_n((uint8_t *)address, (uint8_t)value, __ATOMIC_RELEASE); return;
        case 2: __atomic_store_n((uint16_t *)address, (uint16_t)value, __ATOMIC_RELEASE); return;
        case 4: __atomic_store_n((uint32_t *)address, (uint32_t)value, __ATOMIC_RELEASE); return;
        default: __atomic_store_n((uint64_t *)address, value, __ATOMIC_RELEASE); return;
        }
    }
    bb_fence_store();
#endif
    switch (size) {
    case 1: *(uint8_t *)address = (uint8_t)value; break;
    case 2: { uint16_t v = (uint16_t)value; memcpy((void *)address, &v, 2); break; }
    case 4: { uint32_t v = (uint32_t)value; memcpy((void *)address, &v, 4); break; }
    default: memcpy((void *)address, &value, 8); break;
    }
}
static inline uint64_t bb_mask(int size) {
    return size >= 8 ? ~UINT64_C(0) : (UINT64_C(1) << (size * 8)) - 1;
}
static inline uint64_t bb_sign(int size) { return UINT64_C(1) << (size * 8 - 1); }
static inline int64_t bb_sext(uint64_t value, int size) {
    const int shift = 64 - size * 8;
    return shift ? (int64_t)(value << shift) >> shift : (int64_t)value;
}

_Static_assert(__builtin_offsetof(BbHostArgs, stack) == 64, "hostcall.S layout");
_Static_assert(__builtin_offsetof(BbHostArgs, xmm) == 192, "hostcall.S layout");
_Static_assert(__builtin_offsetof(BbHostArgs, rax) == 448, "hostcall.S layout");
_Static_assert(__builtin_offsetof(BbHostArgs, xmm0) == 464, "hostcall.S layout");
_Static_assert(__builtin_offsetof(BbHostArgs, xmm1) == 496, "hostcall.S layout");

/* Sets this host thread's FPCR.FZ from the guest MXCSR (cpu.c). */
void bbcpu_apply_host_fp(uint32_t mxcsr);

#endif
