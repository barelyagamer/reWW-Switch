/* reWW native guest maths (2026-12-23): the matrix routines the title thread spends most of its
 * calculation time in, written for the A57 instead of lifted instruction by instruction.
 *
 * Measured on the console (run 18, ship fight, share of the title thread's busy time):
 *   0x000DE040 combine two transforms   2.7%  about 4300 calls a frame in the emulator's call tree
 *   0x004893DE D3DXMatrixMultiply       2.7%  nearly all from 0x000DE040
 *   0x00489527 D3DXMatrixInverse        1.4%  once per draw
 *   0x000585F0 parent chain of a node   0.7%  about 2000 of the combines
 * The lifted 0x000DE040 stores the two matrices' last columns as single words and loads them back
 * as vectors at once, which the A57 cannot forward from its store queue; here they are fixed in
 * registers and written only when the memory differs.
 *
 * Every routine gives the lifted one's guest memory and registers bit for bit (devdata/tools/
 * nmath: old and new run on the same random inputs); only dead stack below esp is not written.
 * Whatever is not the common case runs the lifted body. RESOT_NATIVE_MATH=0: always lifted.
 * This file touches guest registers: it must stay in CMake's RESOT_PIN_FILES. */
#include <arm_neon.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define RESOT_TLS __thread
#ifndef RESOT_REGS_PINNED
extern RESOT_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esp, g_esi, g_edi;
#endif
extern ptrdiff_t g_xbox_mem_offset;
#ifdef RESOT_REGS_PINNED
#define g_xbox_mem_offset ((ptrdiff_t)g_pin_membase)
#endif
extern RESOT_TLS uint16_t g_fp_control_word;
#define GP(va)  ((uint8_t *)((uintptr_t)g_xbox_mem_offset + (uint32_t)(va)))
#define G32(va) (*(uint32_t *)GP(va))
#define G8(va)  (*GP(va))
#define G16(va) ((uint32_t)*(u16a *)GP(va))
typedef uint32_t __attribute__((may_alias)) u32a;
typedef uint16_t __attribute__((may_alias)) u16a;
#undef G32
#define G32(va) (*(u32a *)GP(va))

extern void sub_004893DE_gen(void);
extern void sub_00489527_gen(void);
extern void sub_000DE040_gen(void);
extern void sub_000585F0_gen(void);

/* The list look-ahead's place in each list (prefetch_rules.txt, localize_regs.py: resot_walk_*). */
struct { uint32_t node, k, item[16]; } g_resot_walk[4];

volatile int g_resot_native_math = -1;      /* RESOT_SPEED_AB switches it while playing */
static __attribute__((noinline, cold)) int native_math_init(void)
{
    const char *e = getenv("RESOT_NATIVE_MATH");
    return g_resot_native_math = !(e && *e == '0');
}
static inline int native_math(void)
{
    int v = g_resot_native_math;
    return __builtin_expect(v < 0, 0) ? native_math_init() : v;
}

typedef struct { float32x4_t r[4]; } Mat;

static inline __attribute__((always_inline)) float32x4_t ld4(uint32_t va) { return vreinterpretq_f32_u8(vld1q_u8(GP(va))); }
static inline __attribute__((always_inline)) void st4(uint32_t va, float32x4_t v) { vst1q_u8(GP(va), vreinterpretq_u8_f32(v)); }
static inline __attribute__((always_inline)) Mat mat_load(uint32_t va)
{
    Mat m;
    m.r[0] = ld4(va); m.r[1] = ld4(va + 0x10u); m.r[2] = ld4(va + 0x20u); m.r[3] = ld4(va + 0x30u);
    return m;
}
static inline __attribute__((always_inline)) void mat_store(uint32_t va, const Mat *m)
{
    st4(va, m->r[0]); st4(va + 0x10u, m->r[1]); st4(va + 0x20u, m->r[2]); st4(va + 0x30u, m->r[3]);
}
/* a.x * b0 + a.y * b1 + a.z * b2 + a.w * b3, added in that order, never fused (-ffp-contract=off) */
static inline __attribute__((always_inline)) float32x4_t mat_row(float32x4_t a, const Mat *b)
{
    float32x4_t v = vaddq_f32(vmulq_laneq_f32(b->r[0], a, 0), vmulq_laneq_f32(b->r[1], a, 1));
    v = vaddq_f32(v, vmulq_laneq_f32(b->r[2], a, 2));
    return vaddq_f32(v, vmulq_laneq_f32(b->r[3], a, 3));
}
static inline __attribute__((always_inline)) Mat mat_mul(const Mat *a, const Mat *b)
{
    Mat m;
    m.r[0] = mat_row(a->r[0], b); m.r[1] = mat_row(a->r[1], b);
    m.r[2] = mat_row(a->r[2], b); m.r[3] = mat_row(a->r[3], b);
    return m;
}

/* D3DXMatrixMultiply(out, a, b), ret 12: eax = ecx = out. */
void sub_004893DE(void)
{
    uint32_t esp = g_esp, out;
    Mat a, b, m;
    if (!native_math()) { sub_004893DE_gen(); return; }
    out = G32(esp + 4u);
    a = mat_load(G32(esp + 8u));
    b = mat_load(G32(esp + 12u));
    m = mat_mul(&a, &b);
    mat_store(out, &m);
    g_eax = out;
    g_ecx = out;
    g_esp = esp + 16u;
}

/* The transform's last column must read 0, 0, 0, 1 (0x000DE06A writes it into both operands). */
static inline __attribute__((always_inline)) void mat_last_column(uint32_t va, Mat *m, uint32_t one)
{
    if (__builtin_expect((G32(va + 0xCu) | G32(va + 0x1Cu) | G32(va + 0x2Cu) | (G32(va + 0x3Cu) ^ one)) != 0, 0)) {
        G32(va + 0xCu) = 0; G32(va + 0x1Cu) = 0; G32(va + 0x2Cu) = 0; G32(va + 0x3Cu) = one;
        m->r[0] = vreinterpretq_f32_u32(vsetq_lane_u32(0, vreinterpretq_u32_f32(m->r[0]), 3));
        m->r[1] = vreinterpretq_f32_u32(vsetq_lane_u32(0, vreinterpretq_u32_f32(m->r[1]), 3));
        m->r[2] = vreinterpretq_f32_u32(vsetq_lane_u32(0, vreinterpretq_u32_f32(m->r[2]), 3));
        m->r[3] = vreinterpretq_f32_u32(vsetq_lane_u32(one, vreinterpretq_u32_f32(m->r[3]), 3));
    }
}
/* 0x000DE189: flag 4 from either operand; flag 2 when the translation is not 0, 0, 0. */
static inline __attribute__((always_inline)) uint32_t mat_flags(uint32_t operands, float32x4_t row3)
{
    uint64x2_t t = vreinterpretq_u64_u32(vshlq_n_u32(vreinterpretq_u32_f32(row3), 1));
    uint32_t moved = (vgetq_lane_u64(t, 0) | (uint32_t)vgetq_lane_u64(t, 1)) != 0;
    return (operands & 4u) | (moved << 1);
}

/* out = a * b for two transforms (4x4 floats, flags at +40h: 8 = scale kept in the last column,
 * 4 = passed on, 2 = has a translation). eax = out, a and b on the stack, plain ret. */
void sub_000DE040(void)
{
    uint32_t esp = g_esp, out = g_eax, a, b, fl, one, tx;
    Mat ma, mb, m;
    if (!native_math()) { sub_000DE040_gen(); return; }
    a = G32(esp + 4u);
    b = G32(esp + 8u);
    G32(out + 0x40u) = 0;                       /* first: out may be a or b */
    __builtin_prefetch(GP(out + 0x100u), 1);    /* the next ones are often stored right behind */
    fl = (uint32_t)G8(a + 0x40u) | G8(b + 0x40u);
    if (__builtin_expect(fl & 8u, 0)) { sub_000DE040_gen(); return; }
    one = G32(0x5865C4u);
    ma = mat_load(a);
    mat_last_column(a, &ma, one);
    mb = mat_load(b);
    mat_last_column(b, &mb, one);
    m = mat_mul(&ma, &mb);
    mat_store(out, &m);
    fl = mat_flags(fl, m.r[3]);
    G32(out + 0x40u) = fl;
    tx = vgetq_lane_u32(vreinterpretq_u32_f32(m.r[3]), 0);
    g_ecx = tx;
    g_eax = (fl & 2u) ? fl : 0x7FFFFFFFu;
    g_esp = esp + 4u;
}

/* World transform of a node (0x000585F0, cdecl: node, out, with_root): out = identity, then times
 * the local matrix of each ancestor link ([node+14h]+8: +4 parent, +10h matrix) while the node
 * has flag 400000h and a parent, then times the last node's own matrix [node+0Ch]. The lifted
 * loop copies out to its stack before each combine; here the product stays in registers and out
 * is stored after every step (the links are re-read from memory as before). */
