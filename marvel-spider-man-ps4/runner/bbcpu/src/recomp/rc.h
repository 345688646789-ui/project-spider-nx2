/* The runtime interface of recompiled game code (bloodborne-recomp's docs/RECOMPILATION.md): what the C written by
 * tools/recomp/bbrecomp.c includes, and what the program (the game, tools/recomp/replay.c) gives it.
 *
 * A recompiled function takes the guest CPU state at the function's entry (its return address on
 * top of the guest stack) and returns with cpu->rip at the address it returned to, as the guest
 * code does. Guest registers live in locals inside; the CPU flags are computed lazily (RcFlags):
 * clang drops what no instruction reads. */
#ifndef BB_RECOMP_RC_H
#define BB_RECOMP_RC_H
#include "../cpu/cpu_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BB_RECOMP_API_VERSION 6u
#define BB_RECOMP_INIT "bb_recomp_init"

#ifndef BB_CPU_TRACE_H
typedef void (*RcFn)(BbCpu *cpu);
#endif
/* A table entry (the program's, never moved) and an indirect call site's cache of one (RC_ICALL). */
typedef struct { uint64_t address; RcFn fn; } RcEntry;
typedef struct { const RcEntry *entry; } RcSite;
/* A call site of a constant target outside the library (an import stub, a native): the slot
 * its target reads the host function from, and that function (RC_XCALL). Empty until RcApi.xcall
 * fills it, and only for host functions taking integers. */
typedef struct { uint64_t slot, host; } RcHostSite;
typedef uint64_t (*RcHost)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

typedef struct {
    uint32_t version;
    uint64_t image_base;
    /* Runs the guest instruction at cpu->rip (the interpreter); returns the next rip. */
    uint64_t (*step)(BbCpu *cpu);
    /* A call of guest `target` returning to `next` (nothing pushed yet); cpu->rip is `next` after. */
    void (*call)(BbCpu *cpu, uint64_t target, uint64_t next);
    /* A tail call of cpu->rip (the function's return address on top of the stack); cpu->rip is
     * where it returned to after. */
    void (*tail)(BbCpu *cpu);
    /* The rest of the function from cpu->rip in the translator (its return address at entry_rsp);
     * cpu->rip is where it returned to after. */
    void (*bail)(BbCpu *cpu, uint64_t entry_rsp);
    /* Code generated with BB_RECOMP_TRACE=1 calls this before each instruction (its image
     * offset, the guest registers): tools/recomp/replay.c --lockstep. NULL elsewhere. */
    void (*trace)(uint64_t offset, const uint64_t r[16], const BbCpu *cpu);
    /* call, for a site whose cache missed; may point the site at the target's entry. */
    void (*icall)(BbCpu *cpu, uint64_t target, uint64_t next, RcSite *site);
    /* call, for an RC_XCALL site that is empty or whose host function moved; may fill the site. */
    void (*xcall)(BbCpu *cpu, uint64_t target, uint64_t next, RcHostSite *site);
    /* Nonzero while host calls must go the slow way (the game is being left). */
    const int *fast_gate;
    /* After an RC_XCALL host call when fast_gate closed during it (leaving the game). */
    void (*host_boundary)(uint64_t target, uint64_t rip, uint64_t sp);
} RcApi;

/* A recompiled function: its image offset and size, and the hash of the code it was generated
 * from (bbcpu_recomp_hash): a function the game's patches changed is left to the translator.
 * `direct`: the slot the library's own calls of it go through, NULL until the program sets it to
 * `fn` (the functions it runs); empty, they go through RcApi.call. */
typedef struct { uint64_t offset, size, hash; RcFn fn; RcFn *direct; } RcFunction;
/* The library's entry point: keeps `api`, returns its functions. */
typedef const RcFunction *(*RcInit)(const RcApi *api, size_t *count);

/* ---- for generated code ---- */

/* The lazy-flag helpers inlined into the generated code (BB_RECOMP_INLINE_FLAGS): with the kind,
 * condition and size known at each site they fold to a compare or two. */
#ifdef BB_RECOMP_INLINE_FLAGS
#define BB_FLAGS_INLINE static inline __attribute__((always_inline))
#else
#define BB_FLAGS_INLINE static inline
#endif
/* Stores of the few relaxed hot functions (relax-functions.py: the FMOD mixer's) inlined, write-
 * watch check included: their calls left the mixer spilling its registers around every store. */
#ifdef BB_RECOMP_INLINE_LOADS
#define BB_RELAXED_INLINE static inline __attribute__((always_inline))
#else
#define BB_RELAXED_INLINE static inline
#endif
/* The one-line wrappers of loads and stores, and vector loads (no write-watch check in them). */
#if defined(BB_RECOMP_INLINE_FLAGS) || defined(BB_RECOMP_INLINE_LOADS)
#define BB_HOT_INLINE static inline __attribute__((always_inline))
#else
#define BB_HOT_INLINE static inline
#endif

