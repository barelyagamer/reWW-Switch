/* reT2T (Switch): the game's indirect calls (~5000 a frame) in a dozen instructions.
 *
 * recomp_types.h's macros noted every target in three counters that all guest threads share, tested the code range, asked for a
 * manual override, then the table, then the kernel's: ~60 instructions at each of 4800 call sites, and a cache line that moved
 * between the title's core and the sound thread's. Here a target found before is one load and one compare away; anything else,
 * the log lines for lost pointers included, is in recomp_manual.c (resot_icall_find). The memo entry is one 64-bit word, the guest
 * address below and the host function as an offset from the memo above, so no thread ever sees half of one.
 * Included at the end of the lifted code's recomp_types.h (CMakeLists.txt). -DRESOT_ICALL_SHORT=OFF: the macros as they were. */
#ifndef RESOT_ICALL_SHORT_H
#define RESOT_ICALL_SHORT_H
extern uint64_t g_resot_icall_memo[4096];
recomp_func_t resot_icall_find(uint32_t va);    /* 0: not a routine (already told in the log) */
static inline __attribute__((always_inline)) recomp_func_t resot_icall_target(uint32_t va)
{
    const uint64_t e = __atomic_load_n(&g_resot_icall_memo[(va * 0x9E3779B1u) >> 20], __ATOMIC_RELAXED);
    if (__builtin_expect((uint32_t)e == va, 1))
        return (recomp_func_t)((intptr_t)g_resot_icall_memo + (intptr_t)((int64_t)e >> 32));
    return resot_icall_find(va);
}
#undef RECOMP_ICALL
#define RECOMP_ICALL(xbox_va) do { \
    const uint32_t _va = (uint32_t)(xbox_va); \
    const recomp_func_t _fn = resot_icall_target(_va); \
    if (__builtin_expect(_fn != 0, 1)) RECOMP_ABI_CALL(_va, _fn); \
    else { g_esp += 4; eax = 0; } \
} while (0)
#undef RECOMP_ICALL_SAFE
#define RECOMP_ICALL_SAFE(xbox_va, saved_esp) do { \
    const uint32_t _va = (uint32_t)(xbox_va); \
    const recomp_func_t _fn = resot_icall_target(_va); \
    if (__builtin_expect(_fn != 0, 1)) RECOMP_ABI_CALL(_va, _fn); \
    else { g_esp = (saved_esp); eax = 0; } \
} while (0)
#undef RECOMP_ICALL_SAFE_CC
#define RECOMP_ICALL_SAFE_CC(xbox_va, saved_esp) do { (void)(saved_esp); RECOMP_ICALL(xbox_va); } while (0)
#undef RECOMP_ICALL_SAFE_AT
#define RECOMP_ICALL_SAFE_AT(xbox_va, saved_esp, site) RECOMP_ICALL_SAFE(xbox_va, saved_esp)
#undef RECOMP_ICALL_SAFE_AT_CC
#define RECOMP_ICALL_SAFE_AT_CC(xbox_va, saved_esp, site) RECOMP_ICALL_SAFE_CC(xbox_va, saved_esp)
#undef RECOMP_ITAIL
#define RECOMP_ITAIL(xbox_va) do { \
    const uint32_t _va = (uint32_t)(xbox_va); \
    const recomp_func_t _fn = resot_icall_target(_va); \
    if (__builtin_expect(_fn != 0, 1)) RECOMP_ABI_CALL(_va, _fn); \
    else { g_esp += 4; g_eax = 0; } \
} while (0)
#endif