static inline __attribute__((always_inline)) int chain_step(uint32_t out, Mat *m, uint32_t *fl, uint32_t b, uint32_t one, uint32_t tmp)
{
    uint32_t f;
    Mat mb, r;
    if (__builtin_expect((uint32_t)(b - out + 0x4Fu) < 0x9Fu, 0))
        return 0;                               /* overlaps out */
    f = *fl | G8(b + 0x40u);
    if (__builtin_expect(f & 8u, 0))
        return 0;
    mb = mat_load(b);
    mat_last_column(b, &mb, one);
    /* the copy's own last column */
    m->r[0] = vreinterpretq_f32_u32(vsetq_lane_u32(0, vreinterpretq_u32_f32(m->r[0]), 3));
    m->r[1] = vreinterpretq_f32_u32(vsetq_lane_u32(0, vreinterpretq_u32_f32(m->r[1]), 3));
    m->r[2] = vreinterpretq_f32_u32(vsetq_lane_u32(0, vreinterpretq_u32_f32(m->r[2]), 3));
    m->r[3] = vreinterpretq_f32_u32(vsetq_lane_u32(one, vreinterpretq_u32_f32(m->r[3]), 3));
    r = mat_mul(m, &mb);
    *m = r;
    *fl = mat_flags(f, r.r[3]);
    mat_store(out, &r);
    G32(out + 0x40u) = *fl;
    g_eax = (*fl & 2u) ? *fl : 0x7FFFFFFFu;     /* as 0x000DE040 leaves them; edx = the lifted copy */
    g_ecx = vgetq_lane_u32(vreinterpretq_u32_f32(r.r[3]), 0);
    g_edx = tmp;
    return 1;
}
/* One combine by the lifted body, on the stack frame the lifted 0x000585F0 would have. */
static __attribute__((noinline, cold)) void chain_step_lifted(uint32_t out, Mat *m, uint32_t *fl, uint32_t b, uint32_t tmp)
{
    uint32_t sp = tmp - 0x10u, i;
    for (i = 0; i < 0x50u; i += 4u) G32(tmp + i) = G32(out + i);
    G32(sp - 4u) = b;
    G32(sp - 8u) = tmp;
    g_esp = sp - 12u;
    g_eax = out;
    g_edx = tmp;
    sub_000DE040_gen();
    *m = mat_load(out);
    *fl = G32(out + 0x40u);
}
void sub_000585F0(void)
{
    uint32_t esp = g_esp, node, out, link, parent, one, fl, tmp, root;
    Mat m;
    if (!native_math()) { sub_000585F0_gen(); return; }
    node = G32(esp + 4u);
    out = G32(esp + 8u);
    if (!(G32(node) & 0x400000u) || !(link = G32(node + 0x14u)) || !(link = G32(link + 8u)) || !G32(link + 4u)) {
        sub_000585F0_gen();                     /* nothing to do: its registers */
        return;
    }
    one = G32(0x5865C4u);
    /* 0x0004AAC0: identity, flags 4..32 cleared */
    m.r[0] = vsetq_lane_f32(1.0f, vdupq_n_f32(0.0f), 0);
    m.r[1] = vsetq_lane_f32(1.0f, vdupq_n_f32(0.0f), 1);
    m.r[2] = vsetq_lane_f32(1.0f, vdupq_n_f32(0.0f), 2);
    m.r[3] = vsetq_lane_f32(1.0f, vdupq_n_f32(0.0f), 3);
    fl = G32(out + 0x40u) & 0xFFFFFFC3u;
    tmp = ((esp - 4u) & 0xFFFFFFF0u) - 0x50u;   /* where the lifted frame keeps its copy */
    mat_store(out, &m);
    G32(out + 0x40u) = fl;
    while (G32(node) & 0x400000u) {
        link = G32(G32(node + 0x14u) + 8u);
        parent = G32(link + 4u);
        if (!parent) {
            g_ecx = link;
            break;
        }
        {   /* ask for this matrix and the parent's before the arithmetic (the lifted loop's look-ahead rule) */
            uint32_t up;
            __builtin_prefetch(GP(link + 0x10u));
            __builtin_prefetch(GP(link + 0x50u));
            up = G32(parent + 0x14u);
            up = up - 0x10000u < 0x3FEFFF0u ? G32(up + 8u) : 0u;
            __builtin_prefetch(GP(up + 0x10u));
            __builtin_prefetch(GP(up + 0x50u));
        }
        if (!chain_step(out, &m, &fl, link + 0x10u, one, tmp))
            chain_step_lifted(out, &m, &fl, link + 0x10u, tmp);
        node = parent;
    }
    root = G32(esp + 12u);
    g_eax = root;
    if (root) {
        root = G32(node + 0xCu);
        if (!chain_step(out, &m, &fl, root, one, tmp))
            chain_step_lifted(out, &m, &fl, root, tmp);
    }
    g_esp = esp + 4u;
}

/* The same at more than 24 bits (control word & 0x300): what T2T runs at. The lifted stack is a plain double
 * there and a store rounds it to float, so these are its very operations (devdata/tools/ret2t/nmath/x87d.py
 * wrote them), infinities and tiny numbers included: nothing to test but 1 / det (0x00480F95, _finite). */
static void inverse_wide(uint32_t esp)
{
    uint32_t out = G32(esp + 4u), det = G32(esp + 8u), in = G32(esp + 12u);
    float o[16], m[16];
    memcpy(m, GP(in), 64);
    {
    const double d0 = m[0], d1 = m[1], d2 = m[2], d3 = m[3], d4 = m[4], d5 = m[5], d6 = m[6], d7 = m[7],
                 d8 = m[8], d9 = m[9], d10 = m[10], d11 = m[11], d12 = m[12], d13 = m[13], d14 = m[14], d15 = m[15];
    double t1 = d5 * d0; double t2 = d4 * d1; double t3 = t1 - t2; float f4 = (float)t3; double t5 = d9 * d0;
    double t6 = d8 * d1; double t7 = t5 - t6; float f8 = (float)t7; double t9 = d13 * d0; double t10 = d12 * d1;
    double t11 = t9 - t10; float f12 = (float)t11; double t13 = d9 * d4; double t14 = d8 * d5;
    double t15 = t13 - t14; float f16 = (float)t15; double t17 = d13 * d4; double t18 = d12 * d5;
    double t19 = t17 - t18; float f20 = (float)t19; double t21 = d13 * d8; double t22 = d12 * d9;
    double t23 = t21 - t22; float f24 = (float)t23; double t25 = d2 * (double)f16; double t26 = d6 * (double)f8;
    double t27 = t25 - t26; double t28 = d10 * (double)f4; double t29 = t27 + t28; float f30 = (float)t29;
    double t31 = d6 * (double)f12; double t32 = d14 * (double)f4; double t33 = t31 - t32;
    double t34 = d2 * (double)f20; double t35 = t33 - t34; float f36 = (float)t35; double t37 = d2 * (double)f24;
    double t38 = d10 * (double)f12; double t39 = t37 - t38; double t40 = d14 * (double)f8; double t41 = t39 + t40;
    float f42 = (float)t41; double t43 = d10 * (double)f20; double t44 = d14 * (double)f16; double t45 = t43 - t44;
    double t46 = d6 * (double)f24; double t47 = t45 - t46; float f48 = (float)t47; double t49 = (double)f8 * d7;
    double t50 = (double)f4 * d11; double t51 = t49 - t50; double t52 = (double)f16 * d3; double t53 = t51 - t52;
    float f54 = (float)t53; double t55 = (double)f20 * d3; double t56 = (double)f12 * d7; double t57 = t55 - t56;
    double t58 = (double)f4 * d15; double t59 = t57 + t58; float f60 = (float)t59; double t61 = (double)f12 * d11;
    double t62 = (double)f8 * d15; double t63 = t61 - t62; double t64 = (double)f24 * d3; double t65 = t63 - t64;
    float f66 = (float)t65; double t67 = (double)f24 * d7; double t68 = (double)f20 * d11; double t69 = t67 - t68;
    double t70 = (double)f16 * d15; double t71 = t69 + t70; float f72 = (float)t71; double t73 = d2 * d7;
    double t74 = d6 * d3; double t75 = t73 - t74; float f76 = (float)t75; double t77 = d2 * d11;
    double t78 = d10 * d3; double t79 = t77 - t78; float f80 = (float)t79; double t81 = d2 * d15;
    double t82 = d14 * d3; double t83 = t81 - t82; double t84 = d6 * d11; double t85 = d10 * d7;
    double t86 = t84 - t85; double t87 = d6 * d15; double t88 = d14 * d7; double t89 = t87 - t88;
    double t90 = d10 * d15; double t91 = d14 * d11; double t92 = t90 - t91; double t93 = (double)f80 * d5;
    double t94 = (double)f76 * d9; double t95 = t93 - t94; double t96 = t86 * d1; double t97 = t95 - t96;
    float f98 = (float)t97; double t99 = t89 * d1; double t100 = t83 * d5; double t101 = t99 - t100;
    double t102 = (double)f76 * d13; double t103 = t101 + t102; float f104 = (float)t103; double t105 = t83 * d9;
    double t106 = (double)f80 * d13; double t107 = t105 - t106; double t108 = t92 * d1; double t109 = t107 - t108;
    float f110 = (float)t109; double t111 = t92 * d5; double t112 = t89 * d9; double t113 = t111 - t112;
    double t114 = t86 * d13; double t115 = t113 + t114; float f116 = (float)t115; double t117 = t86 * d0;
    double t118 = (double)f80 * d4; double t119 = t117 - t118; double t120 = (double)f76 * d8;
    double t121 = t119 + t120; float f122 = (float)t121; double t123 = t83 * d4; double t124 = (double)f76 * d12;
    double t125 = t123 - t124; double t126 = t89 * d0; double t127 = t125 - t126; float f128 = (float)t127;
    double t129 = d0 * t92; double t130 = t83 * d8; double t131 = t129 - t130; double t132 = (double)f80 * d12;
    double t133 = t131 + t132; float f134 = (float)t133; double t135 = t89 * d8; double t136 = t86 * d12;
    double t137 = t135 - t136; double t138 = t92 * d4; double t139 = t137 - t138; float f140 = (float)t139;
    double t141 = (double)f98 * d12; double t142 = (double)f104 * d8; double t143 = t141 + t142;
    double t144 = (double)f110 * d4; double t145 = t143 + t144; double t146 = (double)f116 * d0;
    double t147 = t145 + t146; float f148 = (float)t147; double t149 = 1.0 / t147; float f150 = (float)t149;
    double t151 = (double)f116 * (double)f150; float f152 = (float)t151; double t153 = (double)f110 * (double)f150;
    float f154 = (float)t153; double t155 = (double)f104 * (double)f150; float f156 = (float)t155;
    double t157 = (double)f98 * (double)f150; float f158 = (float)t157; double t159 = (double)f140 * (double)f150;
    float f160 = (float)t159; double t161 = (double)f134 * (double)f150; float f162 = (float)t161;
    double t163 = (double)f128 * (double)f150; float f164 = (float)t163; double t165 = (double)f122 * (double)f150;
    float f166 = (float)t165; double t167 = (double)f72 * (double)f150; float f168 = (float)t167;
    double t169 = (double)f66 * (double)f150; float f170 = (float)t169; double t171 = (double)f60 * (double)f150;
    float f172 = (float)t171; double t173 = (double)f54 * (double)f150; float f174 = (float)t173;
    double t175 = (double)f48 * (double)f150; float f176 = (float)t175; double t177 = (double)f42 * (double)f150;
    float f178 = (float)t177; double t179 = (double)f36 * (double)f150; float f180 = (float)t179;
    double t181 = (double)f30 * (double)f150; float f182 = (float)t181;
    o[0] = f152; o[1] = f154; o[2] = f156; o[3] = f158; o[4] = f160; o[5] = f162; o[6] = f164; o[7] = f166;
    o[8] = f168; o[9] = f170; o[10] = f172; o[11] = f174; o[12] = f176; o[13] = f178; o[14] = f180; o[15] = f182;
    if (det) memcpy(GP(det), &f148, 4);
    {
        double d = f150;                        /* 0x00480F95 got it as a double: its high word stays in ecx */
        uint64_t bits;
        uint32_t inv;
        memcpy(&bits, &d, 8);
        memcpy(&inv, &f150, 4);
        g_ecx = (uint32_t)(bits >> 32);
        g_esp = esp + 16u;
        if ((inv & 0x7F800000u) == 0x7F800000u) { g_eax = 0; return; }      /* no inverse: out stays as it was */
    }
    memcpy(GP(out), o, 64);
    g_eax = out;
    }
}