/* Lazy flags: the last flag-setting operation and its operands, or FK_CPU (in cpu->flags). */
enum { FK_CPU, FK_ADD, FK_SUB, FK_LOGIC, FK_INC, FK_DEC, FK_COMIS };
/* comiss/ucomiss (size 4) and comisd/ucomisd (size 8) kept lazily: a and b are the operands'
 * bits. ZF, PF and CF from the compare, the other arithmetic flags clear (rc_comis). */
BB_FLAGS_INLINE void rc_comis_operands(uint64_t a, uint64_t b, int size, double *x, double *y) {
    if (size == 4) {
        const uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
        float fa, fb;
        memcpy(&fa, &ua, 4);
        memcpy(&fb, &ub, 4);
        *x = fa;
        *y = fb;
    } else {
        memcpy(x, &a, 8);
        memcpy(y, &b, 8);
    }
}
BB_FLAGS_INLINE uint64_t rc_mask(int size) { return size >= 8 ? ~UINT64_C(0) : (UINT64_C(1) << (size * 8)) - 1; }

/* RFLAGS from the lazy state (as the interpreter computes them). */
BB_FLAGS_INLINE uint64_t rc_flags(int kind, uint64_t a, uint64_t b, uint64_t r, int size, int saved_cf,
                                uint64_t cpu_flags) {
    if (kind == FK_CPU) return cpu_flags;
    if (kind == FK_COMIS) {
        double x, y;
        rc_comis_operands(a, b, size, &x, &y);
        uint64_t f = cpu_flags & ~(uint64_t)F_ARITH;
        if (x != x || y != y) f |= F_ZF | F_PF | F_CF;
        else if (x < y) f |= F_CF;
        else if (x == y) f |= F_ZF;
        return f;
    }
    const uint64_t m = rc_mask(size), sign = UINT64_C(1) << (size * 8 - 1);
    a &= m; b &= m; r &= m;
    uint64_t f = cpu_flags & ~(uint64_t)F_ARITH;
    int cf = 0, of = 0, af = 0;
    switch (kind) {
    case FK_ADD: cf = r < a; of = ((a ^ r) & (b ^ r) & sign) != 0; af = ((a ^ b ^ r) & 0x10) != 0; break;
    case FK_SUB: cf = a < b; of = ((a ^ b) & (a ^ r) & sign) != 0; af = ((a ^ b ^ r) & 0x10) != 0; break;
    case FK_INC: cf = saved_cf; of = r == sign; af = ((a ^ 1 ^ r) & 0x10) != 0; break;
    case FK_DEC: cf = saved_cf; of = r == sign - 1; af = ((a ^ 1 ^ r) & 0x10) != 0; break;
    default: break; /* FK_LOGIC: CF, OF, AF clear */
    }
    if (cf) f |= F_CF;
    if (of) f |= F_OF;
    if (af) f |= F_AF;
    if (!r) f |= F_ZF;
    if (r & sign) f |= F_SF;
    if (!__builtin_parity((unsigned)(r & 0xff))) f |= F_PF;
    return f;
}

/* Condition code cc (0 o, 1 no, 2 b, 3 nb, 4 z, ... 15 nle) of the lazy state. */
/* From the lazy state, only the flags the condition reads (not the whole RFLAGS word). FK_SUB's r
 * is always (a - b) masked, so its compares are the plain unsigned or signed compare. */
BB_FLAGS_INLINE int64_t rc_sext(uint64_t x, int size) {
    switch (size) {
    case 1: return (int8_t)x;
    case 2: return (int16_t)x;
    case 4: return (int32_t)x;
    default: return (int64_t)x;
    }
}
BB_FLAGS_INLINE int rc_cond_lazy(int cc, int kind, uint64_t a, uint64_t b, uint64_t r, int size, int saved_cf) {
    if (kind == FK_COMIS) {
        double x, y;
        rc_comis_operands(a, b, size, &x, &y);
        const int un = x != x || y != y;
        int v;
        switch (cc >> 1) {
        case 1: v = un || x < y; break;
        case 2: v = un || x == y; break;
        case 3: v = !(x > y); break;
        case 5: v = un; break;
        case 7: v = un || x == y; break;
        default: v = 0; break; /* OF, SF and SF != OF */
        }
        return (cc & 1) ? !v : v;
    }
    const uint64_t m = rc_mask(size), sign = UINT64_C(1) << (size * 8 - 1);
    a &= m; b &= m; r &= m;
    int v;
    if (kind == FK_SUB) {
        switch (cc >> 1) {
        case 0: v = ((a ^ b) & (a ^ r) & sign) != 0; break;
        case 1: v = a < b; break;
        case 2: v = a == b; break;
        case 3: v = a <= b; break;
        case 4: v = (r & sign) != 0; break;
        case 5: v = !__builtin_parity((unsigned)(r & 0xff)); break;
        case 6: v = rc_sext(a, size) < rc_sext(b, size); break;
        default: v = rc_sext(a, size) <= rc_sext(b, size); break;
        }
        return (cc & 1) ? !v : v;
    }
    int cf = 0, of = 0;
    switch (kind) {
    case FK_ADD: cf = r < a; of = ((a ^ r) & (b ^ r) & sign) != 0; break;
    case FK_INC: cf = saved_cf; of = r == sign; break;
    case FK_DEC: cf = saved_cf; of = r == sign - 1; break;
    default: break;
    }
    const int zf = r == 0, sf = (r & sign) != 0;
    switch (cc >> 1) {
    case 0: v = of; break;
    case 1: v = cf; break;
    case 2: v = zf; break;
    case 3: v = cf || zf; break;
    case 4: v = sf; break;
    case 5: v = !__builtin_parity((unsigned)(r & 0xff)); break;
    case 6: v = sf != of; break;
    default: v = zf || sf != of; break;
    }
    return (cc & 1) ? !v : v;
}
BB_FLAGS_INLINE int rc_cond(int cc, int kind, uint64_t a, uint64_t b, uint64_t r, int size, int saved_cf,
                          uint64_t cpu_flags) {
    if (kind != FK_CPU) return rc_cond_lazy(cc, kind, a, b, r, size, saved_cf);
    const uint64_t f = cpu_flags;
    const int cf = !!(f & F_CF), zf = !!(f & F_ZF), sf = !!(f & F_SF), of = !!(f & F_OF), pf = !!(f & F_PF);
    int v;
    switch (cc >> 1) {
    case 0: v = of; break;
    case 1: v = cf; break;
    case 2: v = zf; break;
    case 3: v = cf || zf; break;
    case 4: v = sf; break;
    case 5: v = pf; break;
    case 6: v = sf != of; break;
    default: v = zf || sf != of; break;
    }
    return (cc & 1) ? !v : v;
}

