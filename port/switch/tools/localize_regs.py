#!/usr/bin/env python3
"""Register localization for lifted sources (rePOP Switch build).

The lifted code keeps the x86 registers in thread-local globals (g_eax ...),
and every guest memory access is a volatile load or store. A volatile store
may alias any global as far as the compiler knows, so after every guest store
it wrote the registers back and loaded them again: a one-line `mov` became
three to five dependent memory operations (console run 20 profile: the title
thread is ~72% lifted code).

This rewrite gives each lifted function local copies of eax..edi (not ebp,
which the lifter already localizes). They are loaded from the globals on
entry and stored back before every call out and every return, and loaded
again after a call returns:

  * RECOMP_ABI_CALL (direct calls; the indirect-call macros use it as well)
    is redefined to store, call and reload;
  * direct calls `sub_X();` (tail jumps, guarded indirect arms, entry hooks)
    are wrapped the same way, `sub_X(); return;` stores once and returns;
  * every `return;` and the end of every function store first.

Header macros that name g_esp/g_eax directly (indirect-call failure paths)
expand inside the functions after `g_eax` and friends are redefined to the
locals, so they update the copies. Nothing else in the lifted code reads the
register globals between calls (checked: helpers in recomp_types.h touch
them only through macros).

usage: localize_regs.py <in.c> <out.c> [--label-barrier]

--label-barrier (run 28, the unfolded files, whose guest memory accesses are
plain rather than volatile -- CMake RESOT_PLAIN_MEM): every loop header -- a
label (`loc_X: ;`) that some later `goto` in its function jumps back to
(jump tables are explicit gotos too) -- becomes a compiler memory barrier, so
a loop polling a value another thread writes (a lock, a GPU fence) still
reads memory each time round, as with volatile. Forward-only labels stay
plain: no loop runs through them, and a barrier at every label (one per 5-10
x86 instructions) left the compiler nothing to optimize. The guest memory
base is read into a local once per function (XBOX_PTR redefined to use it):
a barrier would otherwise reload it.
"""
import os
import re
import sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fp_static
import fix_flag_joins
import xmmlive

REGS = ["eax", "ecx", "edx", "esp", "ebx", "esi", "edi"]
# reWW --pinned (CMake RESOT_PIN_REGS): the guest's eax..edi and esp are global
# register variables (x19..x25, compat/switch_prelude.h), the same registers in
# every function and in the runtime. L_eax is then just another name for g_eax:
# no per-function copies, and RL_OUT/RL_IN/RLCALL reduce to self-assignments.
PINNED = "--pinned" in sys.argv[3:]

PRELUDE = []
PRELUDE.append("/* RE-SoT: register localization (port/switch/tools/localize_regs.py). */")
PRELUDE.append("#ifndef RESOT_RL_HELPERS")
PRELUDE.append("#define RESOT_RL_HELPERS")
# Run 30 (Switch): each register global is one load or store off the thread
# pointer (read once per function), its offset folded into the instruction
# (R_AARCH64_TLSLE_LDST32_TPREL_LO12; the registers sit in the TLS block's
# first 4 KB, see CMakeLists -mtls-size=12). GCC itself emits add+ldr per
# access. The memory clobber keeps them where RL_OUT/RL_IN put them: around
# calls and returns.
PRELUDE.append("#if defined(__aarch64__) && defined(__SWITCH__)")
for r in REGS:
    # Run 48 (reWW): keep the load VOLATILE. A non-volatile form (memory
    # clobber kept, so GCC could drop dead reloads; -2.7% text) passed the
    # plain and the PGO-generate builds, but the PGO+LTO build then recursed
    # without end in sub_000BB040 (a tree walk) 2 s after boot, every start;
    # back to volatile, the same build ran. Do not retry it without finding why.
    if PINNED:
        PRELUDE.append("static inline uint32_t rl_ld_%s(void) { return g_%s; }" % (r, r))
        PRELUDE.append("static inline void rl_st_%s(uint32_t v) { g_%s = v; }" % (r, r))
        continue
    PRELUDE.append('static inline uint32_t rl_ld_%s(void) { uint32_t v; __asm__ __volatile__("ldr %%w0, [%%1, #:tprel_lo12:g_%s]" : "=r"(v) : "r"(__builtin_thread_pointer()) : "memory"); return v; }' % (r, r))
    PRELUDE.append('static inline void rl_st_%s(uint32_t v) { __asm__ __volatile__("str %%w0, [%%1, #:tprel_lo12:g_%s]" :: "r"(v), "r"(__builtin_thread_pointer()) : "memory"); }' % (r, r))
# Run 31: the x87 stack (g_fp_stack[8], g_fp_top) the same way, for the
# functions localize_fp() picks; offsets folded into ldr/str d (8-aligned).
PRELUDE.append('static inline int rl_ld_fpt(void) { int v; __asm__ __volatile__("ldr %w0, [%1, #:tprel_lo12:g_fp_top]" : "=r"(v) : "r"(__builtin_thread_pointer()) : "memory"); return v; }')
PRELUDE.append('static inline void rl_st_fpt(int v) { __asm__ __volatile__("str %w0, [%1, #:tprel_lo12:g_fp_top]" :: "r"(v), "r"(__builtin_thread_pointer()) : "memory"); }')
for k in range(8):
    PRELUDE.append('static inline double rl_ld_fps%d(void) { double v; __asm__ __volatile__("ldr %%d0, [%%1, #:tprel_lo12:g_fp_stack+%d]" : "=w"(v) : "r"(__builtin_thread_pointer()) : "memory"); return v; }' % (k, 8 * k))
    PRELUDE.append('static inline void rl_st_fps%d(double v) { __asm__ __volatile__("str %%d0, [%%1, #:tprel_lo12:g_fp_stack+%d]" :: "w"(v), "r"(__builtin_thread_pointer()) : "memory"); }' % (k, 8 * k))
PRELUDE.append('static inline uint32_t rl_ld_fpcw(void) { uint32_t v; __asm__ __volatile__("ldrh %w0, [%1, #:tprel_lo12:g_fp_control_word]" : "=r"(v) : "r"(__builtin_thread_pointer()) : "memory"); return v; }')
PRELUDE.append("#else")
PRELUDE.append("static inline uint32_t rl_ld_fpcw(void) { return g_fp_control_word; }")
PRELUDE.append("static inline int rl_ld_fpt(void) { return g_fp_top; }")
PRELUDE.append("static inline void rl_st_fpt(int v) { g_fp_top = v; }")
for k in range(8):
    PRELUDE.append("static inline double rl_ld_fps%d(void) { return g_fp_stack[%d]; }" % (k, k))
    PRELUDE.append("static inline void rl_st_fps%d(double v) { g_fp_stack[%d] = v; }" % (k, k))
for r in REGS:
    PRELUDE.append("static inline uint32_t rl_ld_%s(void) { return g_%s; }" % (r, r))
    PRELUDE.append("static inline void rl_st_%s(uint32_t v) { g_%s = v; }" % (r, r))
PRELUDE.append("#endif")
PRELUDE.append("#endif")
for r in REGS:
    PRELUDE.append("#undef %s" % r)
    PRELUDE.append("#define %s L_%s" % (r, r))
    if PINNED:
        PRELUDE.append("#define L_%s g_%s" % (r, r))
    else:
        PRELUDE.append("#define g_%s L_%s" % (r, r))
# Run 45 (Switch): SSE registers xmm0..xmm7 in locals too (--xmm), for the
# functions localize_xmm() picks. Plain C copies of the 16-byte thread-locals
# (the lifted file is compiled with -include recomp_funcs.h, which declares
# them); only the registers a function names are synced around its calls and
# returns, the others stay in the thread-locals the callee sees.
PRELUDE.append("#ifndef RESOT_RL_XMM_HELPERS")
PRELUDE.append("#define RESOT_RL_XMM_HELPERS")
for k in range(8):
    PRELUDE.append("static inline RecompXmm rl_ld_xmm%d(void) { return g_xmm%d; }" % (k, k))
    PRELUDE.append("static inline void rl_st_xmm%d(RecompXmm v) { g_xmm%d = v; }" % (k, k))