/* D3DXMatrixInverse(out, det or 0, in), ret 12. The lifted body is 370 x87 instructions; at the
 * Xbox's 24-bit precision each one is the float operation below (devdata/tools/nmath/x87ssa.py
 * wrote them from the lifted code). x87 keeps a wider exponent than float: when any result
 * underflowed, overflowed, divided by zero or was not a number, FPSR says so and the lifted body
 * runs instead, before anything was written. */
void sub_00489527(void)
{
    uint32_t esp = g_esp, out, det;
    float m[16], o[16];
    uint64_t fpsr;
    if (!native_math()) { sub_00489527_gen(); return; }
    if (g_fp_control_word & 0x300u) { inverse_wide(esp); return; }
    out = G32(esp + 4u);
    det = G32(esp + 8u);
    memcpy(m, GP(G32(esp + 12u)), 64);
    {
    float in0 = m[0];
    __asm__ __volatile__("msr fpsr, xzr" : "+w"(in0) : : "memory");
    m[0] = in0;
    }
    __asm__ __volatile__("" : "+m"(m));
    {
    float t1 = m[5] * m[0]; float t2 = m[4] * m[1]; float t3 = t1 - t2; float t4 = m[9] * m[0];
    float t5 = m[8] * m[1]; float t6 = t4 - t5; float t7 = m[13] * m[0]; float t8 = m[12] * m[1];
    float t9 = t7 - t8; float t10 = m[9] * m[4]; float t11 = m[8] * m[5]; float t12 = t10 - t11;
    float t13 = m[13] * m[4]; float t14 = m[12] * m[5]; float t15 = t13 - t14; float t16 = m[13] * m[8];
    float t17 = m[12] * m[9]; float t18 = t16 - t17; float t19 = m[2] * t12; float t20 = m[6] * t6;
    float t21 = t19 - t20; float t22 = m[10] * t3; float t23 = t21 + t22; float t24 = m[6] * t9;
    float t25 = m[14] * t3; float t26 = t24 - t25; float t27 = m[2] * t15; float t28 = t26 - t27;
    float t29 = m[2] * t18; float t30 = m[10] * t9; float t31 = t29 - t30; float t32 = m[14] * t6;
    float t33 = t31 + t32; float t34 = m[10] * t15; float t35 = m[14] * t12; float t36 = t34 - t35;
    float t37 = m[6] * t18; float t38 = t36 - t37; float t39 = t6 * m[7]; float t40 = t3 * m[11];
    float t41 = t39 - t40; float t42 = t12 * m[3]; float t43 = t41 - t42; float t44 = t15 * m[3];
    float t45 = t9 * m[7]; float t46 = t44 - t45; float t47 = t3 * m[15]; float t48 = t46 + t47;
    float t49 = t9 * m[11]; float t50 = t6 * m[15]; float t51 = t49 - t50; float t52 = t18 * m[3];
    float t53 = t51 - t52; float t54 = t18 * m[7]; float t55 = t15 * m[11]; float t56 = t54 - t55;
    float t57 = t12 * m[15]; float t58 = t56 + t57; float t59 = m[2] * m[7]; float t60 = m[6] * m[3];
    float t61 = t59 - t60; float t62 = m[2] * m[11]; float t63 = m[10] * m[3]; float t64 = t62 - t63;
    float t65 = m[2] * m[15]; float t66 = m[14] * m[3]; float t67 = t65 - t66; float t68 = m[6] * m[11];
    float t69 = m[10] * m[7]; float t70 = t68 - t69; float t71 = m[6] * m[15]; float t72 = m[14] * m[7];
    float t73 = t71 - t72; float t74 = m[10] * m[15]; float t75 = m[14] * m[11]; float t76 = t74 - t75;
    float t77 = t64 * m[5]; float t78 = t61 * m[9]; float t79 = t77 - t78; float t80 = t70 * m[1];
    float t81 = t79 - t80; float t82 = t73 * m[1]; float t83 = t67 * m[5]; float t84 = t82 - t83;
    float t85 = t61 * m[13]; float t86 = t84 + t85; float t87 = t67 * m[9]; float t88 = t64 * m[13];
    float t89 = t87 - t88; float t90 = t76 * m[1]; float t91 = t89 - t90; float t92 = t76 * m[5];
    float t93 = t73 * m[9]; float t94 = t92 - t93; float t95 = t70 * m[13]; float t96 = t94 + t95;
    float t97 = t70 * m[0]; float t98 = t64 * m[4]; float t99 = t97 - t98; float t100 = t61 * m[8];
    float t101 = t99 + t100; float t102 = t67 * m[4]; float t103 = t61 * m[12]; float t104 = t102 - t103;
    float t105 = t73 * m[0]; float t106 = t104 - t105; float t107 = m[0] * t76; float t108 = t67 * m[8];
    float t109 = t107 - t108; float t110 = t64 * m[12]; float t111 = t109 + t110; float t112 = t73 * m[8];
    float t113 = t70 * m[12]; float t114 = t112 - t113; float t115 = t76 * m[4]; float t116 = t114 - t115;
    float t117 = t81 * m[12]; float t118 = t86 * m[8]; float t119 = t117 + t118; float t120 = t91 * m[4];
    float t121 = t119 + t120; float t122 = t96 * m[0]; float t123 = t121 + t122; float t124 = 1.0f / t123;
    o[0] = t96 * t124; o[1] = t91 * t124; o[2] = t86 * t124; o[3] = t81 * t124; o[4] = t116 * t124;
    o[5] = t111 * t124; o[6] = t106 * t124; o[7] = t101 * t124; o[8] = t58 * t124; o[9] = t53 * t124;
    o[10] = t48 * t124; o[11] = t43 * t124; o[12] = t38 * t124; o[13] = t33 * t124; o[14] = t28 * t124;
    o[15] = t23 * t124;
    __asm__ __volatile__("mrs %0, fpsr" : "=r"(fpsr) : "m"(o), "w"(t123) : "memory");
    {   /* a NaN operand raises no flag: 1 / det must be finite too (the lifted 0x00480F95 test) */
        uint32_t inv;
        memcpy(&inv, &t124, 4);
        if (__builtin_expect((fpsr & 0x0Fu) != 0 || (inv & 0x7F800000u) == 0x7F800000u, 0)) { sub_00489527_gen(); return; }
    }
    if (det) memcpy(GP(det), &t123, 4);
    memcpy(GP(out), o, 64);
    {
        double d = t124;                        /* 0x00480F95 (_finite) got it as a double */
        uint64_t bits;
        memcpy(&bits, &d, 8);
        g_ecx = (uint32_t)(bits >> 32);
    }
    g_eax = out;
    g_esp = esp + 16u;
    }
}

/* ── Lights that reach an object (0x003A3F70) and the object's visibility test (0x000A65D0) ──
 *
 * 0x003A3F70: eax = light list (+4 count, +8 pointers), ebx = where the count goes; on the stack:
 * object, chosen lights (32 at most), their strengths, light mask, centre or 0, radius. For every
 * light it calls 0x003A3610 (mask, then the light's reach against the object's box or sphere),
 * which calls 0x000A6A50 or 0x000A68E0: about 85 objects by 28 lights a frame in the ship fight,
 * 1.6% + 1.5% + 0.8% of the title thread on the console. Here the object is read once and each
 * light costs a few loads and compares. A spot light (type 2) that passes the mask needs
 * 0x000A6B00: the whole call then runs lifted, from the start (everything written so far is
 * written again with the same values). */
extern void sub_003A3F70_gen(void);
extern void sub_000A65D0_gen(void);

static inline __attribute__((always_inline)) float gf(uint32_t va)
{
    float f;
    memcpy(&f, GP(va), 4);
    return f;
}
static inline __attribute__((always_inline)) uint32_t fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