/* Guest memory: x86 ordering between threads (bb_load/bb_store: acquire/release). The stack too:
 * other threads read and write structures on it (the game's jobs report into their creator's
 * stack), so plain accesses there let the compiler reorder or merge what another thread sees. */
BB_HOT_INLINE uint64_t rc_ld(uint64_t address, int size) { return bb_load(address, size); }
BB_HOT_INLINE void rc_st(uint64_t address, int size, uint64_t value) { bb_store(address, size, value); }
/* inline-stores.py's hot functions: the store and the watch filter's load inline. */
BB_HOT_INLINE void rc_st_inl(uint64_t address, int size, uint64_t value) {
#if defined(BB_RECOMP_STORE_STUBS) && defined(__aarch64__)
    bb_store_inl(address, size, value);
#else
    bb_store(address, size, value);
#endif
}
/* BB_RECOMP_STACK_FAST (recomp/stack-frames.py): the thread's own stack (pushes and pops, return
 * addresses, locals addressed from rbp in functions with a frame pointer) as plain loads and
 * stores, without the write watch (the GPU never keeps a copy of a stack page). Cross-thread use
 * of a frame still orders through its hand-over (a heap store-release, a load-acquire or an
 * atomic). Relaxed atomics, not memcpy: one access each, never merged or hoisted out of a loop. */
BB_HOT_INLINE uint64_t rc_ldf(uint64_t address, int size) {
#ifdef BB_RECOMP_STACK_FAST
    switch (size) {
    case 1: return __atomic_load_n((const uint8_t *)address, __ATOMIC_RELAXED);
    case 2: return __atomic_load_n((const uint16_t *)address, __ATOMIC_RELAXED);
    case 4: return __atomic_load_n((const uint32_t *)address, __ATOMIC_RELAXED);
    default: return __atomic_load_n((const uint64_t *)address, __ATOMIC_RELAXED);
    }
#else
    return bb_load(address, size);
#endif
}
BB_HOT_INLINE void rc_stf(uint64_t address, int size, uint64_t value) {
#ifdef BB_RECOMP_STACK_FAST
    switch (size) {
    case 1: __atomic_store_n((uint8_t *)address, (uint8_t)value, __ATOMIC_RELAXED); return;
    case 2: __atomic_store_n((uint16_t *)address, (uint16_t)value, __ATOMIC_RELAXED); return;
    case 4: __atomic_store_n((uint32_t *)address, (uint32_t)value, __ATOMIC_RELAXED); return;
    default: __atomic_store_n((uint64_t *)address, value, __ATOMIC_RELAXED); return;
    }
#else
    bb_store(address, size, value);
#endif
}
BB_HOT_INLINE uint64_t rc_lds(uint64_t address, int size) { return rc_ldf(address, size); }
BB_HOT_INLINE void rc_sts(uint64_t address, int size, uint64_t value) { rc_stf(address, size, value); }

/* An indirect call straight to the recompiled function its site last found, without the
 * lookup in RcApi.call; anything else (another target, a released function) goes through icall. */