PRELUDE.append("typedef float RlV __attribute__((vector_size(16)));")
PRELUDE.append("static inline RlV rl_v_from_x(RecompXmm x) { RlV v; __builtin_memcpy(&v, &x, 16); return v; }")
PRELUDE.append("static inline RlV rl_v_from_v(RlV v) { return v; }")
PRELUDE.append("static inline RecompXmm rl_u(RlV v) { RecompXmm x; __builtin_memcpy(&x, &v, 16); return x; }")
PRELUDE.append("static inline RlV rl_vs(float f) { return (RlV){f, 0.0f, 0.0f, 0.0f}; }")
PRELUDE.append("static inline RlV rl_vz(void) { return (RlV){0.0f, 0.0f, 0.0f, 0.0f}; }")
# Run 48 (Switch, reWW): the packed SSE helpers in recomp_types.h are lane-wise
# C on the RecompXmm union, which GCC keeps in integer register pairs: in a
# vector-localized function every movaps/shufps/mulps went vector -> x0:x1 ->
# lanes -> vector again (sub_004893DE, a 4x4 matrix product: ~300 AArch64
# instructions for 69 x86 ones, 2.8% of the title thread on the console).
# xmm_vec_line() now rewrites the common ones on vector registers to these
# helpers on RlV: one 16-byte load/store (ldr/str q), constant-mask shuffles
# (dup/zip/ext), lane-wise + - * / as NEON ops. Same results bit for bit: the
# same IEEE single operations per lane, the same lane selection, MINPS/MAXPS's
# second-operand tie-break kept as a compare-and-select. Files whose guest
# memory stays volatile (the folded ones: no --label-barrier) build the memory
# forms from MEM32 lanes as before.
PRELUDE.append("typedef int32_t RlVi __attribute__((vector_size(16)));")
PRELUDE.append("typedef uint64_t RlVq __attribute__((vector_size(16)));")
for k in range(8):
    PRELUDE.append("static inline RlV rlv_ld_xmm%d(void) { RlV v; __builtin_memcpy(&v, (const void *)&g_xmm%d, 16); return v; }" % (k, k))
    PRELUDE.append("static inline void rlv_st_xmm%d(RlV v) { __builtin_memcpy((void *)&g_xmm%d, &v, 16); }" % (k, k))
PRELUDE.append("static inline RlV rlv_and(RlV a, RlV b) { return (RlV)((RlVi)a & (RlVi)b); }")
PRELUDE.append("static inline RlV rlv_or(RlV a, RlV b) { return (RlV)((RlVi)a | (RlVi)b); }")
PRELUDE.append("static inline RlV rlv_xor(RlV a, RlV b) { return (RlV)((RlVi)a ^ (RlVi)b); }")
PRELUDE.append("static inline RlV rlv_andn(RlV a, RlV b) { return (RlV)(~(RlVi)a & (RlVi)b); }")
PRELUDE.append("static inline RlV rlv_min(RlV a, RlV b) { RlVi m = a < b; return (RlV)((m & (RlVi)a) | (~m & (RlVi)b)); }")
PRELUDE.append("static inline RlV rlv_max(RlV a, RlV b) { RlVi m = a > b; return (RlV)((m & (RlVi)a) | (~m & (RlVi)b)); }")
PRELUDE.append("static inline RlV rlv_unpacklo(RlV a, RlV b) { return __builtin_shufflevector(a, b, 0, 4, 1, 5); }")
PRELUDE.append("static inline RlV rlv_unpackhi(RlV a, RlV b) { return __builtin_shufflevector(a, b, 2, 6, 3, 7); }")
PRELUDE.append("static inline RlV rlv_movlh(RlV a, RlV b) { return __builtin_shufflevector(a, b, 0, 1, 4, 5); }")
PRELUDE.append("static inline RlV rlv_movhl(RlV a, RlV b) { return __builtin_shufflevector(a, b, 6, 7, 2, 3); }")
PRELUDE.append("#define rlv_shuf(a, b, imm) __builtin_shufflevector((a), (b), (imm) & 3, ((imm) >> 2) & 3, 4 + (((imm) >> 4) & 3), 4 + (((imm) >> 6) & 3))")
# reWW (console run 7 follow-up): --split-mem. MEMn(reg + off) compiled to
# add w, wreg, #off + ldr [base, w, uxtw] (the 32-bit wrap of reg + off): two
# instructions per access, and no sharing of base + reg between offsets. The
# split form adds the zero-extended register and the signed offset to the base
# separately: one add per register value, then ldr [x, #off]. Differs only if
# reg + off wraps past 4 GB, which no valid guest pointer does.
PRELUDE.append("#define RLM_P(r, o) ((uintptr_t)L_membase + (uintptr_t)(uint32_t)(r) + (uintptr_t)(intptr_t)(int32_t)(o))")
for nm, ty in (("MEM8", "uint8_t"), ("MEM16", "uint16_t"), ("MEM32", "uint32_t"), ("SMEM8", "int8_t"),
               ("SMEM16", "int16_t"), ("SMEM32", "int32_t"), ("SMEM64", "int64_t"), ("MEMF", "float"), ("MEMD", "double")):
    PRELUDE.append("#define %s_R(r, o) (*(%s *)RLM_P(r, o))" % (nm, ty))
PRELUDE.append("#ifdef RLV_PLAIN_MEM")
PRELUDE.append("static inline RlV rlv_mem_p(const void *p) { RlV v; __builtin_memcpy(&v, p, 16); return v; }")
PRELUDE.append("static inline void rlv_store_p(void *p, RlV v) { __builtin_memcpy(p, &v, 16); }")
PRELUDE.append("static inline RlV rlv_ldhalf_p(RlV v, const void *p, int h) { uint64_t x; __builtin_memcpy(&x, p, 8); RlVq q = (RlVq)v; q[h] = x; return (RlV)q; }")
PRELUDE.append("static inline void rlv_sthalf_p(void *p, RlV v, int h) { uint64_t x = ((RlVq)v)[h]; __builtin_memcpy(p, &x, 8); }")
# Macros, so XBOX_PTR is the function's own (L_membase, read once per function).
PRELUDE.append("#define rlv_mem(a) rlv_mem_p((const void *)XBOX_PTR(a))")
PRELUDE.append("#define rlv_store(a, v) rlv_store_p((void *)XBOX_PTR(a), (v))")
PRELUDE.append("#define rlv_ldhalf(v, a, h) rlv_ldhalf_p((v), (const void *)XBOX_PTR(a), (h))")
PRELUDE.append("#define rlv_sthalf(a, v, h) rlv_sthalf_p((void *)XBOX_PTR(a), (v), (h))")
PRELUDE.append("#else")
PRELUDE.append("static inline RlV rlv_mem(uint32_t a) { RlVi t = {(int32_t)MEM32(a), (int32_t)MEM32(a + 4), (int32_t)MEM32(a + 8), (int32_t)MEM32(a + 12)}; return (RlV)t; }")
PRELUDE.append("static inline void rlv_store(uint32_t a, RlV v) { RlVi t = (RlVi)v; MEM32(a) = (uint32_t)t[0]; MEM32(a + 4) = (uint32_t)t[1]; MEM32(a + 8) = (uint32_t)t[2]; MEM32(a + 12) = (uint32_t)t[3]; }")
PRELUDE.append("static inline RlV rlv_ldhalf(RlV v, uint32_t a, int h) { RlVi t = (RlVi)v; t[2 * h] = (int32_t)MEM32(a); t[2 * h + 1] = (int32_t)MEM32(a + 4); return (RlV)t; }")
PRELUDE.append("static inline void rlv_sthalf(uint32_t a, RlV v, int h) { RlVi t = (RlVi)v; MEM32(a) = (uint32_t)t[2 * h]; MEM32(a + 4) = (uint32_t)t[2 * h + 1]; }")
PRELUDE.append("#endif")
PRELUDE.append("#endif")
# reWW (ship fight): RECOMP_FP_PC's rounding to 24 bits with its range test in the
# exponent field: |x| in [2^-126, 2^127) is a plain float cast, as in
# recomp_fp_round24; zero keeps itself; the rest takes that function, out of line.
# (Inlined whole after every x87 operation it was ~45 instructions: 3522 for
# sub_00489527, one matrix inverse.) Used by functions that are mostly x87 arithmetic.
PRELUDE.append("extern double rl_round24_slow(double x);")
PRELUDE.append("static inline double rl_round24(double x) { uint64_t b; __builtin_memcpy(&b, &x, 8); "
               "if (__builtin_expect(((uint32_t)(b >> 52) & 0x7FFu) - 897u <= 252u, 1)) return (double)(float)x; "
               "if (x == 0.0) return x; return rl_round24_slow(x); }")