void sub_003A3F70(void)
{
    uint32_t esp = g_esp, cnt = g_ebx, list, p, end, obj, box, chosen, mask, opos, n = 0, i, desc = 0, edx = g_edx, ecx = g_ecx;
    int sphere = 0;
    float ox = 0, oy = 0, oz = 0, bx = 0, by = 0, bz = 0, hx = 0, hy = 0, hz = 0, rad = 0;
    if (!native_math()) { sub_003A3F70_gen(); return; }
    list = g_eax;
    p = G32(list + 8u);
    end = p + G32(list + 4u) * 4u;
    obj = G32(esp + 4u);
    chosen = G32(esp + 8u);
    mask = G8(esp + 16u);
    if (p < end) {
        box = G32(obj + 0x10u);
        opos = G32(obj + 0xCu) + 0x30u;
        if (box) {
            ox = gf(opos); oy = gf(opos + 4u); oz = gf(opos + 8u);
            bx = gf(box); by = gf(box + 4u); bz = gf(box + 8u);
            sphere = (G32(box + 0x14u) & 0xFFFFFFFEu) == 0xFFFFFFFEu;
            if (sphere) rad = gf(box + 0xCu);
            else { hx = gf(box + 0xCu); hy = gf(box + 0x10u); hz = gf(box + 0x14u); }
        }
        do {
            uint32_t light = G32(p), flags, type, hit;
            desc = G32(G32(light + 0x18u) + 0x10u);
            flags = G32(desc + 8u);
            type = flags & 0xFu;
            edx = 1u << ((flags >> 24) & 31u);
            if (mask & edx & 0xFFu)
                hit = 0;
            else if (!box)
                hit = 1;
            else if (type == 0) {
                uint32_t lpos = G32(light + 0xCu) + 0x30u;
                float dx = gf(lpos) - ox, dy = gf(lpos + 4u) - oy, dz = gf(lpos + 8u) - oz, r = gf(desc + 0x18u);
                if (sphere) {
                    float x = bx - dx, y = by - dy, z = bz - dz, d2 = x * x + y * y;
                    d2 = d2 + z * z;
                    r = r + rad;
                    hit = r * r > d2;
                    edx = esp - 92u;            /* where the lifted 0x000A68E0 kept the vector */
                } else {
                    hit = !((dx > hx) ? (dx - hx > r) : (bx > dx && bx - dx > r)) &&
                          !((dy > hy) ? (dy - hy > r) : (by > dy && by - dy > r)) &&
                          !((dz > hz) ? (dz - hz > r) : (bz > dz && bz - dz > r));
                    edx = box;
                }
            } else if (type == 2u) {
                sub_003A3F70_gen();
                return;
            } else
                hit = 1;
            if (hit) {
                int add = 1;
                if (type == 1u || (type == 0 && (flags & 0x2000u)))
                    add = G8(0x91F210u) == 0 || (flags & 0x8000u);
                if (add && (int32_t)n < 0x20) {
                    G32(chosen + n * 4u) = light;
                    n++;
                    edx = chosen;
                }
            }
            p += 4u;
        } while (p < end);
        G32(0x90F2A0u) = desc;
    }
    G32(cnt) = n;
    if (n) {
        uint32_t strength = G32(esp + 12u), c = G32(esp + 20u);
        float radius = gf(esp + 24u), one = gf(0x5865C4u), cx, cy, cz;
        if (!c) c = G32(obj + 0xCu) + 0x30u;
        cx = gf(c); cy = gf(c + 4u); cz = gf(c + 8u);
        for (i = 0; i < n; i++) {
            uint32_t light = G32(chosen + i * 4u), lpos = G32(light + 0xCu) + 0x30u, type;
            float x = gf(lpos) - cx, y = gf(lpos + 4u) - cy, z = gf(lpos + 8u) - cz, d, k = one, s, far_, near_;
            d = x * x + y * y;
            d = __builtin_sqrtf(d + z * z) - radius;
            if (0.0f > d) d = 0.0f;
            desc = G32(G32(light + 0x18u) + 0x10u);
            type = G32(desc + 8u) & 0xFu;
            if (type == 0 || type == 2u) {
                far_ = gf(desc + 0x18u);
                near_ = gf(desc + 0x14u);
                if (d > far_) k = 0.0f;
                else if (d > near_) k = (far_ - d) / (far_ - near_);
            }
            s = (float)(int32_t)G8(desc + 0xCu);
            ecx = fbits(s);
            s = (float)(int32_t)G8(desc + 0xDu) + s;
            edx = G8(desc + 0xEu);
            s = (float)(int32_t)edx + s;
            G32(strength + i * 4u) = fbits(s * k);
        }
    }
    g_eax = n;
    g_ecx = ecx;
    g_edx = edx;
    g_esp = esp + 4u;
}

/* Is the object outside the view (0x000A65D0, edi = object; eax = edx = 1 when it is)? Its box,
 * moved to the camera's origin at 0x5E1AA4, against five planes (0x000A5E10): each plane has three
 * bytes that pick the box's nearer corner and a normal, all against the limit at 0x5E1A94. */
void sub_000A65D0(void)
{
    static const uint32_t pick[5] = { 0x5E1A90u, 0x5E1A84u, 0x5E1A80u, 0x5E1A8Cu, 0x5E1A88u };
    static const uint32_t nrm[5] = { 0x5E1A98u, 0x5E1ABCu, 0x5E1AB0u, 0x5E1AD4u, 0x5E1AC8u };
    uint32_t box, pos, out = 0;
    float hx, hy, hz, lx, ly, lz, px, py, pz, cx, cy, cz, limit;
    int i;
    box = G32(g_edi + 0x10u);
    if (!native_math() || !box || (G32(box + 0x14u) & 0xFFFFFFFEu) == 0xFFFFFFFEu) { sub_000A65D0_gen(); return; }
    pos = G32(g_edi + 0xCu) + 0x30u;
    px = gf(pos); py = gf(pos + 4u); pz = gf(pos + 8u);
    cx = gf(0x5E1AA4u); cy = gf(0x5E1AA8u); cz = gf(0x5E1AACu);
    hx = (gf(box + 0xCu) + px) - cx; hy = (gf(box + 0x10u) + py) - cy; hz = (gf(box + 0x14u) + pz) - cz;
    lx = (gf(box) + px) - cx; ly = (gf(box + 4u) + py) - cy; lz = (gf(box + 8u) + pz) - cz;
    limit = gf(0x5E1A94u);
    for (i = 0; i < 5; i++) {
        const uint8_t *s = GP(pick[i]);
        uint32_t v = nrm[i];
        float x = s[0] ? hx : lx, y = s[1] ? hy : ly, z = s[2] ? hz : lz;
        float d = gf(v + 8u) * z + gf(v + 4u) * y;
        d = d + gf(v) * x;
        if (limit > d) { out = 1; break; }
    }
    g_ecx = g_esp - 0x24u;
    g_eax = out;
    g_edx = out;
    g_esp += 4u;
}

/* ── Small D3DX routines: transpose, normalize a quaternion, normalize a vector ──
 * (0.5% + 0.5% + 0.4% of the title thread). The two normalizers were x87 code: a result that
 * is not a plain float operation (outside the range tested below) runs lifted. */
extern void sub_004894DC_gen(void);
extern void sub_00489A33_gen(void);
extern void sub_0048929F_gen(void);

/* D3DXMatrixTranspose(out, in), ret 8 */
void sub_004894DC(void)
{
    uint32_t esp = g_esp, out, in;
    float32x4x2_t a, b;
    Mat m;
    if (!native_math()) { sub_004894DC_gen(); return; }
    out = G32(esp + 4u);
    in = G32(esp + 8u);
    m = mat_load(in);
    a = vzipq_f32(m.r[0], m.r[1]);
    b = vzipq_f32(m.r[2], m.r[3]);
    st4(out, vreinterpretq_f32_f64(vzip1q_f64(vreinterpretq_f64_f32(a.val[0]), vreinterpretq_f64_f32(b.val[0]))));
    st4(out + 0x10u, vreinterpretq_f32_f64(vzip2q_f64(vreinterpretq_f64_f32(a.val[0]), vreinterpretq_f64_f32(b.val[0]))));
    st4(out + 0x20u, vreinterpretq_f32_f64(vzip1q_f64(vreinterpretq_f64_f32(a.val[1]), vreinterpretq_f64_f32(b.val[1]))));
    st4(out + 0x30u, vreinterpretq_f32_f64(vzip2q_f64(vreinterpretq_f64_f32(a.val[1]), vreinterpretq_f64_f32(b.val[1]))));
    g_eax = out;
    g_ecx = in;
    g_esp = esp + 12u;
}

/* v / sqrt(len2): 1 when every lane is what the x87 code stores (no lane underflows). */
static inline __attribute__((always_inline)) int norm_scale(float32x4_t v, float len2, float32x4_t *r)
{
    float32x4_t q = vmulq_n_f32(v, 1.0f / __builtin_sqrtf(len2));
    uint32x4_t ok = vorrq_u32(vcgeq_f32(vabsq_f32(q), vdupq_n_f32(1.17549435e-38f)), vceqzq_f32(v));
    *r = q;
    return vminvq_u32(ok) != 0;
}
/* len2 is 1 within the library's tolerance (0x0048926F). NaN: no. */
static inline __attribute__((always_inline)) int norm_unit(float len2)
{
    float d = len2 - gf(0x5865C4u);
    return gf(0x586A78u) <= d && d <= gf(0x586730u);
}

/* At more than 24 bits (T2T): 1 / length stays a double on the lifted stack. The quaternion uses it so for all
 * four parts; the vector rounds it to float for x and y (0x00489140: fst, then loads it back) and not for z. */
static inline __attribute__((always_inline)) float32x4_t norm_scale_wide(float32x4_t v, float len2, int quat)
{
    double k = 1.0 / (double)__builtin_sqrtf(len2);
    if (quat) return vcvt_high_f32_f64(vcvt_f32_f64(vmulq_n_f64(vcvt_f64_f32(vget_low_f32(v)), k)), vmulq_n_f64(vcvt_high_f64_f32(v), k));
    return vsetq_lane_f32((float)(k * (double)vgetq_lane_f32(v, 2)), vmulq_n_f32(v, (float)k), 2);
}