#define RC_ICALL(c, t, next)                                                                      \
    do {                                                                                          \
        static RcSite rc_site_;                                                                   \
        const uint64_t rc_t_ = (t);                                                               \
        const RcEntry *rc_e_ = __atomic_load_n(&rc_site_.entry, __ATOMIC_RELAXED);                \
        RcFn rc_f_;                                                                               \
        if (__builtin_expect(rc_e_ != NULL && rc_e_->address == rc_t_, 1) &&                      \
            __builtin_expect((rc_f_ = __atomic_load_n(&rc_e_->fn, __ATOMIC_RELAXED)) != NULL, 1)) { \
            (c)->r[RSP] -= 8;                                                                     \
            rc_stf((c)->r[RSP], 8, (next));                                                       \
            (c)->rip = rc_t_;                                                                     \
            rc_f_(c);                                                                             \
        } else {                                                                                  \
            rc->icall((c), rc_t_, (next), &rc_site_);                                             \
        }                                                                                         \
    } while (0)

/* A call of a constant target outside the library (import-calls.py): the host function its
 * site found, called directly while the target's slot still holds it, without RcApi.call's lookup
 * (a thread-pointer read, a hash and the fast-call checks each time). */
#define RC_XCALL(c, t, next)                                                                      \
    do {                                                                                          \
        static RcHostSite rc_hs_;                                                                 \
        const uint64_t rc_slot_ = __atomic_load_n(&rc_hs_.slot, __ATOMIC_ACQUIRE);                \
        const uint64_t rc_host_ = __atomic_load_n(&rc_hs_.host, __ATOMIC_RELAXED);                \
        if (__builtin_expect(rc_slot_ != 0, 1) &&                                                 \
            __builtin_expect(!__atomic_load_n(rc->fast_gate, __ATOMIC_RELAXED), 1) &&            \
            __builtin_expect(__atomic_load_n((const uint64_t *)(uintptr_t)rc_slot_, __ATOMIC_RELAXED) == rc_host_, 1)) { \
            (c)->r[RAX] = ((RcHost)(uintptr_t)rc_host_)((c)->r[RDI], (c)->r[RSI], (c)->r[RDX],   \
                                                       (c)->r[RCX], (c)->r[R8], (c)->r[R9]);      \
            ++(c)->host_pending;                                                                  \
            (c)->rip = (next);                                                                    \
            if (__builtin_expect(__atomic_load_n(rc->fast_gate, __ATOMIC_RELAXED), 0))            \
                rc->host_boundary(rc_host_, (next), (c)->r[RSP]);                                 \
        } else {                                                                                  \
            rc->xcall((c), (t), (next), &rc_hs_);                                                 \
        }                                                                                         \
    } while (0)

/* mfence, lfence and sfence as barriers, pause as the CPU's spin hint. */
BB_HOT_INLINE void rc_mfence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
BB_HOT_INLINE void rc_lfence(void) { __atomic_thread_fence(__ATOMIC_ACQUIRE); }
BB_HOT_INLINE void rc_sfence(void) { bb_fence_store(); }
#if defined(__SWITCH__)
/* The runner's spin wait (bb_switch_sched.c): a yield hint, and every 64th turn the core to
 * a thread waiting on it. recomp/job-wait.py also puts it in the job system's wait loops. */
void bb_spin_wait(void);
BB_HOT_INLINE void rc_pause(void) { bb_spin_wait(); }
#else
BB_HOT_INLINE void rc_pause(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield");
#endif
}
#endif
/* rep movs with the direction flag clear (the generated code checks it), as the
 * interpreter's string_op does it: one copy unless the destination overlaps the source ahead of
 * it, then element by element. */
static inline void rc_rep_movs(uint64_t *r, int size) {
    const uint64_t count = r[RCX];
    if (!count) return;
    const uint64_t s = r[RSI], d = r[RDI];
    if (count < (UINT64_C(1) << 40)) {
        const uint64_t n = count * (uint64_t)size;
        if (d + n <= s || s + n <= d || d < s) {
            bb_fence_store();
            memmove((void *)d, (const void *)s, n);
            bb_note_store(d, n);
            bb_fence_load();
            r[RSI] = s + n; r[RDI] = d + n; r[RCX] = 0;
            return;
        }
    }
    for (uint64_t i = 0; i < count; ++i)
        bb_store(d + i * (uint64_t)size, size, bb_load(s + i * (uint64_t)size, size));
    r[RSI] = s + count * (uint64_t)size; r[RDI] = d + count * (uint64_t)size; r[RCX] = 0;
}

/* One atomic compare-and-exchange (lock prefixes; the interpreter's atomic_cas): *seen gets the
 * value the operation found. */