PRELUDE.append("#define RL_FP_PC_FAST(x) ((g_fp_control_word & 0x300u) ? (double)(x) : rl_round24(x))")
PRELUDE.append("extern void rl_xmm_trap(const char *fn, uint32_t bits);")
PRELUDE.append("static inline RlV rlv_bad(void) { return (RlV)(RlVi){0x7FE5A5A5, 0x7FE5A5A5, 0x7FE5A5A5, 0x7FE5A5A5}; }")
PRELUDE.append("static inline void rl_xmm_chk(float f, const char *fn) { uint32_t b; __builtin_memcpy(&b, &f, 4); if (__builtin_expect((b & 0x7FFFFFFFu) == 0x7FE5A5A5u, 0)) rl_xmm_trap(fn, b); }")
PRELUDE.append("#define rl_v(e) _Generic((e), RecompXmm: rl_v_from_x, default: rl_v_from_v)(e)")
PRELUDE.append("#define RL_OUT_XMM() ((void)0)")
PRELUDE.append("#define RL_IN_XMM() ((void)0)")
PRELUDE.append("#define RL_OUTT_XMM() RL_OUT_XMM()")
PRELUDE.append("#define RL_OUTR_XMM() RL_OUT_XMM()")
PRELUDE.append("#define RL_OUT_FP() ((void)0)")
PRELUDE.append("#define RL_IN_FP() ((void)0)")
PRELUDE.append("#define RL_IN_CW() ((void)0)")
PRELUDE.append("#define RL_OUT() (RL_OUT_FP(), RL_OUT_XMM(), " + ", ".join("rl_st_%s(L_%s)" % (r, r) for r in REGS) + ")")
PRELUDE.append("#define RL_OUTT() (RL_OUT_FP(), RL_OUTT_XMM(), " + ", ".join("rl_st_%s(L_%s)" % (r, r) for r in REGS) + ")")
PRELUDE.append("#define RL_OUTR() (RL_OUT_FP(), RL_OUTR_XMM(), " + ", ".join("rl_st_%s(L_%s)" % (r, r) for r in REGS) + ")")
PRELUDE.append("#define RL_IN() (RL_IN_FP(), RL_IN_CW(), RL_IN_XMM(), " + ", ".join("L_%s = rl_ld_%s()" % (r, r) for r in REGS) + ")")
PRELUDE.append("#undef RECOMP_ABI_CALL")
PRELUDE.append("#define RECOMP_ABI_CALL(va, fn) do { RL_OUT(); (fn)(); RL_IN(); } while (0)")
PRELUDE_TEXT = "\n".join(PRELUDE) + "\n"

DECL = "    uint32_t " + ", ".join("L_%s = rl_ld_%s()" % (r, r) for r in REGS) + ";\n"

# reWW memory look-ahead (after Chansey's renut_nx_ultimate_base memory predictor,
# docs/memory-predictor.md): --prefetch-rules=<file>, lines "sub_X loc_Y <C code>",
# put the code right after label loc_Y of sub_X. The code asks for data a few loop
# steps before the game reads it: PF(a) prefetches guest address a (a hint: never
# faults, changes nothing), PK(a) reads a guest word only inside mapped RAM (else
# 0) to follow pointers ahead. PF_ON is a global switch (A/B runs).
PREFETCH = {}
PRELUDE.append("extern volatile int g_resot_pf_on;")
PRELUDE.append("#define PF_ON __builtin_expect(g_resot_pf_on, 1)")
PRELUDE.append("#define PF(a) __builtin_prefetch((const void *)((uintptr_t)(uint32_t)(a) + g_xbox_mem_base_ro))")
PRELUDE.append("#define PK(a) resot_pk((uint32_t)(a))")
PRELUDE.append("static inline __attribute__((always_inline)) uint32_t resot_pk(uint32_t a) "
               "{ return a - 0x10000u < 0x3FEFFFCu ? *(const uint32_t *)((uintptr_t)a + g_xbox_mem_base_ro) : 0u; }")
# Linked lists of node (+0 next, +4 item) (2026-12-23): a second pointer runs PF_FAR nodes in front of the
# game's and asks for each item; the item PF_MID nodes in front (in the cache by then) is handed back so the
# rule can ask for what it points to. The links are cheap to follow (16-byte nodes side by side, no samples
# on them in console run 18); the items were not, and 2-3 nodes ahead was far too late for them.
PRELUDE.append("typedef struct { uint32_t node, k, item[16]; } ResotWalk; extern ResotWalk g_resot_walk[4];")
PRELUDE.append("#define PF_FAR 12u\n#define PF_MID 6u")
PRELUDE.append("static inline __attribute__((always_inline)) void resot_walk_start(ResotWalk *w, uint32_t node) "
               "{ uint32_t i, it; for (i = 0; i < PF_FAR; i++) { it = PK(node + 4u); w->item[i] = it; PF(it); PF(it + 64u); node = PK(node); } "
               "w->node = node; w->k = 0; }")
PRELUDE.append("static inline __attribute__((always_inline)) uint32_t resot_walk_next(ResotWalk *w) "
               "{ uint32_t k = w->k++, it = PK(w->node + 4u); w->item[(k + PF_FAR) & 15u] = it; PF(it); PF(it + 64u); "
               "w->node = PK(w->node); return w->item[(k + PF_MID) & 15u]; }")
# reT2T: short forms of the game's particle loop (sub_0042C2D0), called by prefetch_rules.txt. Points are three floats;
# read as 8 + 4 bytes, the way they were written, so that the A57 can forward them from its store queue.
PRELUDE.append("#ifndef RESOT_RL_POINTS")
PRELUDE.append("#define RESOT_RL_POINTS")
PRELUDE.append("#define RP(a) ((uint8_t *)((uintptr_t)(uint32_t)(a) + g_xbox_mem_base_ro))")
PRELUDE.append("extern uint32_t resot_mesh_tris(uint32_t frame, uint32_t out, uint32_t nrm, uint32_t tri, uint32_t def, uint32_t uvoff);")
PRELUDE.append("extern uint32_t resot_box_outside(uint32_t obj, uint32_t box);")
PRELUDE.append("extern int resot_save_own_place(void);")
PRELUDE.append("extern uint32_t resot_fire_book(uint32_t part, uint32_t emit, uint32_t obj); extern uint32_t resot_fire_steps(uint32_t rest, uint32_t time, uint32_t out); extern uint64_t resot_test_clock(uint64_t now);")
PRELUDE.append("static inline __attribute__((always_inline)) RlV rl_pt(uint32_t a) { uint64_t lo; float z; __builtin_memcpy(&lo, RP(a), 8); "
               "__builtin_memcpy(&z, RP(a) + 8, 4); RlVq q = (RlVq)rl_vs(z); return (RlV)__builtin_shufflevector((RlVq){lo, 0}, q, 0, 2); }")
PRELUDE.append("static inline __attribute__((always_inline)) void rl_pt_st(uint32_t a, RlV v) { uint64_t lo = ((RlVq)v)[0]; float z = v[2]; "
               "__builtin_memcpy(RP(a), &lo, 8); __builtin_memcpy(RP(a) + 8, &z, 4); }")
# to = from * k
PRELUDE.append("static inline __attribute__((always_inline)) void rl_pt_scale(uint32_t to, uint32_t from, float k) { rl_pt_st(to, (RlV){k, k, k, k} * rl_pt(from)); }")
# u, v = c * u + s * v, c * v + (0 - s) * u
PRELUDE.append("static inline __attribute__((always_inline)) void rl_pt_turn(uint32_t u, uint32_t v, float c, float s) { "
               "RlV U = rl_pt(u), V = rl_pt(v), C = {c, c, c, c}, S = {s, s, s, s}; float m = 0.0f - s; RlV M = {m, m, m, m}; "
               "rl_pt_st(u, C * U + S * V); rl_pt_st(v, C * V + M * U); }")