/* D3DXQuaternionNormalize(out, in), ret 8 */
void sub_00489A33(void)
{
    uint32_t esp = g_esp, out = G32(esp + 4u), in = G32(esp + 8u);
    float32x4_t v = ld4(in), p, r;
    float len2;
    uint32_t wide = g_fp_control_word & 0x300u;
    if (!native_math()) { sub_00489A33_gen(); return; }
    p = vmulq_f32(v, v);
    len2 = vgetq_lane_f32(p, 0) + vgetq_lane_f32(p, 3);
    len2 = len2 + vgetq_lane_f32(p, 2);
    len2 = len2 + vgetq_lane_f32(p, 1);
    g_ecx = fbits(len2);
    if (norm_unit(len2)) {
        if (out != in) {
            uint32_t w0 = G32(in), w1, w2, w3;      /* word by word, as the lifted copy */
            G32(out) = w0; w1 = G32(in + 4u); G32(out + 4u) = w1; w2 = G32(in + 8u); G32(out + 8u) = w2; w3 = G32(in + 12u); G32(out + 12u) = w3;
        }
    } else if (len2 > gf(0x57D2C8u) && len2 < 1e30f) {
        if (wide) r = norm_scale_wide(v, len2, 1);
        else if (!norm_scale(v, len2, &r)) { sub_00489A33_gen(); return; }
        st4(out, r);
        g_ecx = in;
    } else { sub_00489A33_gen(); return; }
    g_eax = out;
    g_edx = in;
    g_esp = esp + 12u;
}

/* D3DXVec3Normalize(out, in), ret 8 */
void sub_0048929F(void)
{
    uint32_t esp = g_esp, out = G32(esp + 4u), in = G32(esp + 8u);
    float x, y, z, len2;
    float32x4_t v, r;
    uint32_t wide = g_fp_control_word & 0x300u;
    if (!native_math()) { sub_0048929F_gen(); return; }
    x = gf(in); y = gf(in + 4u); z = gf(in + 8u);
    len2 = x * x + y * y;
    len2 = len2 + z * z;
    g_ecx = fbits(len2);
    if (norm_unit(len2)) {
        if (out != in) {
            uint32_t w0 = G32(in), w1, w2;
            G32(out) = w0; w1 = G32(in + 4u); G32(out + 4u) = w1; w2 = G32(in + 8u); G32(out + 8u) = w2;
        }
    } else if (len2 > gf(0x57D2C8u) && len2 < 1e30f) {
        v = vcombine_f32(vld1_f32((const float *)GP(in)), vset_lane_f32(z, vdup_n_f32(0.0f), 0));
        if (wide) r = norm_scale_wide(v, len2, 0);
        else if (!norm_scale(v, len2, &r)) { sub_0048929F_gen(); return; }
        vst1_u8(GP(out), vreinterpret_u8_f32(vget_low_f32(r)));
        G32(out + 8u) = vgetq_lane_u32(vreinterpretq_u32_f32(r), 2);
        g_ecx = in;
    } else if (!(len2 > gf(0x57D2C8u))) {       /* no length (or not a number): 0 0 0, ~600 times a frame */
        G32(out) = 0; G32(out + 4u) = 0; G32(out + 8u) = 0;
    } else { sub_0048929F_gen(); return; }
    g_eax = out;
    g_edx = in;
    g_esp = esp + 12u;
}

/* ── Triangle against a moving box (0x000B4240, 0x0005F890) ──
 * About 1200 triangles a frame, nine in ten rejected; with the fabs calls they make, 2.8% of the
 * title thread. Both routines clean the triangle's normal (a part below 1e-5 becomes 0), drop
 * the triangle when it faces away from the movement, then when its box and the swept box do not
 * touch. A triangle that passes everything runs lifted from the start: cleaning twice is the
 * same as once. */
extern void sub_000B4240_gen(void);
extern void sub_0005F890_gen(void);

/* 0: an infinity or not a number (the lifted fabs has its own path). Cleans v (3 floats). */
static inline __attribute__((always_inline)) int tri_clean(uint32_t va, float *x, float *y, float *z)
{
    uint32_t bx = G32(va), by = G32(va + 4u), bz = G32(va + 8u);
    float eps = gf(0x586730u);
    if (__builtin_expect((bx & 0x7F800000u) == 0x7F800000u || (by & 0x7F800000u) == 0x7F800000u ||
                         (bz & 0x7F800000u) == 0x7F800000u, 0)) return 0;
    memcpy(x, &bx, 4); memcpy(y, &by, 4); memcpy(z, &bz, 4);
    if (eps > __builtin_fabsf(*x)) { if (bx) G32(va) = 0; *x = 0.0f; }
    if (eps > __builtin_fabsf(*y)) { if (by) G32(va + 4u) = 0; *y = 0.0f; }
    if (eps > __builtin_fabsf(*z)) { if (bz) G32(va + 8u) = 0; *z = 0.0f; }
    return 1;
}
static inline __attribute__((always_inline)) uint64_t lanes3(uint32x4_t m)
{
    return vget_lane_u64(vreinterpret_u64_u16(vmovn_u32(m)), 0) & 0x0000FFFFFFFFFFFFull;
}
/* The six comparisons, in the order x max, x min, y max, ... Returns the first that rejects
 * (0..5), or 6. */
static inline __attribute__((always_inline)) uint32_t tri_box(uint32_t v0, uint32_t v1, uint32_t v2, uint32_t lo, uint32_t hi)
{
    float32x4_t a = ld4(v0), b = ld4(v1), c = ld4(v2), mx, mn;
    uint64_t under, over, any;
    uint32_t lane;
    mx = vbslq_f32(vcgtq_f32(b, a), b, a);
    mx = vbslq_f32(vcgtq_f32(c, mx), c, mx);
    mn = vbslq_f32(vcgtq_f32(a, b), b, a);
    mn = vbslq_f32(vcgtq_f32(mn, c), c, mn);
    under = lanes3(vcgtq_f32(ld4(lo), mx));
    over = lanes3(vcgtq_f32(mn, ld4(hi)));
    any = under | over;
    if (!any) return 6;
    lane = (uint32_t)__builtin_ctzll(any) >> 4;
    return lane * 2u + !((under >> (lane * 16u)) & 1u);
}

/* cdecl: object, normal, index a, index b, box low, box high; eax = the triangle's three indices */
void sub_0005F890(void)
{
    uint32_t esp = g_esp, idx = g_eax, obj, n, verts, v0, v1, v2, lo, hi, r, az;
    float x, y, z, d;
    if (!native_math()) { sub_0005F890_gen(); return; }
    n = G32(esp + 8u);
    az = G32(n + 8u) & 0x7FFFFFFFu;
    if (!tri_clean(n, &x, &y, &z)) { sub_0005F890_gen(); return; }
    if (x == 0.0f && y == 0.0f && z == 0.0f) {
        g_eax = 0x7FFFFFFFu;
        g_ecx = az;                             /* the saved ecx's place also held the last fabs */
        g_esp = esp + 4u;
        return;
    }
    obj = G32(esp + 4u);
    d = gf(obj + 0x6Cu) * z + gf(obj + 0x68u) * y;
    d = d + x * gf(obj + 0x64u);
    if (d >= gf(0x586638u)) {
        g_eax = obj;
        g_ecx = az;
        g_esp = esp + 4u;
        return;
    }
    verts = G32(G32(G32(obj + 0x84u) + 8u) + 0xCu);
    v0 = verts + G16(idx) * 12u;
    v1 = verts + G16(idx + 2u) * 12u;
    v2 = verts + G16(idx + 4u) * 12u;
    lo = G32(esp + 0x14u);
    hi = G32(esp + 0x18u);
    r = tri_box(v0, v1, v2, lo, hi);
    if (r == 6u) { sub_0005F890_gen(); g_ecx = az; return; }
    g_eax = v2;
    g_ecx = az;
    g_edx = r == 5u ? hi : v0;
    g_esp = esp + 4u;
}

/* The direction test of 0x000B4240: 1 = facing away, drop it. 2 = ask the lifted body: the dot
 * product was x87, whose wider exponent can only show against a limit this small or a result
 * this large. */
static inline __attribute__((always_inline)) int tri_away(float x, float y, float z, float mx, float my, float mz, int moved, uint32_t obj)
{
    float zero = gf(0x586638u), h = gf(G32(obj + 0x90u) + 0x28u) - gf(0x5865C4u);
    if (gf(0x5866A8u) > __builtin_fabsf(h)) {
        uint32_t v = G32(obj + 0x10Cu);
        float d = gf(v + 8u) * z + gf(v + 4u) * y, limit = gf(obj + 0xF8u);
        d = d + x * gf(v);
        if (__builtin_expect((limit > 0.0f && limit < 1e-30f) || !(__builtin_fabsf(d) < 1e38f) || (g_fp_control_word & 0x300u), 0)) return 2;
        if (limit > __builtin_fabsf(d)) {
            float s = my * y + mx * x;
            if (!(s > 0.0f)) return 0;
            s = moved ? (mz * z + mx * x) + my * y : (mz * z + my * y) + mx * x;
            return s > 0.0f;
        }
    }
    return (moved ? (x * mx + z * mz) + y * my : (mz * z + my * y) + x * mx) > zero;
}
/* stack: indices, two words, box low, box high, one more; eax = normal, edi = object */
void sub_000B4240(void)
{
    uint32_t esp = g_esp, n = g_eax, obj = g_edi, o, fl, idx, verts, v0, v1, v2, lo, hi, r;
    float x, y, z;
    if (!native_math()) { sub_000B4240_gen(); return; }
    if (!tri_clean(n, &x, &y, &z)) { sub_000B4240_gen(); return; }
    if (x == 0.0f && y == 0.0f && z == 0.0f) {
        g_eax = 0x7FFFFFFFu;
        g_ecx = G32(n);
        goto out;
    }
    o = G32(obj + 8u);
    fl = G32(o);
    if (fl & 4u) {
        uint32_t p = G32(o + 0x14u);
        if (__builtin_expect(!p, 0)) { sub_000B4240_gen(); return; }
        if ((int32_t)G32(G32(p + 4u)) < 0 && !(G8(G32(obj + 0x84u) + 1u) & 4u)) {
            int away;
            if ((fl & 0x400000u) && G32(obj + 0x1E4u) == 0) {
                away = tri_away(x, y, z, gf(obj + 0x20u), gf(obj + 0x24u), gf(obj + 0x28u), 0, obj);
            } else {
                away = tri_away(x, y, z, gf(obj + 0x2Cu) - gf(obj + 0x38u), gf(obj + 0x30u) - gf(obj + 0x3Cu),
                                gf(obj + 0x34u) - gf(obj + 0x40u), 1, obj);
                if (away == 1) g_edx = G32(obj + 0x90u);
            }
            if (__builtin_expect(away == 2, 0)) { sub_000B4240_gen(); return; }
            if (away) {
                g_eax = 0x133Fu;                /* as the C runtime's fabs leaves them */
                g_ecx = 0xFFFFu;
                goto out;
            }
        }
    }
    idx = G32(esp + 4u);
    verts = G32(G32(G32(obj + 0x84u) + 8u) + 0xCu);
    v0 = verts + G16(idx) * 12u;
    v1 = verts + G16(idx + 2u) * 12u;
    v2 = verts + G16(idx + 4u) * 12u;
    lo = G32(esp + 0x10u);
    hi = G32(esp + 0x14u);
    r = tri_box(v0, v1, v2, lo, hi);
    if (r == 6u) { sub_000B4240_gen(); return; }
    g_eax = v2;
    g_ecx = r == 5u || !(r & 1u) ? lo : hi;
    g_edx = r == 5u ? hi : v0;
out:
    g_esp = esp + 4u;
}