static inline int rc_cas(uint64_t address, int size, uint64_t expected, uint64_t desired, uint64_t *seen) {
    int ok;
    switch (size) {
    case 1: { uint8_t e = (uint8_t)expected; ok = __atomic_compare_exchange_n((uint8_t *)address, &e, (uint8_t)desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *seen = e; break; }
    case 2: { uint16_t e = (uint16_t)expected; ok = __atomic_compare_exchange_n((uint16_t *)address, &e, (uint16_t)desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *seen = e; break; }
    case 4: { uint32_t e = (uint32_t)expected; ok = __atomic_compare_exchange_n((uint32_t *)address, &e, (uint32_t)desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *seen = e; break; }
    default: { uint64_t e = expected; ok = __atomic_compare_exchange_n((uint64_t *)address, &e, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); *seen = e; break; }
    }
    return ok;
}

/* SZP of a result into flags f (the interpreter's set_szp). */
BB_FLAGS_INLINE uint64_t rc_szp(uint64_t f, uint64_t r, int size) {
    r &= rc_mask(size);
    f &= ~(uint64_t)(F_ZF | F_SF | F_PF);
    if (!r) f |= F_ZF;
    if (r & (UINT64_C(1) << (size * 8 - 1))) f |= F_SF;
    if (!__builtin_parity((unsigned)(r & 0xff))) f |= F_PF;
    return f;
}

/* Flags after adc (sub = 0) or sbb (sub = 1) of a and b with carry giving r (the interpreter's). */
BB_FLAGS_INLINE uint64_t rc_carry_flags(uint64_t f, int sub, uint64_t a, uint64_t b, uint64_t carry, uint64_t r, int size) {
    const uint64_t m = rc_mask(size), sign = UINT64_C(1) << (size * 8 - 1);
    a &= m; b &= m; r &= m;
    f &= ~(uint64_t)F_ARITH;
    if (sub ? (carry ? a <= b : a < b) : (carry ? r <= a : r < a)) f |= F_CF;
    if (sub ? ((a ^ b) & (a ^ r) & sign) : ((a ^ r) & (b ^ r) & sign)) f |= F_OF;
    if ((a ^ b ^ r) & 0x10) f |= F_AF;
    return rc_szp(f, r, size);
}

/* Float to integer conversions (the interpreter's cvt_f2i32/64): out of range, the "integer
 * indefinite"; rounding from mxcsr unless truncating. */
static inline double rc_round_mxcsr(double x, uint32_t mxcsr) {
    switch ((mxcsr >> 13) & 3) {
    case 0: return __builtin_nearbyint(x);
    case 1: return __builtin_floor(x);
    case 2: return __builtin_ceil(x);
    default: return x;
    }
}
static inline int32_t rc_f2i32(double x, int truncate, uint32_t mxcsr) {
    if (x != x || x >= 2147483648.0 || x < -2147483648.0) return INT32_MIN;
    return (int32_t)(truncate ? x : rc_round_mxcsr(x, mxcsr));
}
static inline int64_t rc_f2i64(double x, int truncate, uint32_t mxcsr) {
    if (x != x || x >= 9223372036854775808.0 || x < -9223372036854775808.0) return INT64_MIN;
    return (int64_t)(truncate ? x : rc_round_mxcsr(x, mxcsr));
}

/* Flags after shl/shr/sar of `a` by `count` (masked, non-zero) giving `r` (the interpreter's). */
BB_FLAGS_INLINE uint64_t rc_shift_flags(uint64_t f, int kind, uint64_t a, unsigned count, uint64_t r, int size) {
    const int bits = size * 8;
    const uint64_t sign = UINT64_C(1) << (bits - 1);
    int cf;
    f &= ~(uint64_t)(F_CF | F_OF);
    if (kind == 0) { /* shl */
        cf = count <= (unsigned)bits && ((a >> (bits - count)) & 1);
        if (((r & sign) != 0) != cf) f |= F_OF;
    } else if (kind == 1) { /* shr */
        cf = (int)((a >> (count - 1)) & 1);
        if (a & sign) f |= F_OF;
    } else { /* sar: a sign-extended */
        cf = (int)(((int64_t)a >> (count - 1)) & 1);
    }
    if (cf) f |= F_CF;
    return rc_szp(f, r, size);
}

/* Vector operands (the interpreter's vread/vwrite): memory loads and stores with x86 ordering;
 * a register destination gets `bytes`, VEX forms zeros above them. */
/* BB_RECOMP_VECTOR_RELAXED: no fences around vector loads and stores. The scalar accesses around
 * them are a load-acquire and a store-release that already order them where data is handed over
 * (a flag stored after vector data, or loaded before it): only a vector access that is itself the
 * flag loses its order, which the game's code does not do (the FEX emulator leaves vector
 * accesses unordered by default for the same reason). */
#ifdef BB_RECOMP_VECTOR_RELAXED
#define rc_vfence_load() ((void)0)
#define rc_vfence_store() ((void)0)
#else
#define rc_vfence_load() bb_fence_load()
#define rc_vfence_store() bb_fence_store()
#endif
#ifndef BB_RECOMP_VECTOR_HALVES
BB_HOT_INLINE BbVec rc_vld(uint64_t address, int size) {
    BbVec v;
    memset(&v, 0, sizeof(v));
    memcpy(&v, (const void *)address, (size_t)size);
    rc_vfence_load();
    return v;
}
static inline void rc_vst(uint64_t address, int size, BbVec v) {
    rc_vfence_store();
    memcpy((void *)address, &v, (size_t)size);
    /* Vector stores tell the renderer's write watch too, as scalar ones do (bb_store), or GPU
     * copies of the memory go stale. */
    bb_note_store(address, (uint64_t)size);
}
BB_HOT_INLINE void rc_vstf(uint64_t address, int size, BbVec v) {
#ifdef BB_RECOMP_STACK_FAST
    memcpy((void *)address, &v, (size_t)size);
#else
    rc_vst(address, size, v);
#endif
}
#endif
/* Accesses without x86 ordering, for chosen hot functions that only work on
 * their own data (recomp/relax-functions.py wraps such a function in #define rc_ld rc_ld_relaxed
 * ... #undef). Stores still tell the renderer's write watch. Never for code that publishes data
 * to other threads without a lock. */
/* Volatile, so a load is never merged or hoisted out of a loop (GCC keeps the offset in
 * the instruction, which it does not for relaxed atomics). */
BB_HOT_INLINE uint64_t rc_ld_relaxed(uint64_t address, int size) {
    switch (size) {
    case 1: return *(const volatile uint8_t *)address;
    case 2: return *(const volatile uint16_t *)address;
    case 4: return *(const volatile uint32_t *)address;
    default: return *(const volatile uint64_t *)address;
    }
}
BB_RELAXED_INLINE void rc_st_relaxed(uint64_t address, int size, uint64_t value) {
#if defined(BB_RECOMP_STORE_STUBS) && defined(__aarch64__)
    switch (size) {
    case 1: BB_STUB_CALL(bbcpu_st1r, address, value); return;
    case 2: BB_STUB_CALL(bbcpu_st2r, address, value); return;
    case 4: BB_STUB_CALL(bbcpu_st4r, address, value); return;
    default: BB_STUB_CALL(bbcpu_st8r, address, value); return;
    }
#endif
    memcpy((void *)address, &value, (size_t)size);
    bb_note_store(address, (uint64_t)size);
}
#ifndef BB_RECOMP_VECTOR_HALVES
BB_HOT_INLINE BbVec rc_vld_relaxed(uint64_t address, int size) {
    BbVec v;
    memset(&v, 0, sizeof(v));
    memcpy(&v, (const void *)address, (size_t)size);
    return v;
}
BB_RELAXED_INLINE void rc_vst_relaxed(uint64_t address, int size, BbVec v) {
    memcpy((void *)address, &v, (size_t)size);
    bb_note_store(address, (uint64_t)size);
}
BB_HOT_INLINE void rc_vset(BbVec *d, BbVec v, int bytes, int vex) {
    memcpy(d, &v, (size_t)bytes);
    if (vex && bytes < 32) memset((uint8_t *)d + bytes, 0, (size_t)(32 - bytes));
}
#endif
/* A vector value's lanes as a pointer (recomp/vector-types.py writes it for `x.b + n` and
 * for lanes passed to memcpy): the same address for either representation of BbVec. */
#define RC_PTR(x, lanes) ((__typeof__((x).lanes[0]) *)&(x))
#ifndef BB_RECOMP_VECTOR_HALVES
BB_HOT_INLINE BbVec rc_vgpr(uint64_t value) {
    BbVec v;
    memset(&v, 0, sizeof(v));
    v.q[0] = value;
    return v;
}
#endif
#ifdef BB_RECOMP_VECTOR_HALVES
/* Vector registers as two NEON halves (cpu_internal.h, recomp/vector-halves.py). A half is
 * one vector type; a lane is read or written through a cast to the lane's vector type
 * (RC_GET/RC_SET), and loads and stores move whole lanes or halves: all of it stays in NEON
 * registers. */
#define RC_HT_b BbH16qu
#define RC_HT_sb BbH16qs
#define RC_HT_w BbH8hu
#define RC_HT_sw BbH8hs
#define RC_HT_d BbH4su
#define RC_HT_sd BbH4ss
#define RC_HT_q BbH2du
#define RC_HT_sq BbH2ds
#define RC_HT_f BbH4sf
#define RC_HT_fd BbH2df
#define RC_GET(h, lane, i) (((RC_HT_##lane)(h))[i])
#define RC_SET(h, lane, i, value) \
    ((h) = (BbH)({ RC_HT_##lane rc_t_ = (RC_HT_##lane)(h); rc_t_[i] = (value); rc_t_; }))
#define RC_HZERO ((BbH){0})
#define RC_VZERO ((BbVec){RC_HZERO, RC_HZERO})
BB_HOT_INLINE BbVecA RC_TOA(BbVec v) {
    union { BbVec h; BbVecA a; } u;
    u.h = v;
    return u.a;
}
BB_HOT_INLINE BbVec RC_FROMA(BbVecA a) {
    union { BbVec h; BbVecA a; } u;
    u.a = a;
    return u.h;
}
BB_HOT_INLINE BbH rc_hload(uint64_t address) {
    BbH h;
    memcpy(&h, (const void *)address, 16);
    return h;
}
BB_HOT_INLINE void rc_hstore(uint64_t address, BbH h) { memcpy((void *)address, &h, 16); }
BB_HOT_INLINE BbVec rc_vld_any(uint64_t address, int size) {
    BbVec v = RC_VZERO;
    switch (size) {
    case 1: v.lo = (BbH)(BbH16qu){*(const uint8_t *)address}; break;
    case 2: { uint16_t x; memcpy(&x, (const void *)address, 2); v.lo = (BbH)(BbH8hu){x}; break; }
    case 4: { uint32_t x; memcpy(&x, (const void *)address, 4); v.lo = (BbH)(BbH4su){x}; break; }
    case 8: { uint64_t x; memcpy(&x, (const void *)address, 8); v.lo = (BbH)(BbH2du){x}; break; }
    case 16: v.lo = rc_hload(address); break;
    case 32: v.lo = rc_hload(address); v.hi = rc_hload(address + 16); break;
    default: {
        BbVecA a;
        memset(&a, 0, sizeof(a));
        memcpy(&a, (const void *)address, (size_t)size);
        v = RC_FROMA(a);
    }
    }
    return v;
}
BB_HOT_INLINE void rc_vst_any(uint64_t address, int size, BbVec v) {
    switch (size) {
    case 1: *(uint8_t *)address = RC_GET(v.lo, b, 0); break;
    case 2: { const uint16_t x = RC_GET(v.lo, w, 0); memcpy((void *)address, &x, 2); break; }
    case 4: { const uint32_t x = RC_GET(v.lo, d, 0); memcpy((void *)address, &x, 4); break; }
    case 8: { const uint64_t x = RC_GET(v.lo, q, 0); memcpy((void *)address, &x, 8); break; }
    case 16: rc_hstore(address, v.lo); break;
    case 32: rc_hstore(address, v.lo); rc_hstore(address + 16, v.hi); break;
    default: {
        const BbVecA a = RC_TOA(v);
        memcpy((void *)address, &a, (size_t)size);
    }
    }
}
BB_HOT_INLINE BbVec rc_vld(uint64_t address, int size) {
    const BbVec v = rc_vld_any(address, size);
    rc_vfence_load();
    return v;
}
static inline void rc_vst(uint64_t address, int size, BbVec v) {
    rc_vfence_store();
    rc_vst_any(address, size, v);
    bb_note_store(address, (uint64_t)size);
}
/* recomp/stack-frames.py: a vector store to the thread's own stack (rbp in a frame
 * function, or rsp): plain, without the write-watch check, as rc_stf (the GPU never keeps a copy
 * of a stack page). */
BB_HOT_INLINE void rc_vstf(uint64_t address, int size, BbVec v) {
#ifdef BB_RECOMP_STACK_FAST
    rc_vst_any(address, size, v);
#else
    rc_vst(address, size, v);
#endif
}
BB_HOT_INLINE BbVec rc_vld_relaxed(uint64_t address, int size) { return rc_vld_any(address, size); }
BB_RELAXED_INLINE void rc_vst_relaxed(uint64_t address, int size, BbVec v) {
    rc_vst_any(address, size, v);
    bb_note_store(address, (uint64_t)size);
}
/* `bytes` of v into *d; VEX forms zero the rest (the interpreter's vwrite). */
BB_HOT_INLINE void rc_vset(BbVec *d, BbVec v, int bytes, int vex) {
    switch (bytes) {
    case 32: *d = v; return;
    case 16: d->lo = v.lo; if (vex) d->hi = RC_HZERO; return;
    case 8:
        if (vex) { d->lo = (BbH)(BbH2du){RC_GET(v.lo, q, 0)}; d->hi = RC_HZERO; }
        else RC_SET(d->lo, q, 0, RC_GET(v.lo, q, 0));
        return;
    case 4:
        if (vex) { d->lo = (BbH)(BbH4su){RC_GET(v.lo, d, 0)}; d->hi = RC_HZERO; }
        else RC_SET(d->lo, d, 0, RC_GET(v.lo, d, 0));
        return;
    default: {
        BbVecA a = RC_TOA(*d);
        const BbVecA b = RC_TOA(v);
        memcpy(&a, &b, (size_t)bytes);
        if (vex && bytes < 32) memset((uint8_t *)&a + bytes, 0, (size_t)(32 - bytes));
        *d = RC_FROMA(a);
    }
    }
}
BB_HOT_INLINE BbVec rc_vgpr(uint64_t value) {
    BbVec v = RC_VZERO;
    v.lo = (BbH)(BbH2du){value};
    return v;
}
/* The old layout, for statements vector-halves.py keeps as they were (on BbVecA copies). */
BB_HOT_INLINE BbVecA rc_vlda(uint64_t address, int size) { return RC_TOA(rc_vld(address, size)); }
static inline void rc_vsta(uint64_t address, int size, BbVecA v) { rc_vst(address, size, RC_FROMA(v)); }
BB_HOT_INLINE void rc_vseta(BbVecA *d, BbVecA v, int bytes, int vex) {
    memcpy(d, &v, (size_t)bytes);
    if (vex && bytes < 32) memset((uint8_t *)d + bytes, 0, (size_t)(32 - bytes));
}
BB_HOT_INLINE BbVecA rc_vgpra(uint64_t value) { return RC_TOA(rc_vgpr(value)); }
#if defined(__aarch64__)
#include <arm_neon.h>
/* sqrtps and rsqrtps as vector-pack.py writes them. */
BB_HOT_INLINE BbH4sf rc_vsqrtf(BbH h) { return (BbH4sf)vsqrtq_f32((float32x4_t)(BbH4sf)h); }
#endif
#endif
/* recomp/relax-loads.py: a vector store with the write watch's filter check inline, as
 * rc_st_inl for scalar stores (the game's memcpy called the stub every 16 bytes). */
#if defined(BB_RECOMP_VECTOR_HALVES) && defined(BB_RECOMP_STORE_STUBS) && defined(__aarch64__)
BB_HOT_INLINE void rc_vst_inl(uint64_t address, int size, BbVec v) {
    rc_vfence_store();
    rc_vst_any(address, size, v);
    bb_note_inline(address, (uint64_t)size);
}
#else
#define rc_vst_inl rc_vst
#endif

/* cmpps predicates (the interpreter's fcompare). */
static inline int rc_fcompare(double a, double b, int predicate) {
    const int unordered = a != a || b != b;
    int r;
    switch (predicate & 7) {
    case 0: r = !unordered && a == b; break;
    case 1: r = !unordered && a < b; break;
    case 2: r = !unordered && a <= b; break;
    case 3: r = unordered; break;
    case 4: r = unordered || a != b; break;
    case 5: r = unordered || !(a < b); break;
    case 6: r = unordered || !(a <= b); break;
    default: r = !unordered; break;
    }
    if (predicate & 8) {
        switch (predicate & 7) {
        case 0: r = unordered || a == b; break;
        case 1: r = unordered || !(a >= b); break;
        case 2: r = unordered || !(a > b); break;
        case 3: r = 0; break;
        case 4: r = !unordered && a != b; break;
        case 5: r = !unordered && a >= b; break;
        case 6: r = !unordered && a > b; break;
        default: r = 1; break;
        }
    }
    return r;
}

/* roundss/roundps (the interpreter's round_mode): the mode from imm, or mxcsr with imm bit 2. */
static inline double rc_round_mode(double x, int imm, uint32_t mxcsr) {
    switch ((imm & 4) ? (int)((mxcsr >> 13) & 3) : imm & 3) {
    case 0: return __builtin_nearbyint(x);
    case 1: return __builtin_floor(x);
    case 2: return __builtin_ceil(x);
    default: return __builtin_trunc(x);
    }
}

/* Saturations of the pack and saturating add/sub instructions (the interpreter's). */
static inline int16_t rc_sat16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
static inline uint16_t rc_usat16(int32_t v) { return v > 65535 ? 65535 : v < 0 ? 0 : (uint16_t)v; }
static inline int8_t rc_sat8(int32_t v) { return v > 127 ? 127 : v < -128 ? -128 : (int8_t)v; }
static inline uint8_t rc_usat8(int32_t v) { return v > 255 ? 255 : v < 0 ? 0 : (uint8_t)v; }

/* rdtsc: the guest's 1.6 GHz counter, as bbcpu_tsc computes it (interp.c). */
#if defined(__aarch64__)
static inline uint64_t rc_tsc(void) {
    static uint64_t num, den;
    if (!__atomic_load_n(&den, __ATOMIC_ACQUIRE)) {
        uint64_t hz;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
        uint64_t x = BBCPU_TSC_HZ, y = hz ? hz : 24000000;
        while (y) { const uint64_t r = x % y; x = y; y = r; }
        num = BBCPU_TSC_HZ / x;
        __atomic_store_n(&den, (hz ? hz : 24000000) / x, __ATOMIC_RELEASE);
    }
    uint64_t counter;
#ifdef __SWITCH__
    /* Horizon lets EL0 read only the physical counter; a cntvct_el0 read gets the app killed by
     * the system with no fault record. */
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(counter));
#else
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(counter));
#endif
    return counter * num / __atomic_load_n(&den, __ATOMIC_ACQUIRE);
}
#else
#include <time.h>
static inline uint64_t rc_tsc(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return ((uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec) * 8 / 5;
}
#endif

/* comiss/ucomiss flags (the interpreter's comis). */
static inline uint64_t rc_comis(uint64_t f, double a, double b) {
    f &= ~(uint64_t)F_ARITH;
    if (a != a || b != b) f |= F_ZF | F_PF | F_CF;
    else if (a < b) f |= F_CF;
    else if (a == b) f |= F_ZF;
    return f;
}

#ifdef __cplusplus
}
#endif
/* BB_RECOMP_HIDDEN: what the generated code declares after this (the runtime's `rc`, the
 * functions' direct pointers d_X, the functions) is hidden: everything is linked into one
 * executable, so the code reaches them PC-relative rather than through the GOT (one load less at
 * every function entry for the image base and at every call for its pointer). */
#ifdef BB_RECOMP_HIDDEN
#pragma GCC visibility push(hidden)
#endif
#endif