# the four corners p - u - v, p - u + v, p + u + v, p + u - v
PRELUDE.append("static inline __attribute__((always_inline)) void rl_pt_quad(uint32_t o, uint32_t p, uint32_t u, uint32_t v) { "
               "RlV P = rl_pt(p), U = rl_pt(u), V = rl_pt(v), A = P - U, B = P + U, r; "
               "r = A - V; __builtin_memcpy(RP(o), &r, 16); r = A + V; __builtin_memcpy(RP(o) + 12, &r, 16); "
               "r = B + V; __builtin_memcpy(RP(o) + 24, &r, 16); rl_pt_st(o + 36u, B - V); }")
PRELUDE.append("#endif")
PRELUDE_TEXT = "\n".join(PRELUDE) + "\n"

FUNC_START = re.compile(r"^void ([A-Za-z_][0-9A-Za-z_]*)\(void\)\s*$")
LABEL = re.compile(r"^(loc_[0-9A-Fa-f]+): ;")
GOTO = re.compile(r"\bgoto (loc_[0-9A-Fa-f]+);")
FP_USE = re.compile(r"\b(fp_push|fp_pop|fp_top|fp_st1?|g_fp_top|g_fp_stack)\b")
SYNC_POINT = re.compile(r"\b(sub_[0-9A-Fa-f]+[A-Za-z0-9_]*\(\);|RECOMP_ABI_CALL|RECOMP_ICALL|RECOMP_ITAIL|return;)")
FP_LOCAL_OPEN = (
    "    double L_fps[8] = {" + ", ".join("rl_ld_fps%d()" % k for k in range(8)) + "}; int L_fpt = rl_ld_fpt();\n"
    "#define g_fp_top L_fpt\n#define g_fp_stack L_fps\n"
    "#undef RL_OUT_FP\n#define RL_OUT_FP() (rl_st_fpt(L_fpt), " + ", ".join("rl_st_fps%d(L_fps[%d])" % (k, k) for k in range(8)) + ")\n"
    "#undef RL_IN_FP\n#define RL_IN_FP() (L_fpt = rl_ld_fpt(), " + ", ".join("L_fps[%d] = rl_ld_fps%d()" % (k, k) for k in range(8)) + ")")
FP_LOCAL_CLOSE = "#undef g_fp_top\n#undef g_fp_stack\n#undef RL_OUT_FP\n#define RL_OUT_FP() ((void)0)\n#undef RL_IN_FP\n#define RL_IN_FP() ((void)0)"


FP_PC = re.compile(r"\bRECOMP_FP_PC\(")
CW_WRITE = re.compile(r"\bg_fp_control_word\s*=[^=]")
CW_OPEN = ("    uint32_t L_fpcw = rl_ld_fpcw();\n#define g_fp_control_word L_fpcw\n"
           "#undef RL_IN_CW\n#define RL_IN_CW() (L_fpcw = rl_ld_fpcw())")
CW_CLOSE = "#undef g_fp_control_word\n#undef RL_IN_CW\n#define RL_IN_CW() ((void)0)"


def localize_cw(lines):
    """Run 33: the x87 control word read once per function (and after each
    call) by every RECOMP_FP_PC: functions that only read it. One that loads
    it (fldcw: an assignment) keeps the thread-local."""
    code = [l.partition("/*")[0] for l in lines]
    return sum(len(FP_PC.findall(l)) for l in code) >= 3 and not any(CW_WRITE.search(l) for l in code)


def localize_fp(lines):
    """Run 31: keep the x87 stack in locals when the function does much more
    x87 work than it has calls and returns (each of those syncs 9 values to
    the thread-local stack and back: x87 results come back in st0)."""
    ops = sum(len(FP_USE.findall(l.partition("/*")[0])) for l in lines)
    syncs = sum(len(SYNC_POINT.findall(l.partition("/*")[0])) for l in lines)
    return ops >= 8 and ops >= 4 * (syncs + 1)
XMM_USE = re.compile(r"\bxmm([0-7])\b")


def localize_xmm(lines):
    """Run 45: the xmm registers a function names, if it uses them much more
    than it syncs them (each call stores and reloads every one of them, each
    return stores them). Returns the sorted register numbers, or []."""
    used, ops, syncs = set(), 0, 0
    for l in lines:
        code = l.partition("/*")[0]
        for m in XMM_USE.finditer(code):
            used.add(int(m.group(1)))
            ops += 1
        syncs += len(SYNC_POINT.findall(code))
    if not used or ops < 6 or ops < len(used) * (syncs + 1):
        return []
    return sorted(used)


def xmm_open(regs, vec=()):
    plain = [k for k in regs if k not in vec]
    decl = ""
    if plain:
        decl += "    RecompXmm " + ", ".join("L_xmm%d = rl_ld_xmm%d()" % (k, k) for k in plain) + ";\n"
    if vec:
        decl += "    RlV " + ", ".join("L_xmm%d = rlv_ld_xmm%d()" % (k, k) for k in vec) + ";\n"
    defs = "".join("#define g_xmm%d L_xmm%d\n" % (k, k) for k in regs)
    st = lambda k: ("rlv_st_xmm%d(L_xmm%d)" if k in vec else "rl_st_xmm%d(L_xmm%d)") % (k, k)
    ld = lambda k: ("L_xmm%d = rlv_ld_xmm%d()" if k in vec else "L_xmm%d = rl_ld_xmm%d()") % (k, k)
    return (decl + defs +
            "#undef RL_OUT_XMM\n#define RL_OUT_XMM() (" + ", ".join(st(k) for k in regs) + ")\n"
            "#undef RL_IN_XMM\n#define RL_IN_XMM() (" + ", ".join(ld(k) for k in regs) + ")")


# Run 47 (Switch): a localized xmm register as a 128-bit vector (RlV) instead
# of the RecompXmm union, which GCC keeps in a pair of integer registers (each
# movss/addss then costs fmov+bfi/bfxil moves). Lane access .f[k] becomes the
# vector subscript; a whole-register assignment converts its value with rl_v,
# a whole-register read with rl_u. Not for registers whose address is taken
# (XMM_LOAD_LOW/HIGH, &xmmN).
# Run 48: a whole-statement movlps/movhps load (XMM_LOAD_LOW/HIGH(xmmN, a);)
# is rewritten to a lane-pair insert (rlv_ldhalf), so it no longer keeps its
# register out of the vector form; any other use of the load macros does.
XMM_ADDR = re.compile(r"(XMM_LOAD_(LOW|HIGH)\(\s*xmm([0-7])\b|&\s*\(?\s*xmm([0-7])\b)")
XMM_LOAD_STMT = re.compile(r"^\s*XMM_LOAD_(LOW|HIGH)\(\s*xmm([0-7])\s*,(.*)\);\s*$")


# reWW (ship fight, console run 18): --xmm-live=<file> (tools/xmmlive.py): which xmm
# lanes each lifted function reads, writes and leaves behind for a caller. With it a
# local xmm register is stored only where somebody can still read the value: at a call
# if the callee reads it or it is needed afterwards and the callee may leave it alone,
# at a return if a caller reads it; it is loaded only where it is live. Registers that
# are not live on entry start as zero instead of a load.
# --xmm-trap (test builds): every value dropped that way becomes a marked NaN instead,
# and each statement that uses a register checks for the mark (rl_xmm_trap logs it).
XLIVE = {}
XTRAP = False


def load_xlive(path):
    for l in open(path):
        p = l.split()
        if len(p) == 5:
            XLIVE[p[0]] = tuple(int(x, 16) for x in p[1:])


def xlive_info(name):
    if name in XLIVE:
        return XLIVE[name]
    return xmmlive.ALL, xmmlive.ALL, 0, xmmlive.ALL