/* ── The vertex shader of a state (0x000BF750) ──
 * A std::map lookup by a 64-bit key: head at map+4, size at map+8; a node has left, parent,
 * right, key (+0Ch, +10h), value, nil flag. About 350 lookups a frame walk ~12 nodes each, all
 * of them out of the cache: 1.5% of the title thread. The game only ever adds to this map, and
 * only after a lookup here that found nothing (0x000BEB10). So a found node is remembered by
 * its key until the map's address, head or size changes or a lookup finds nothing. */
extern void sub_000BF750_gen(void);
#if defined(__SWITCH__)
extern int resot_is_title_thread(void);
#define TITLE_THREAD() resot_is_title_thread()
#else
#define TITLE_THREAD() 1
#endif
static struct { uint32_t lo, hi, node, pad; } s_vsmap[256];
static uint32_t s_vsmap_map, s_vsmap_head, s_vsmap_size;
void sub_000BF750(void)
{
    uint32_t map = g_ecx, key = g_eax, out = g_ebx, lo, hi, head, size, node, i;
    if (!native_math() || !TITLE_THREAD()) { sub_000BF750_gen(); return; }   /* the loading movie draws from another thread */
    lo = G32(key); hi = G32(key + 4u);
    head = G32(map + 4u); size = G32(map + 8u);
    i = ((lo ^ hi * 0x9E3779B1u) * 0x9E3779B1u) >> 24;
    if (__builtin_expect(map != s_vsmap_map || head != s_vsmap_head || size != s_vsmap_size, 0)) {
        memset(s_vsmap, 0, sizeof s_vsmap);
        s_vsmap_map = map; s_vsmap_head = head; s_vsmap_size = size;
    }
    node = s_vsmap[i].node;
    if (node && s_vsmap[i].lo == lo && s_vsmap[i].hi == hi) {
        G32(out) = node;
        g_eax = out;
        g_ecx = lo;
        g_edx = node;
        g_esp += 4u;
        return;
    }
    sub_000BF750_gen();
    node = G32(out);
    if (node == head) s_vsmap_map = 0;          /* nothing found: the game adds it now */
    else { s_vsmap[i].lo = lo; s_vsmap[i].hi = hi; s_vsmap[i].node = node; }
}

/* ── D3D SetTexture (0x00490360) and SetPalette (0x00490510), ret 8 ──
 * About 1600 and 950 calls a frame, 1.4% of the title thread: reference counts, the stage's
 * slot in the device and a few command words. The last reference to an old texture and a full
 * command ring run lifted, decided before anything is written. */
extern void sub_00490360_gen(void);
extern void sub_00490510_gen(void);
void sub_00490360(void)
{
    uint32_t esp = g_esp, s = G32(esp + 4u), tex = G32(esp + 8u), dev = G32(0x4A0F58u), at = dev + s * 4u;
    uint32_t old, put, base = (s << 6) + 0x41B0Cu, size, fmt, kind, had;
    if (!native_math()) { sub_00490360_gen(); return; }
    old = G32(at + 0xF88u);
    put = G32(dev);
    if (__builtin_expect(put >= G32(dev + 4u) || (old && !((G32(old) + 0xFFF80000u) & 0x78FFFFu)), 0)) { sub_00490360_gen(); return; }
    if (old) {
        uint32_t left = G32(old) + 0xFFF80000u;
        G32(old + 8u) = G32(dev + 0x2Cu);
        G32(old) = left;
        g_ecx = left;
    }
    G32(at + 0xF88u) = tex;
    if (!tex) {
        uint32_t dirty = G32(0x4A0AB8u) | 0x4800u;
        G32(put) = base;
        G32(put + 4u) = 0;
        G32(dev) = put + 8u;
        G32(at + 0xCu) = 0x80000000u;
        G32(0x4A0AB8u) = dirty;
        g_eax = dirty;
        g_edx = base;
        g_esp = esp + 12u;
        return;
    }
    G32(tex) += 0x80000u;
    g_edx = G32(tex + 4u);
    G32(put) = (s + 0x206Cu) << 6;
    G32(put + 4u) = g_edx;
    G32(put + 8u) = G32(tex + 0xCu);
    size = G32(tex + 0x10u);
    put += 0xCu;
    if (size) {
        uint32_t pitch = ((size >> 24) + 1u) << 22;
        G32(put) = base + 4u;
        G32(put + 4u) = pitch;
        G32(put + 8u) = base + 0x10u;
        G32(put + 0xCu) = ((size & 0xFFFu) + 1u) << 16 | ((size >> 12 & 0xFFFu) + 1u);
        put += 0x10u;
        g_edx = pitch;
    }
    fmt = G32(tex + 0xCu);
    had = G32(at + 0xCu);
    kind = fmt & 0x20F4u;
    g_eax = kind;
    g_ecx = had;
    if (kind != had) {
        uint32_t dirty = G32(0x4A0AB8u) | 0x4000u;
        if (kind & 0x2000u) {
            kind &= 0xFFFFDFFFu;
            fmt &= 0xFF00u;
            if (fmt >= 0x2A00u && fmt <= 0x3100u) kind |= 0x40000000u;
        }
        G32(at + 0xCu) = kind;
        g_eax = old;
        g_ecx = dirty;
        if (!old) {
            G32(put) = base;
            G32(put + 4u) = G32(at + 0x774u);
            put += 8u;
            dirty |= 0x800u;
            g_eax = dirty;
        }
        G32(0x4A0AB8u) = dirty;
    }
    G32(dev) = put;
    g_esp = esp + 12u;
}
void sub_00490510(void)
{
    uint32_t esp = g_esp, s = G32(esp + 4u), pal = G32(esp + 8u), dev = G32(0x4A0F58u), at = dev + s * 4u;
    uint32_t old, put, left;
    if (!native_math()) { sub_00490510_gen(); return; }
    old = G32(at + 0xF98u);
    put = G32(dev);
    if (__builtin_expect(put >= G32(dev + 4u) || (old && !((G32(old) + 0xFFF80000u) & 0x78FFFFu)), 0)) { sub_00490510_gen(); return; }
    g_eax = old;
    if (old) {
        G32(old + 8u) = G32(dev + 0x2Cu);
        left = G32(old) + 0xFFF80000u;
        G32(old) = left;
        g_ecx = g_edx = left;
    }
    G32(at + 0xF98u) = pal;
    if (pal) {
        left = G32(pal) + 0x80000u;
        G32(pal) = left;
        G32(put) = (s << 6) + 0x41B20u;
        G32(put + 4u) = G32(pal + 4u) | left >> 28;
        put += 8u;
        G32(dev) = put;
        g_ecx = G32(dev + 4u);
        g_eax = put;
    }
    g_esp = esp + 12u;
}

/* ── Colour blend (0x003A7B50) and point by a transform (0x000DDBE0) ──
 * 0x003A7B50: eax and ecx packed colours, xmm0 how much of eax: >= [0x586628] eax, <= [0x586624] ecx, else
 * the low byte of xmm0 + [0x586620] (a constant that puts the fraction there) picks for each of its bits 7..1
 * which colour gives 1/2, 1/4 .. 1/128 of its channels. About 1000 calls a frame (particles), seven branches
 * nobody can predict each (0.66% of the title thread on the console). Here the picks are masks. */
extern void sub_003A7B50_gen(void);
extern void sub_000DDBE0_gen(void);
#ifndef RESOT_XMM_DECLARED
extern RESOT_TLS union { float f[4]; uint32_t u[4]; uint64_t q[2]; double d[2]; int32_t i[4]; } g_xmm0;
#endif
void sub_003A7B50(void)
{
    uint32_t a = g_eax, b = g_ecx, k, d, out;
    float x = g_xmm0.f[0];
    if (!native_math()) { sub_003A7B50_gen(); return; }
    g_esp += 4u;
    if (x >= gf(0x586628u)) return;
    if (gf(0x586624u) >= x) { g_eax = b; return; }
    k = fbits(x + gf(0x586620u));
    g_ecx = k;                      /* it was kept where the lifted code had saved ecx */
    d = a ^ b;                      /* b ^ (d & mask) = a where the mask is set */
    out  = (b ^ (d & (0u - (k >> 7 & 1u)))) >> 1 & 0x7F7F7F7Fu;
    out += (b ^ (d & (0u - (k >> 6 & 1u)))) >> 2 & 0x3F3F3F3Fu;
    out += (b ^ (d & (0u - (k >> 5 & 1u)))) >> 3 & 0x1F1F1F1Fu;
    out += (b ^ (d & (0u - (k >> 4 & 1u)))) >> 4 & 0x0F0F0F0Fu;
    out += (b ^ (d & (0u - (k >> 3 & 1u)))) >> 5 & 0x07070707u;
    g_edx = (b ^ (d & (0u - (k >> 2 & 1u)))) >> 6 & 0x03030303u;
    out += g_edx;
    out += (b ^ (d & (0u - (k >> 1 & 1u)))) >> 7 & 0x01010101u;
    g_eax = out;
}