class XmmPlan:
    """Where one function has to store and load its local xmm registers."""

    def __init__(self, fn, lines):
        self.out = (XLIVE.get(fn + "_gen") or XLIVE[fn])[3]
        b = xmmlive.Body(lines)
        self.entry, self.after = b.live(xlive_info, self.out)
        self.entry = xmmlive.fold(self.entry[0]) if lines else self.out
        self.call, self.b = b.call, b
        if b.unsafe:
            self.out = self.entry = xmmlive.ALL
            self.after = [xmmlive.ALL] * len(lines)
        self.ist = self.ild = self.tst = 0      # indirect calls; tail calls
        self.syncs = 0
        for i, c in enumerate(b.call):
            if c is None:
                continue
            u, m, k, _ = xlive_info(c)
            st, ld = u | (self.after[i] & ~k), self.after[i] & m
            code = xmmlive.strip(lines[i])
            if CALL_RET.search(code):
                self.tst |= st
            elif not (ABI_CALL.search(code) and c in CALL_SUMMARY):
                self.ist |= st | ld
                self.ild |= ld
        self.returns = sum(bool(x) for x in b.ret) + 1

    def regs(self, mask, regs):
        return [k for k in regs if mask & xmmlive.full(k)]

    def call_sets(self, i, callee):
        u, m, k, _ = xlive_info(callee)
        return u | (self.after[i] & ~k), self.after[i] & m, m

    def cost(self, used):
        n = len(self.regs(self.out, used)) * self.returns + len(self.regs(self.entry, used))
        for i, c in enumerate(self.call):
            if c:
                st, ld, _ = self.call_sets(i, c)
                n += len(self.regs(st, used)) + len(self.regs(ld, used))
        return n


def xmm_open_live(plan, regs, vec):
    decl, st, ld, po = [], {}, {}, {}
    for k in regs:
        v = k in vec
        st[k] = ("rlv_st_xmm%d(L_xmm%d)" if v else "rl_st_xmm%d(L_xmm%d)") % (k, k)
        ld[k] = ("L_xmm%d = rlv_ld_xmm%d()" if v else "L_xmm%d = rl_ld_xmm%d()") % (k, k)
        bad = "rlv_bad()" if v else "rl_u(rlv_bad())"
        po[k] = "rlv_st_xmm%d(rlv_bad())" % k, "L_xmm%d = %s" % (k, bad)
        live = plan.entry & xmmlive.full(k)
        init = ("rlv_ld_xmm%d()" if v else "rl_ld_xmm%d()") % k if live else (
            bad if XTRAP else ("rl_vz()" if v else "rl_u(rl_vz())"))
        decl.append("%s L_xmm%d = %s;" % ("RlV" if v else "RecompXmm", k, init))

    def seq(mask, what, trap):
        s = [what[k] if mask & xmmlive.full(k) else po[k][trap] for k in regs
             if XTRAP or mask & xmmlive.full(k)]
        return "(" + ", ".join(s + ["(void)0"]) + ")"
    return ("    " + " ".join(decl) + "\n" + "".join("#define g_xmm%d L_xmm%d\n" % (k, k) for k in regs) +
            "#undef RL_OUT_XMM\n#define RL_OUT_XMM() %s\n" % seq(plan.ist, st, 0) +
            "#undef RL_IN_XMM\n#define RL_IN_XMM() %s\n" % seq(plan.ild, ld, 1) +
            "#undef RL_OUTT_XMM\n#define RL_OUTT_XMM() %s\n" % seq(plan.tst, st, 0) +
            "#undef RL_OUTR_XMM\n#define RL_OUTR_XMM() %s" % seq(plan.out, st, 0))


XCHK_USE = re.compile(r"^\s*(?:MEMF(?:_R)?\(.*\) = [^;]*L_xmm|_fca = |rlv_st|XMM_STORE|e\w\w = \(int32_t\))")


def xmm_trap_line(line, fn):
    """--xmm-trap: check the low lane wherever a local vector register leaves the registers."""
    code, sep, comment = line.partition("/*")
    if not XCHK_USE.match(code):
        return line
    chk = ["rl_xmm_chk(L_xmm%s[0], \"%s\");" % (k, fn) for k in sorted(set(re.findall(r"L_xmm([0-7])\[0\]", code)))]
    m = re.match(r"^\s*rlv_store\(.*, L_xmm([0-7])\);", code)
    if m:
        chk += ["rl_xmm_chk(L_xmm%s[%d], \"%s\");" % (m.group(1), q, fn) for q in range(4)]
    m = re.match(r"^\s*rlv_sthalf\(.*, L_xmm([0-7]), ([01])\);", code)
    if m:
        chk += ["rl_xmm_chk(L_xmm%s[%d], \"%s\");" % (m.group(1), 2 * int(m.group(2)) + q, fn) for q in (0, 1)]
    return " " + " ".join(chk) + code + sep + comment if chk else line


def xmm_vec_regs(lines, regs):
    bad = set()
    for l in lines:
        code = l.partition("/*")[0]
        stmt = XMM_LOAD_STMT.match(code)
        for m in XMM_ADDR.finditer(code):
            if stmt and m.group(3) and m.start() == code.index("XMM_LOAD_") and code.count("XMM_LOAD_") == 1 \
                    and _balanced(stmt.group(3)):
                continue
            bad.add(int(m.group(3) or m.group(4)))
    return [k for k in regs if k not in bad]


def _balanced(text):
    depth = 0
    for ch in text:
        if ch == "(": depth += 1
        elif ch == ")":
            depth -= 1
            if depth < 0: return False
    return depth == 0


def _stmt_end(code, start):
    depth = 0
    for j in range(start, len(code)):
        ch = code[j]
        if ch in "([{": depth += 1
        elif ch in ")]}": depth -= 1
        elif ch == ";" and depth == 0: return j
    return -1


def _whole_call(expr, name):
    """The argument text if expr is exactly name(...), else None."""
    if not expr.startswith(name + "(") or not expr.endswith(")"):
        return None
    depth = 0
    for j in range(len(name), len(expr)):
        if expr[j] == "(": depth += 1
        elif expr[j] == ")":
            depth -= 1
            if depth == 0 and j != len(expr) - 1:
                return None
    return expr[len(name) + 1:-1]


def _split_args(text):
    """Top-level comma split of a call's argument text."""
    out, depth, start = [], 0, 0
    for j, ch in enumerate(text):
        if ch in "([{": depth += 1
        elif ch in ")]}": depth -= 1
        elif ch == "," and depth == 0:
            out.append(text[start:j]); start = j + 1
    out.append(text[start:])
    return [a.strip() for a in out]


# Run 48: packed helpers with an RlV form (see the prelude). Lane-wise
# arithmetic maps to the vector operators; the rest to rlv_* helpers.
VEC_ARITH = {"XMM_ADD": "+", "XMM_SUB": "-", "XMM_MUL": "*", "XMM_DIV": "/"}
VEC_FN2 = {"XMM_AND": "rlv_and", "XMM_OR": "rlv_or", "XMM_XOR": "rlv_xor", "XMM_ANDN": "rlv_andn",
           "XMM_MIN": "rlv_min", "XMM_MAX": "rlv_max", "XMM_UNPACK_LOW": "rlv_unpacklo",
           "XMM_UNPACK_HIGH": "rlv_unpackhi", "XMM_MOVE_LOW_TO_HIGH": "rlv_movlh",
           "XMM_MOVE_HIGH_TO_LOW": "rlv_movhl"}
SHUF_IMM = re.compile(r"(0[xX][0-9A-Fa-f]+|[0-9]+)[uU]?")


def _vec_rhs(expr, regs):
    """expr (a RecompXmm-valued expression) as an RlV-valued one."""
    expr = expr.strip()
    inner = _whole_call(expr, "XMM_SCALAR")
    if inner is not None:
        return "rl_vs(%s)" % inner           # movss load: lane 0, upper lanes zero
    if expr == "XMM_ZERO()":
        return "rl_vz()"
    m = re.fullmatch(r"xmm([%s])" % regs, expr)
    if m:
        return "@%s@" % m.group(1)           # movaps between vector registers
    inner = _whole_call(expr, "XMM_MEM")
    if inner is not None:
        return "rlv_mem(%s)" % inner         # movaps/movups load: 16 bytes
    for name, op in VEC_ARITH.items():
        inner = _whole_call(expr, name)
        if inner is not None:
            args = _split_args(inner)
            if len(args) == 2:
                return "(%s %s %s)" % (_vec_rhs(args[0], regs), op, _vec_rhs(args[1], regs))
    for name, fn in VEC_FN2.items():
        inner = _whole_call(expr, name)
        if inner is not None:
            args = _split_args(inner)
            if len(args) == 2:
                return "%s(%s, %s)" % (fn, _vec_rhs(args[0], regs), _vec_rhs(args[1], regs))
    inner = _whole_call(expr, "XMM_SHUFFLE")
    if inner is not None:
        args = _split_args(inner)
        if len(args) == 3 and SHUF_IMM.fullmatch(args[2]):
            return "rlv_shuf(%s, %s, %s)" % (_vec_rhs(args[0], regs), _vec_rhs(args[1], regs), args[2])
    return "rl_v(%s)" % expr


def _vec_stmt(code, regs):
    """Whole-statement stores and half loads on vector registers, or None."""
    m = re.fullmatch(r"(\s*)XMM_(STORE|STORE_LOW|STORE_HIGH)\((.*)\);(\s*)", code)
    if m and _balanced(m.group(3)):
        args = _split_args(m.group(3))
        if len(args) == 2 and re.search(r"\bxmm[%s]\b" % regs, args[1]):
            v = _vec_rhs(args[1], regs)
            if m.group(2) == "STORE":
                return "%srlv_store(%s, %s);%s" % (m.group(1), args[0], v, m.group(4))
            return "%srlv_sthalf(%s, %s, %d);%s" % (m.group(1), args[0], v, m.group(2) == "STORE_HIGH", m.group(4))
    m = XMM_LOAD_STMT.match(code)
    if m and m.group(2) in regs and _balanced(m.group(3)):
        lead = code[:len(code) - len(code.lstrip())]
        return "%s@%s@ = rlv_ldhalf(@%s@, %s, %d);" % (lead, m.group(2), m.group(2), m.group(3).strip(),
                                                     m.group(1) == "HIGH")
    return None


def xmm_vec_line(line, vec):
    if not vec:
        return line
    code, sep, comment = line.partition("/*")
    regs = "".join(str(k) for k in vec)
    stmt = _vec_stmt(code, regs)
    if stmt is not None:
        code = stmt
    # whole-register assignments: xmmN = EXPR;  ->  @N@ = rl_v(EXPR);
    pat = re.compile(r"\bxmm([%s])\s*=(?!=)\s*" % regs)
    pos = 0
    while True:
        m = pat.search(code, pos)
        if not m: break
        end = _stmt_end(code, m.end())
        if end < 0: break
        expr = code[m.end():end]
        rep = "@%s@ = %s" % (m.group(1), _vec_rhs(expr.strip(), regs))
        code = code[:m.start()] + rep + code[end:]
        pos = m.start() + len(rep)
    code = re.sub(r"\bxmm([%s])\.f\[" % regs, r"@\1@[", code)
    code = re.sub(r"\bxmm([%s])\b" % regs, r"rl_u(@\1@)", code)
    code = re.sub(r"@([0-7])@", r"L_xmm\1", code)
    return code + sep + comment


def xmm_close(regs):
    return ("".join("#undef g_xmm%d\n" % k for k in regs) +
            "#undef RL_OUT_XMM\n#define RL_OUT_XMM() ((void)0)\n#undef RL_IN_XMM\n#define RL_IN_XMM() ((void)0)\n"
            "#undef RL_OUTT_XMM\n#define RL_OUTT_XMM() RL_OUT_XMM()\n#undef RL_OUTR_XMM\n#define RL_OUTR_XMM() RL_OUT_XMM()")


# Run 48 (Switch, reWW): sync only the registers a function uses. Every call
# stored all seven register copies and loaded all seven back, and every return
# stored all seven (console run 2: 13% of the title thread's samples sat on
# those loads and stores). Now, per function:
#   * a register the body never names is not copied at all: its thread-local
#     stays the only copy (the default `#define eax L_eax` then names an
#     undeclared local, so a use the scan missed is a compile error);
#   * a register the body names but never writes is loaded (entry, after each
#     call) but never stored: the local always equals the thread-local. Its
#     name becomes an rvalue for the function (`#define eax (+L_eax)`), so any
#     write the scan missed -- an assignment, ++, a SET_LO8/POP32 macro, &eax --
#     is a compile error, not a wrong value.
# --sync-all (or RESOT_RL_SYNC_ALL=1 in the environment) keeps the old way.
WRITE_MACRO_FIRST = r"\b(?:SET_LO8|SET_HI8|SET_LO16|PUSH32|POP32)\(\s*"
IMPLICIT_ICALL = re.compile(r"\bRECOMP_I(?:CALL|TAIL)")


def reg_usage(body_lines):
    """(named, written) register sets of a function body (code, not comments)."""
    named, written = set(), set()
    # Comments out, including ones in the middle of a line (`if (_flags /* cmovb */) edx = eax;`).
    code = "\n".join(re.sub(r"/\*.*?\*/", " ", l).partition("/*")[0] for l in body_lines)
    for r in REGS:
        nm = r"\b(?:g_)?%s\b" % r
        if not re.search(nm, code):
            continue
        named.add(r)
        if (re.search(nm + r"\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)", code) or
                re.search(r"(?:\+\+|--)\s*" + nm, code) or re.search(nm + r"\s*(?:\+\+|--)", code) or
                re.search(WRITE_MACRO_FIRST + nm, code) or re.search(r"\bPOP32\([^,()]*,\s*" + nm, code) or
                re.search(r"(?:^|[(,={;?:!]|\breturn)\s*&\s*\(?\s*" + nm, code, re.M)):
            written.add(r)
    if IMPLICIT_ICALL.search(code):
        named |= {"esp", "eax"}
        written |= {"esp", "eax"}
    return named, written


def sync_open(named, written):
    """Per-function declarations and RL_OUT/RL_IN for the registers used."""
    order = [r for r in REGS if r in named]
    decl = ("    uint32_t " + ", ".join("L_%s = rl_ld_%s()" % (r, r) for r in order) + ";\n") if order and not PINNED else ""
    ro = [r for r in order if r not in written]
    if PINNED:
        defs = "".join("#undef %s\n#define %s (+L_%s)\n" % (r, r, r) for r in ro)
    else:
        defs = "".join("#undef %s\n#define %s (+L_%s)\n#undef g_%s\n#define g_%s (+L_%s)\n" % (r, r, r, r, r, r) for r in ro)
    outs = ["RL_OUT_FP()", "RL_OUT_XMM()"] + ["rl_st_%s(L_%s)" % (r, r) for r in order if r in written]
    ins = ["RL_IN_FP()", "RL_IN_CW()", "RL_IN_XMM()"] + ["L_%s = rl_ld_%s()" % (r, r) for r in order]
    for s in ("", "T", "R"):
        defs += "#undef RL_OUT%s\n#define RL_OUT%s() (" % (s, s) + ", ".join(outs).replace("RL_OUT_XMM", "RL_OUT%s_XMM" % s) + ")\n"
    defs += "#undef RL_IN\n#define RL_IN() (" + ", ".join(ins) + ")"
    return decl + defs, ro


def sync_close(ro):
    if PINNED:
        return "".join("#undef %s\n#define %s L_%s\n" % (r, r, r) for r in ro).rstrip("\n")
    return "".join("#undef %s\n#define %s L_%s\n#undef g_%s\n#define g_%s L_%s\n" % (r, r, r, r, r, r) for r in ro).rstrip("\n")


BARRIER = r'\1: __asm__ __volatile__("" ::: "memory");' 
CALL_RET = re.compile(r"\b(sub_[0-9A-Fa-f]+[A-Za-z0-9_]*)\(\);\s*return;")
CALL = re.compile(r"\b(sub_[0-9A-Fa-f]+[A-Za-z0-9_]*)\(\);")
RET = re.compile(r"\breturn;")


SPLIT_MEM = re.compile(r"\b(S?MEM(?:8|16|32|64)|MEMF|MEMD)\(\s*(eax|ecx|edx|ebx|esp|ebp|esi|edi)\s*([+-])\s*(-?)(0x[0-9A-Fa-f]+|[0-9]+)u?\s*\)")