/* 0x000DDBE0: eax transform (+0x40 flags: 0x3C none = identity, 8 = scale in the last column), ecx point,
 * on the stack where the result goes (0.50%, about 1600 calls a frame). Scaled transforms and results that
 * overlap what is still to be read run lifted. */
void sub_000DDBE0(void)
{
    uint32_t esp = g_esp, m = g_eax, src = g_ecx, dst = G32(esp + 4u), fl = G8(m + 0x40u);
    float x, y, z;
    float32x4_t r;
    if (!native_math() || (fl & 8u) || (dst != src && dst - src + 11u < 23u) || dst - m + 11u < 0x4Fu) { sub_000DDBE0_gen(); return; }
    if (!(fl & 0x3Cu)) {
        if (dst != src) {
            uint32_t w0 = G32(src), w1 = G32(src + 4u), w2 = G32(src + 8u);
            G32(dst) = w0; G32(dst + 4u) = w1; G32(dst + 8u) = w2;
            g_eax = w1;
            g_ecx = w2;
        }
        g_edx = dst;
        g_esp = esp + 4u;
        return;
    }
    x = gf(src); y = gf(src + 4u); z = gf(src + 8u);
    r = vaddq_f32(vmulq_n_f32(ld4(m + 0x20u), z), vmulq_n_f32(ld4(m + 0x10u), y));
    r = vaddq_f32(r, vmulq_n_f32(ld4(m), x));
    vst1_u8(GP(dst), vreinterpret_u8_f32(vget_low_f32(r)));
    G32(dst + 8u) = vgetq_lane_u32(vreinterpretq_u32_f32(r), 2);
    g_edx = dst == src ? fbits(y) : dst;
    g_esp = esp + 4u;
}

/* ── Distance between two points (0x0004E280, result in xmm0), normalize a vector in place (0x00048B20), copy a
 * transform (0x000DE7F0: ecx to eax) ── 0.28% + 0.34% + 0.28% of the title thread, about 1800 calls a frame. */
extern void sub_0004E280_gen(void);
extern void sub_00048B20_gen(void);
extern void sub_000DE7F0_gen(void);
void sub_0004E280(void)
{
    uint32_t esp = g_esp, a, b;
    float x, y, z, d;
    if (!native_math()) { sub_0004E280_gen(); return; }
    a = G32(esp + 4u); b = G32(esp + 8u);
    x = gf(a) - gf(b); y = gf(a + 4u) - gf(b + 4u); z = gf(a + 8u) - gf(b + 8u);
    d = x * x + y * y;
    d = __builtin_sqrtf(d + z * z);
    g_xmm0.q[0] = fbits(d); g_xmm0.q[1] = 0;
    g_eax = g_ecx = g_edx = esp - 12u;          /* where its difference vector was */
    g_esp = esp + 4u;
}
void sub_00048B20(void)
{
    uint32_t esp = g_esp, v;
    float x, y, z, d, k;
    if (!native_math()) { sub_00048B20_gen(); return; }
    v = G32(esp + 4u);
    x = gf(v); y = gf(v + 4u); z = gf(v + 8u);
    d = x * x + y * y;
    d = __builtin_sqrtf(d + z * z);
    k = gf(0x5865C4u) / d;
    G32(v) = fbits(k * x); G32(v + 4u) = fbits(k * y); G32(v + 8u) = fbits(k * z);
    g_eax = g_edx = v;
    g_ecx = fbits(k);                           /* 1 / length sat where ecx was saved */
    g_esp = esp + 4u;
}
void sub_000DE7F0(void)
{
    uint32_t to = g_eax, from = g_ecx, one;
    Mat m;
    if (!native_math() || (G8(from + 0x40u) & 8u) || (to != from && to - from + 0x4Fu < 0x9Fu)) { sub_000DE7F0_gen(); return; }
    one = G32(0x5865C4u);
    if (to != from) {
        float32x4_t tail = ld4(from + 0x40u);
        m = mat_load(from);
        m.r[3] = vreinterpretq_f32_u32(vsetq_lane_u32(one, vreinterpretq_u32_f32(m.r[3]), 3));
        mat_store(to, &m);
        st4(to + 0x40u, tail);
        g_ecx = 0;
    } else
        G32(to + 0x3Cu) = one;
    g_esp += 4u;
}

/* ── Helpers for prefetch_rules.txt (the rule jumps over the lifted loop) ── */

/* ── Float to integer (_ftol2) and a sprite's fade ──
 * T2T calls them about 920 and 470 times a frame; lifted they took 100 and 290 instructions. Not the common case (a control
 * word that rounds otherwise or to 24 bits, no number, the frame clock's hook at 0x000DA6A7): lifted. */
extern RESOT_TLS double g_fp_stack[8];
extern RESOT_TLS int g_fp_top;
extern void sub_0047F548_gen(void);
extern void sub_0045B770_gen(void);
#define FP_COMMON() (((uint32_t)g_fp_control_word & 0xF00u) - 0x100u < 0x300u)

/* st(0) towards zero in edx:eax, popped. ecx as the library leaves it: the rest's float bits + 0x7FFFFFFF, untouched at 0. */
void sub_0047F548(void)
{
    uint32_t esp = g_esp, top = (uint32_t)g_fp_top & 7u;
    double x = g_fp_stack[top];
    int64_t near_, cut;
    if (__builtin_expect(!native_math() || !FP_COMMON() || G32(esp) == 0x000DA6ACu || !(__builtin_fabs(x) < 0x1p63), 0)) { sub_0047F548_gen(); return; }
    near_ = vcvtnd_s64_f64(x);
    cut = vcvtd_s64_f64(x);
    if (near_) g_ecx = (fbits((float)(x - (double)near_)) ^ (x < 0 ? 0x80000000u : 0u)) + 0x7FFFFFFFu;
    g_eax = (uint32_t)cut;
    g_edx = (uint32_t)((uint64_t)cut >> 32);
    g_fp_top = (int)((top + 1u) & 7u);
    g_esp = esp + 4u;
}

/* eax = colour (third argument) with its alpha times 2K - |y - 1/2| - |x - 1/2|, held to 0..1; the full alpha while the
 * list at 0x5B35F4 is empty. ecx = the alpha as a float, edx = the conversion's high word; the third argument's slot is
 * the routine's scratch place. */
void sub_0045B770(void)
{
    uint32_t esp = g_esp, col = G32(esp + 12u), scratch = col >> 24;
    float a = (float)scratch;
    double t;
    int64_t cut;
    if (__builtin_expect(!native_math() || !FP_COMMON(), 0)) { sub_0045B770_gen(); return; }
    t = gf(0x5865C4u);
    if ((int32_t)G32(G32(0x5B35F4u) + 0x20u) > 0) {     /* 0x000179C0; The Two Thrones counts another list here */
        double k = gf(0x5B3318u), half = gf(0x586658u), y = __builtin_fabs(gf(esp + 8u) - half), x = __builtin_fabs(gf(esp + 4u) - half), f = (k + k) - (y + x), zero = gf(0x586638u);
        scratch = fbits((float)x);
        t = f > t ? t : f < zero ? zero : f;
    }
    G32(esp + 12u) = scratch;
    t *= (double)a;
    cut = __builtin_fabs(t) < 0x1p63 ? vcvtd_s64_f64(t) : INT64_MIN;
    g_eax = (uint32_t)cut << 24 | (col & 0xFFFFFFu);
    g_ecx = fbits(a);
    g_edx = (uint32_t)((uint64_t)cut >> 32);
    g_esp = esp + 4u;
}

/* 0x000C3A70, triangles (loc_000C4247, loc_000C4470): a vertex buffer of 36-byte vertices from the arrays of a mesh the
 * game deforms itself. ~2900 triangles a frame in a fight, 54 lifted instructions per corner. frame: its esp; tri: 16-byte
 * triangles (three corner numbers, three texture corner numbers) up to [frame + 0x1C]; uvoff 0: the corner numbers pick
 * the texture corners too, 6: their own do. def: the colour when the mesh has none. Returns the number of triangles. */
uint32_t resot_mesh_tris(uint32_t frame, uint32_t out, uint32_t nrm, uint32_t tri, uint32_t def, uint32_t uvoff)
{
    const uint8_t *pos = GP(G32(frame + 0x3Cu)), *uv = GP(G32(frame + 0x40u)), *t = GP(tri);
    uint32_t cols = G32(frame + 0x14u), last = def, n = (G32(frame + 0x1Cu) - tri + 15u) >> 4, i;
    const uint8_t *nr = GP(nrm), *cl = GP(cols);
    const uint32_t set = G32(0x5AAB54u), flip = G32(frame + 0x18u);
    uint8_t *o = GP(out);
#define CORNER(k, HAS_N, HAS_C) do { \
        uint32_t v = *(const u16a *)(t + 2u * (k)), w = *(const u16a *)(t + 2u * (k) + uvoff), c = def; \
        size_t at = (size_t)v * 12u; \
        uint8x16_t p = vld1q_u8(pos + at); \
        if (HAS_N) { uint8x16_t q = vld1q_u8(nr + at); vst1q_u8(o, p); vst1q_u8(o + 12, q); } \
        else { vst1_u8(o, vget_low_u8(p)); *(u32a *)(o + 8) = vgetq_lane_u32(vreinterpretq_u32_u8(p), 2); } \
        if (HAS_C) { last = (*(const u32a *)(cl + (size_t)v * 4u) | set) ^ flip; c = __builtin_bswap32(last); c = c >> 8 | c << 24; } \
        *(u32a *)(o + 24) = c; \
        vst1_u8(o + 28, vld1_u8(uv + (size_t)w * 8u)); \
        o += 36; } while (0)
    /* The last corner is as a rule the newest one: its lines are asked for six triangles ahead. */