def split_mem_sub(m):
    # Only small offsets (fields of a structure or stack frame). A large one is a
    # global table indexed by a register that may be negative (the compiler's
    # "count up to 0" loops: MEM32(esi + 0x95A2C0) with esi < 0); that relies on
    # the 32-bit wrap (first try crashed at the main menu in libc sub_003EF47C).
    if int(m.group(5), 0) >= 0x1000:
        return m.group(0)
    return "%s_R(%s, %s%s)" % (m.group(1), m.group(2),
                               "-" if (m.group(3) == "-") != (m.group(4) == "-") else "", m.group(5))


def split_mem_line(line):
    code, sep, comment = line.partition("/*")
    code = SPLIT_MEM.sub(split_mem_sub, code)
    return code + sep + comment


# reWW: --call-summary=<file> (tools/callsum.py): a direct call to a function whose
# whole call tree touches only some registers syncs only those (RLCALL below).
CALL_SUMMARY = {}
ABI_CALL = re.compile(r"RECOMP_ABI_CALL\(\s*0x[0-9A-Fa-f]+u?\s*,\s*(sub_[0-9A-Fa-f]+)\s*\)")
RLCALL = re.compile(r"RLCALL\((sub_[0-9A-Fa-f]+)(?:, (\d+))?\)")


def summary_call_line(line, at=None):
    if not CALL_SUMMARY:
        return line
    code, sep, comment = line.partition("/*")
    code = ABI_CALL.sub(lambda m: "RLCALL(%s%s)" % (m.group(1), "" if at is None else ", %d" % at) if m.group(1) in CALL_SUMMARY else m.group(0), code)
    return code + sep + comment


def expand_rlcall(line, order, written, xmm_regs=(), vec_regs=(), plan=None):
    def one(m):
        t = CALL_SUMMARY[m.group(1)]
        st = "".join(" rl_st_%s(L_%s);" % (r, r) for r in order if r in written and r in t)
        ld = "".join(" L_%s = rl_ld_%s();" % (r, r) for r in order if r in t)
        # This function's local xmm registers that the callee's tree uses, and the
        # x87 state only if the tree has any x87 code.
        xs = [k for k in xmm_regs if "xmm%d" % k in t]
        xst = "".join((" rlv_st_xmm%d(L_xmm%d);" if k in vec_regs else " rl_st_xmm%d(L_xmm%d);") % (k, k) for k in xs)
        xld = "".join((" L_xmm%d = rlv_ld_xmm%d();" if k in vec_regs else " L_xmm%d = rl_ld_xmm%d();") % (k, k) for k in xs)
        if plan is not None and xs:
            want, back, mods = plan.call_sets(int(m.group(2)), m.group(1))
            S = lambda k: (" rlv_st_xmm%d(L_xmm%d);" if k in vec_regs else " rl_st_xmm%d(L_xmm%d);") % (k, k)
            L = lambda k: (" L_xmm%d = rlv_ld_xmm%d();" if k in vec_regs else " L_xmm%d = rl_ld_xmm%d();") % (k, k)
            xst = "".join(S(k) if want & xmmlive.full(k) else (" rlv_st_xmm%d(rlv_bad());" % k if XTRAP else "") for k in xs)
            xld = "".join(L(k) if back & xmmlive.full(k) else
                          (" L_xmm%d = %s;" % (k, "rlv_bad()" if k in vec_regs else "rl_u(rlv_bad())")
                           if XTRAP and mods & xmmlive.full(k) else "") for k in xs)
        fo, fi = (" RL_OUT_FP();", " RL_IN_FP(); RL_IN_CW();") if "fp" in t else ("", "")
        return ("do {%s%s%s %s();%s%s%s } while (0)" % (fo, xst, st, m.group(1), fi, xld, ld))
    return RLCALL.sub(one, line)


def rewrite_body_line(line):
    # comments may mention calls; only touch the code part
    code, sep, comment = line.partition("/*")
    # Run 48: the tail call's name is marked so CALL below leaves it alone. It
    # used to wrap it again: RL_OUT twice before the call, then a pointless
    # RL_IN + RL_OUT after it, before the return (every `sub_X(); return;`).
    code = CALL_RET.sub(lambda m: "{ RL_OUTT(); RLTAIL_%s(); return; }" % m.group(1), code)
    code = CALL.sub(lambda m: "{ RL_OUT(); %s(); RL_IN(); }" % m.group(1), code)
    # returns not already preceded by RL_OUT() from the patterns above
    out, pos = [], 0
    for m in RET.finditer(code):
        before = code[max(0, m.start() - 40):m.start()]
        out.append(code[pos:m.start()])
        if re.search(r"\(\);\s*$", before) and "RL_OUTT();" in before:
            out.append("return;")
        else:
            out.append("{ RL_OUTR(); return; }")
        pos = m.end()
    out.append(code[pos:])
    return "".join(out).replace("RLTAIL_", "") + sep + comment


# Run 48 (Switch, reWW): a comment in the middle of a line hid the code after
# it from every pass here, which split lines with partition("/*"): e.g.
#   if (_flags /* je: equal / zero */) { g_seh_ebp = ebp; sub_0048001A(); return; }
#   if ((g_fp_cmp != 1) /* fcompi */) goto loc_000ED756; /* jbe */
# The first call got no RL_OUT/RL_IN (26 such calls: the callee saw stale
# registers); the second goto was no boundary for fp_static (15 functions,
# 47 jumps: an x87 stack popped in locals reached the label unspilled, one
# slot off). Closed comments with code after them now move to the end of
# their line first. Preprocessor lines and backslash continuations stay.
INLINE_COMMENT = re.compile(r"/\*.*?\*/")


# 2026-12-28: fsin, fcos, fptan, fsincos, fprem and fprem1 finish at once here, so the
# status flag "not finished" (C2) must be clear after them. The lifted code reads
# that flag through the last compare's result (`fnstsw ax; sahf; jp`), and after a
# compare with an invalid number it stayed set: the C library's sin/cos/tan then
# went round their reduction loop forever.
FTRIG = re.compile(r"^(\s*\S.*?) (/\* (?:fsin|fcos|fptan|fsincos|fprem1?) \*/\s*)$")


def finish_ftrig(line):
    return FTRIG.sub(r"\1 g_fp_cmp = 0; g_fp_cc = 0; \2", line)


def hoist_comments(line):
    if "/*" not in line or line.lstrip().startswith("#") or line.rstrip().endswith("\\"):
        return line
    comments = INLINE_COMMENT.findall(line)
    if not comments:
        return line
    code = INLINE_COMMENT.sub("", line)
    first = line.index(comments[0])
    if not INLINE_COMMENT.sub("", line[first:]).strip():
        return line                      # comments only trail the code already
    return code.rstrip() + " " + " ".join(comments)


def main():
    barrier = "--label-barrier" in sys.argv[3:]
    fpstack = "--fp-stack" in sys.argv[3:]
    fpcw = "--fp-cw" in sys.argv[3:]
    fpstatic = "--fp-static" in sys.argv[3:]
    xmmloc = "--xmm" in sys.argv[3:]
    xmmvec = "--xmm-vec" in sys.argv[3:]
    syncall = "--sync-all" in sys.argv[3:] or os.environ.get("RESOT_RL_SYNC_ALL") == "1"
    sync_funcs = 0
    vec_funcs = 0
    xmm_funcs = 0
    static_funcs = 0
    fp_funcs = cw_funcs = 0
    src = open(sys.argv[1], encoding="utf-8", errors="surrogateescape").read()
    # The lifter's never-taken `if (_flags /* jcc */)` fallbacks: give each the
    # condition of the flag setters that reach it (fix_flag_joins.py). Must run
    # before hoist_comments, which moves the /* jcc */ comment it reads.
    flag_stats = fix_flag_joins.new_stats()
    if os.environ.get("RESOT_FLAG_JOINS", "1") != "0":
        src = fix_flag_joins.fix_text(src, flag_stats)
    src = src.split("\n")
    hoisted = sum(1 for l in src if hoist_comments(l) is not l)
    src = [finish_ftrig(hoist_comments(l)) for l in src]
    out = [("#define RLV_PLAIN_MEM 1\n" if barrier else "") + PRELUDE_TEXT]
    # reWW: --keep-xbox-ptr (the folded files, RESOT_PLAIN_FOLD): plain memory but the
    # header's XBOX_PTR (the aperture fold); their MMIO helpers use it at file scope.
    keep_ptr = "--keep-xbox-ptr" in sys.argv[3:]
    summary_calls = [0]
    fpcfg = "--fp-cfg" in sys.argv[3:]
    cfg_funcs = [0]
    # reWW: --fp-deltas=<file> (tools/fpdelta.py): each function's x87 depth change,
    # so --fp-cfg also takes functions with direct calls (fp_static.translate_cfg).
    fp_deltas = None
    for a in sys.argv[3:]:
        if a.startswith("--fp-deltas="):
            fp_deltas = {}
            for l in open(a.split("=", 1)[1]):
                p = l.split()
                if len(p) == 2:
                    fp_deltas[p[0]] = int(p[1])
    for a in sys.argv[3:]:
        if a.startswith("--call-summary="):
            for l in open(a.split("=", 1)[1]):
                p = l.split()
                if len(p) == 4:
                    t = set(p[1].split(","))
                    if p[2] != "xmm=-":
                        t |= {"xmm" + k for k in p[2][4:].split(",")}
                    if p[3] == "fp=1":
                        t.add("fp")
                    CALL_SUMMARY[p[0]] = t
    for a in sys.argv[3:]:
        if a.startswith("--prefetch-rules="):
            for l in open(a.split("=", 1)[1]):
                l = l.split("#", 1)[0].strip()
                if l:
                    fn, lab, code = l.split(None, 2)
                    PREFETCH.setdefault((fn, lab), []).append(code)
    global XTRAP
    XTRAP = "--xmm-trap" in sys.argv[3:]
    for a in sys.argv[3:]:
        if a.startswith("--xmm-live="):
            load_xlive(a.split("=", 1)[1])
    if XLIVE and CALL_SUMMARY:
        # A callee that is not in the summary may touch everything, but its xmm needs are known.
        for n in XLIVE:
            if not n.startswith("@") and not n.endswith("_gen"):
                CALL_SUMMARY.setdefault(n, frozenset(REGS) | {"xmm%d" % k for k in range(8)} | {"fp"})
    pf_used = [0]
    pin_base = "--pin-base" in sys.argv[3:]
    splitmem = barrier and not keep_ptr and "--split-mem" in sys.argv[3:]
    if barrier and not keep_ptr:
        out.append("#undef XBOX_PTR\n#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + L_membase)\n")
        if pin_base:    # reWW: the base is a pinned register (x26), nothing to fetch per function
            out.append("#define L_membase g_xbox_mem_base_ro\n")
    i, n, funcs = 0, len(src), 0
    while i < n:
        line = src[i]
        m = FUNC_START.match(line)
        if m and i + 1 < n and src[i + 1].strip() == "{":
            funcs += 1
            cur_fn = m.group(1)
            out.append(line)
            out.append(src[i + 1])
            func_head = len(out)       # the register declarations go here (Run 48: after the body scan)
            if barrier and not keep_ptr and not pin_base:
                out.append("    const uintptr_t L_membase = g_xbox_mem_base_ro;")
            i += 2
            body_end = i
            while body_end < n and src[body_end] != "}":
                body_end += 1
            if fpstatic:
                new_body = fp_static.translate_cfg(src[i:body_end], fp_deltas) if fpcfg else None
                if new_body is not None:
                    cfg_funcs[0] += 1
                else:
                    new_body = fp_static.translate(src[i:body_end])
                if new_body is not None:
                    src = src[:i] + new_body + src[body_end:]
                    n = len(src)
                    body_end = i + len(new_body)
                    static_funcs += 1
            fp_local = fpstack and localize_fp(src[i:body_end])
            if fp_local:
                out.append(FP_LOCAL_OPEN)
                fp_funcs += 1
            cw_local = fpcw and localize_cw(src[i:body_end])
            if cw_local:
                out.append(CW_OPEN)
                cw_funcs += 1
            xmm_regs = localize_xmm(src[i:body_end]) if xmmloc else []
            vec_regs = xmm_vec_regs(src[i:body_end], xmm_regs) if (xmm_regs and xmmvec) else []
            plan = None
            if XLIVE and xmmloc and xmmvec and (cur_fn in XLIVE or cur_fn + "_gen" in XLIVE):
                body = src[i:body_end]
                codes = [l.partition("/*")[0] for l in body]
                used = sorted({int(k) for l in codes for k in XMM_USE.findall(l)})
                xmm_regs = vec_regs = []
                if used:
                    plan = XmmPlan(cur_fn, body)
                    ops = sum(len(XMM_USE.findall(l)) for l in codes)
                    if XTRAP or (ops >= 2 and ops >= plan.cost(used)):
                        xmm_regs, vec_regs = used, xmm_vec_regs(body, used)
                    else:
                        plan = None
            body_at = i
            if xmm_regs:
                out.append(xmm_open_live(plan, xmm_regs, vec_regs) if plan else xmm_open(xmm_regs, vec_regs))
                xmm_funcs += 1
                if vec_regs:
                    vec_funcs += 1
            fp_ops = sum(len(FP_PC.findall(l.partition("/*")[0])) for l in src[i:body_end])
            fp_fast = "--fp-fast-round" in sys.argv[3:] and fp_ops >= 12 and fp_ops * 8 >= body_end - i
            loops = set()
            if barrier:
                seen = set()
                for k in range(i, body_end):
                    m = LABEL.match(src[k])
                    if m:
                        seen.add(m.group(1))
                    for g in GOTO.finditer(src[k]):
                        if g.group(1) in seen:
                            loops.add(g.group(1))
            while i < n and src[i] != "}":
                line = rewrite_body_line(summary_call_line(xmm_vec_line(src[i], vec_regs), i - body_at if XLIVE else None))
                if XTRAP and vec_regs:
                    line = xmm_trap_line(line, cur_fn)
                if splitmem:
                    line = split_mem_line(line)
                if fp_fast:
                    line = line.replace("RECOMP_FP_PC(", "RL_FP_PC_FAST(")
                if loops:
                    m = LABEL.match(line)
                    if m and m.group(1) in loops:
                        line = LABEL.sub(BARRIER, line, count=1)
                out.append(line)
                if PREFETCH:
                    m = LABEL.match(src[i])
                    if m and (cur_fn, m.group(1)) in PREFETCH:
                        for code in PREFETCH[(cur_fn, m.group(1))]:
                            out.append("    if (PF_ON) { %s } /* look-ahead */" % code)
                            pf_used[0] += 1
                i += 1
            out.append("    RL_OUTR();")
            if syncall:
                named, written = set(REGS), set(REGS)
            else:
                named, written = reg_usage(out[func_head:])
            head, ro = sync_open(named, written)
            if CALL_SUMMARY:
                order = [r for r in REGS if r in named]
                for k in range(func_head, len(out)):
                    if "RLCALL(" in out[k]:
                        summary_calls[0] += out[k].count("RLCALL(")
                        out[k] = expand_rlcall(out[k], order, written, xmm_regs, vec_regs, plan)
            if head:
                out.insert(func_head, head)
            sync_funcs += len(named) < len(REGS) or len(written) < len(REGS)
            if i < n:
                out.append(src[i])   # the closing brace
            close = sync_close(ro)
            if close:
                out.append(close)
            if xmm_regs:
                out.append(xmm_close(xmm_regs))
            if fp_local:
                out.append(FP_LOCAL_CLOSE)
            if cw_local:
                out.append(CW_CLOSE)
            i += 1
            continue
        out.append(line)
        i += 1
    open(sys.argv[2], "w", encoding="utf-8", errors="surrogateescape").write("\n".join(out))
    sys.stderr.write("localize_regs: %s: %d functions, %d with a local x87 stack, %d with a local control word, "
                     "%d with static x87 slots, %d with local xmm (%d as vectors), %d syncing fewer registers, %d lines with an inline comment moved, %d flag joins fixed (%d left), %d calls syncing by summary, %d look-aheads, %d whole-function x87\n" % (sys.argv[1], funcs, fp_funcs, cw_funcs, static_funcs, xmm_funcs, vec_funcs, sync_funcs, hoisted, sum(flag_stats["fixed"].values()), sum(flag_stats["left"].values()), summary_calls[0], pf_used[0], cfg_funcs[0]))


if __name__ == "__main__":
    main()