#define TRIS(HAS_N, HAS_C) for (i = 0; i < n; i++, t += 16) { \
        const size_t f = *(const u16a *)(t + 100), g = *(const u16a *)(t + 100 + uvoff); \
        __builtin_prefetch(t + 192); __builtin_prefetch(pos + f * 12u); __builtin_prefetch(uv + g * 8u); if (HAS_N) __builtin_prefetch(nr + f * 12u); \
        CORNER(0, HAS_N, HAS_C); CORNER(1, HAS_N, HAS_C); CORNER(2, HAS_N, HAS_C); }
    if (nrm) { if (cols) { TRIS(1, 1) } else { TRIS(1, 0) } }
    else { if (cols) { TRIS(0, 1) } else { TRIS(0, 0) } }
#undef TRIS
#undef CORNER
    if (cols) G32(frame + 0x10u) = last;
    return n;
}

/* 0x000A6400 from loc_000A6447 with 0x000A5630: is the object's box (its corners + the object's place) outside one of the
 * five planes of the view? 430 lifted instructions an object. On the way it notes in the object's state whether the box
 * crosses the first plane (bit 0) or another (bit 1). 1: outside. (reT2T's, without its second way for the first plane:
 * here the corner is picked by the sign of the plane's own numbers, and all five add up in the order x, z, y.) */
uint32_t resot_box_outside(uint32_t obj, uint32_t box)
{
    static const uint32_t nrm[5] = { 0x5E1A98u, 0x5E1ABCu, 0x5E1AB0u, 0x5E1AD4u, 0x5E1AC8u };
    float32x4_t place = ld4(G32(obj + 0xCu) + 0x30u), from = ld4(0x5E1AA4u), h, l;
    uint32_t flags = G32(obj), st = 0, holder, i, bits = 0;
    const float limit = gf(0x5E1A94u);
    if (flags & 0x4002u) {
        holder = G32(obj + 0x14u);
        if (holder && G32(holder)) st = G32(holder) + ((flags & 2u) ? 0x44u : 0x11u);
        if (st) G8(st) = 0;
    }
    h = vsubq_f32(vaddq_f32(ld4(box + 0xCu), place), from);
    l = vsubq_f32(vaddq_f32(ld4(box), place), from);
#define SUM(v) (vget_lane_f32(vadd_f32(vget_low_f32(v), vget_high_f32(v)), 0) + vgetq_lane_f32(v, 1))
    for (i = 0; i < 5; i++) {
        float32x4_t n = ld4(nrm[i]), a;
        uint32x4_t m = vcgtzq_f32(n);
        a = vmulq_f32(n, vbslq_f32(m, h, l));
        if (limit > SUM(a)) return 1;
        if (st && !(i && (bits & 2u))) {
            a = vmulq_f32(n, vbslq_f32(m, l, h));
            if (limit > SUM(a)) { bits |= i ? 2u : 1u; G8(st) = (uint8_t)bits; }
        }
    }
    return 0;
#undef SUM
}

/* ── Fire that shakes at 60 pictures a second ── (2026-12-26, seen on the ship's deck)
 * The particle routine (0x0039F5F0) was made for the Xbox's steady 30 pictures a second. Two of its counts round down and
 * so depend on how the time is cut into pictures:
 * 1. The picture book. Fire is a sheet of small pictures shown one after the other. A byte in each particle counts 1/120
 *    seconds, whole ones a picture (0x0039FBAF); when it has reached the emitter's limit (+0x12E) the next picture of the
 *    game shows the next small one and nothing is counted (0x0039FABB). On the Xbox a picture is 33,333 us = 3.99996 of
 *    these: 3 are counted, and a small picture stays for limit / 3 (rounded up) + 1 pictures of 1/30 s. At a locked 60 a
 *    picture is 1.99 to 2.01: now 1, now 2, and only one uncounted: up to twice as fast, and uneven.
 *    Here the byte counts finer parts of the game's own clock, and a small picture stays as long as on the Xbox.
 * 2. The steps. Particles move in steps of 1/60 s (0x0039FA31) and the rest is kept. An emitter starts with a rest of 0, so
 *    at 60 a second the smallest unevenness of the clock makes it 0 steps in one picture and 2 in the next: they stand,
 *    then jump. Here a picture of about n/60 s makes n steps as long as the rest stays within half a step below 0 and
 *    half a step above 1; no time is lost.
 * RESOT_FIRE_CLASSIC=1: the game's own counts. RESOT_FIRE_TRACE=1: what is found, once per kind. */
static int s_fire_mode = -1;    /* bit 0: as described, bit 1: trace */
static __attribute__((noinline, cold)) int fire_init(void)
{
    const char *c = getenv("RESOT_FIRE_CLASSIC"), *t = getenv("RESOT_FIRE_TRACE");
    return s_fire_mode = (c && *c == '1' ? 0 : 1) | (t && *t == '1' ? 2 : 0);
}
static inline int fire_mode(void) { return __builtin_expect(s_fire_mode < 0, 0) ? fire_init() : s_fire_mode; }
/* The trace: each kind of picture book once; every ten seconds of game time how many steps the pictures made and how long
 * the small pictures stayed, in 1/60 s of game time. */
static uint32_t s_fire_steps[5], s_fire_stay[24], s_fire_told;
static __attribute__((noinline, cold)) void fire_trace(uint32_t part, uint32_t emit)
{
    static struct { uint32_t part, image; double since; } last[4096];
    static uint32_t seen[64], n;
    const uint32_t key = G32(emit + 0x12Cu) & 0xFFFFFFu, h = (part >> 4) * 2654435761u >> 20, image = G8(part + 1u) & 0x7Fu;
    const double now = (double)*(const int64_t __attribute__((may_alias)) *)GP(0x952CF0u) * 60e-6;
    uint32_t i;
    for (i = 0; i < n; i++) if (seen[i] == key) break;
    if (i == n && n < 64) { seen[n++] = key; fprintf(stderr, "[FIRE] picture book %u x %u, limit %u of 1/120 s, flags %08X %08X\n", key & 255u, key >> 8 & 255u, key >> 16, G32(emit + 0x14u), G32(emit + 0x18u)); }
    if (last[h].part != part) { last[h].part = part; last[h].image = image; last[h].since = -1.0; }
    else if (last[h].image != image) {
        const uint32_t d = (uint32_t)(now - last[h].since + 0.5);
        if (last[h].since > 0) s_fire_stay[d < 23u ? d : 23u]++;
        last[h].image = image; last[h].since = now;
    }
    if ((uint32_t)(now / 600.0) != s_fire_told) {
        s_fire_told = (uint32_t)(now / 600.0);
        fprintf(stderr, "[FIRE] steps 0: %u, 1: %u, 2: %u, 3: %u, more: %u; stays (1/60 s)", s_fire_steps[0], s_fire_steps[1], s_fire_steps[2], s_fire_steps[3], s_fire_steps[4]);
        for (i = 0; i < 24u; i++) if (s_fire_stay[i]) fprintf(stderr, " %u: %u", i, s_fire_stay[i]);
        fprintf(stderr, "\n");
        memset(s_fire_steps, 0, sizeof s_fire_steps); memset(s_fire_stay, 0, sizeof s_fire_stay);
    }
}
/* part: the particle, emit: its emitter's description, obj: the object it hangs on.
 * 0: the game's own count, 1: the next small picture now (goto 0x0039FABB), 2: not yet (goto 0x0039FC09). */
uint32_t resot_fire_book(uint32_t part, uint32_t emit, uint32_t obj)
{
    uint32_t limit, stay, unit, count, add, clock, rate = 0;
    double now, dt, per;
    const int mode = fire_mode();
    if (__builtin_expect(mode & 2, 0)) fire_trace(part, emit);
    if (!(mode & 1)) return 0;
    clock = G32(0x91EE0Cu);
    if (!obj || !G32(0x91ED5Cu) || (clock && G32(clock + 0x50u) - 3u < 3u)) return 0;     /* no clock; time runs back (0x0006C7D6) */
    if (G32(obj) & 0x400000u) {                     /* 0x0006C760: whose clock the object follows, and how fast it goes */
        uint32_t p = G32(obj + 0x14u);
        if (p) p = G32(p + 8u);
        if (p) p = G32(p + 4u);
        if (p) rate = G32(p + 0x18u);
    }
    if (!rate) rate = G32(obj + 0x18u);
    limit = G8(emit + 0x12Eu);
    stay = (limit + 2u) / 3u + 1u;                  /* pictures of the Xbox */
    unit = 240u / stay; if (unit > 16u) unit = 16u; /* parts of 1/30 s the byte counts */
    now = (double)*(const int64_t __attribute__((may_alias)) *)GP(0x952CF0u);       /* the game's time so far and this picture's share, us */
    dt = (double)gf(0x84266Cu) * 1e6;
    if (!(dt >= 0.0 && dt < 1e6) || now < dt) return 0;
    per = (double)unit * 30e-6 * (rate ? __builtin_fabs((double)gf(rate + 0x3Cu)) : 1.0);
    if (!(per * dt < 240.0)) return 0;
    add = (uint32_t)((int64_t)(now * per) - (int64_t)((now - dt) * per));
    count = G8(part + 2u) + add;
    if (count + (add >> 1) >= stay * unit) return 1;    /* the picture nearest to the right moment */
    G8(part + 2u) = (uint8_t)count;
    return 2;
}
/* rest: where the emitter keeps its rest, time: the picture's time, in; both and the steps' time out. The number of steps. */
uint32_t resot_fire_steps(uint32_t rest, uint32_t time, uint32_t out)
{
    const float step = gf(0x587088u), dt = gf(time), all = gf(rest) + dt;
    float x, t;
    int32_t n, near_;
    const int mode = fire_mode();
    near_ = (mode & 1) && dt >= 0.0f && dt < 1.0f ? (int32_t)(dt * 60.0f + 0.5f) : -1;
    x = all * gf(0x586650u);
    n = (int32_t)x;
    if (near_ >= 0) {
        if (x >= (float)near_ - 0.5f && x < (float)near_ + 1.5f) n = near_;
        else if (n < 0) n = 0;
    }
    if (__builtin_expect(mode & 2, 0) && n >= 0) s_fire_steps[n < 4 ? n : 4]++;
    t = (float)n * step;
    G32(rest) = fbits(all - t);
    G32(time) = G32(out) = fbits(t);
    return (uint32_t)n;
}
