/* RE-SoT: bulk upload conversion. Walk Morton masks once per row instead
 * of regenerating/depositing both masks for every texel (16 ms for retail
 * 512x512 P8 light maps). No host GPU API, shared by Windows and Android. */
#ifndef RESOT_NV2A_TEXTURE_UPLOAD_H
#define RESOT_NV2A_TEXTURE_UPLOAD_H
#include "../d3d/d3d8_swizzle.h"

static int resot_decode_swizzled(uint32_t *dst, const uint8_t *src,
    uint32_t w, uint32_t h, uint32_t fmt, const uint32_t *palette)
{
    uint32_t mx, my, sx, sy = 0, x, y;
    if (fmt != 0x06 && fmt != 0x07 && fmt != 0x0B) return 0;
    if (!w || !h || (w & (w-1)) || (h & (h-1))) return 0;
    if (fmt == 0x0B && !palette) return 0;
    xbox_swizzle_masks(w,h,&mx,&my);
    for (y = 0; y < h; y++) {
        sx = 0;
        for (x = 0; x < w; x++) {
            uint32_t at = sx | sy, argb;
            if (fmt == 0x0B) argb = palette[src[at]];
            else {
                memcpy(&argb, src + (size_t)at*4, 4);
                if (fmt == 0x07) argb |= 0xFF000000u;
            }
            *dst++ = argb;
            sx = (sx - mx) & mx;
        }
        sy = (sy - my) & my;
    }
    return 1;
}
/* RE-SoT (Switch stutter): every format resot_decode_swizzled does not take
 * went through sample_tex one texel at a time -- 1.3 ms for a 256x256 DXT1,
 * 35-100 ms bursts on the executor when a room streams in its textures, and
 * the title thread waits on that. These walk the image once and give
 * bit-identical texels to sample_tex (tests/nv2a_native_gpu checks it). */
static inline uint32_t resot_texel16(uint32_t lin, uint32_t t)
{
    switch (lin) {
    case 0x10: return ((t & 0x8000u) ? 0xFF000000u : 0u)
        | (d3d8_expand_channel((t >> 10) & 0x1F, 5) << 16)
        | (d3d8_expand_channel((t >>  5) & 0x1F, 5) <<  8)
        |  d3d8_expand_channel( t        & 0x1F, 5);
    case 0x1C: return 0xFF000000u
        | (d3d8_expand_channel((t >> 10) & 0x1F, 5) << 16)
        | (d3d8_expand_channel((t >>  5) & 0x1F, 5) <<  8)
        |  d3d8_expand_channel( t        & 0x1F, 5);
    case 0x11: return 0xFF000000u
        | (d3d8_expand_channel((t >> 11) & 0x1F, 5) << 16)
        | (d3d8_expand_channel((t >>  5) & 0x3F, 6) <<  8)
        |  d3d8_expand_channel( t        & 0x1F, 5);
    default: /* 0x1D */ return (d3d8_expand_channel((t >> 12) & 0x0F, 4) << 24)
        | (d3d8_expand_channel((t >>  8) & 0x0F, 4) << 16)
        | (d3d8_expand_channel((t >>  4) & 0x0F, 4) <<  8)
        |  d3d8_expand_channel( t        & 0x0F, 4);
    }
}

static inline uint32_t resot_texel(uint32_t lin, const uint8_t *p, uint32_t u)
{
    uint32_t t;
    switch (lin) {
    case 0x12: memcpy(&t, p + (size_t)u*4, 4); return t;
    case 0x1E: memcpy(&t, p + (size_t)u*4, 4); return t | 0xFF000000u;
    case 0x3F: memcpy(&t, p + (size_t)u*4, 4);
        return (t & 0xFF00FF00u) | ((t & 0xFF) << 16) | ((t >> 16) & 0xFF);
    case 0x40: memcpy(&t, p + (size_t)u*4, 4);
        return ((t & 0xFFu) << 24) | (((t >> 8) & 0xFFu) << 16)
             | (((t >> 16) & 0xFFu) << 8) | ((t >> 24) & 0xFFu);
    case 0x41: memcpy(&t, p + (size_t)u*4, 4); return ((t & 0xFFu) << 24) | (t >> 8);
    case 0x13: t = p[u]; return 0xFF000000u | (t << 16) | (t << 8) | t;
    case 0x1F: return ((uint32_t)p[u] << 24) | 0x00FFFFFFu;
    /* reT2T: brightness with its own alpha (the heat haze's ripples), and brightness as alpha too */
    case 0x20: return ((uint32_t)p[(size_t)u*2 + 1] << 24) | p[(size_t)u*2] * 0x010101u;
    case 0x1B: return p[u] * 0x01010101u;
    default: { uint16_t h; memcpy(&h, p + (size_t)u*2, 2); return resot_texel16(lin, h); }
    }
}

static inline uint32_t resot_lin_twin(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: return 0x13; case 0x02: return 0x10; case 0x03: return 0x1C;
    case 0x04: return 0x1D; case 0x05: return 0x11; case 0x06: return 0x12;
    case 0x07: return 0x1E; case 0x19: return 0x1F;
    case 0x1A: case 0x20: return 0x20; case 0x01: case 0x1B: return 0x1B; /* reT2T */
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x1C: case 0x1D:
    case 0x1E: case 0x1F: case 0x3F: case 0x40: case 0x41: return fmt;
    default: return 0;
    }
}

/* One DXT1/3/5 block to 16 ARGB texels, the arithmetic of
 * d3d8_dxt_decode_texel done once per block instead of once per texel. */
static inline void resot_dxt_block(const uint8_t *b, uint32_t fmt, uint32_t out[16])
{
    uint32_t alpha[16], c[4], c0, c1, i, idx, a[8];
    int wide = fmt != 0x0C;
    for (i = 0; i < 16; i++) alpha[i] = 255u;
    if (wide) {
        if (fmt == 0x0E) {
            for (i = 0; i < 16; i++) {
                uint32_t nib = b[i >> 1];
                alpha[i] = d3d8_expand_channel((i & 1u) ? (nib >> 4) : (nib & 0x0Fu), 4);
            }
        } else {
            uint32_t a0 = b[0], a1 = b[1];
            uint64_t bits = 0;
            for (i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
            a[0] = a0; a[1] = a1;
            if (a0 > a1)
                for (i = 1; i < 7; i++) a[i + 1] = ((7 - i) * a0 + i * a1) / 7;
            else {
                for (i = 1; i < 5; i++) a[i + 1] = ((5 - i) * a0 + i * a1) / 5;
                a[6] = 0; a[7] = 255;
            }
            for (i = 0; i < 16; i++) alpha[i] = a[(bits >> (3 * i)) & 7u];
        }
        b += 8;
    }
    c0 = (uint32_t)b[0] | ((uint32_t)b[1] << 8);
    c1 = (uint32_t)b[2] | ((uint32_t)b[3] << 8);
    for (i = 0; i < 2; i++) {
        uint32_t rgb = i ? c1 : c0;
        c[i] = (d3d8_expand_channel((rgb >> 11) & 0x1Fu, 5) << 16)
             | (d3d8_expand_channel((rgb >>  5) & 0x3Fu, 6) <<  8)
             |  d3d8_expand_channel( rgb        & 0x1Fu, 5);
    }
    c[2] = c[3] = 0;
    if (c0 > c1 || wide) {
        for (i = 0; i < 3; i++) {
            uint32_t sh = i * 8, m0 = (c[0] >> sh) & 0xFFu, m1 = (c[1] >> sh) & 0xFFu;
            c[2] |= ((2 * m0 + m1) / 3) << sh;
            c[3] |= ((m0 + 2 * m1) / 3) << sh;
        }
    } else {
        for (i = 0; i < 3; i++) {
            uint32_t sh = i * 8, m0 = (c[0] >> sh) & 0xFFu, m1 = (c[1] >> sh) & 0xFFu;
            c[2] |= ((m0 + m1) / 2) << sh;
        }
    }
    idx = (uint32_t)b[4] | ((uint32_t)b[5] << 8) | ((uint32_t)b[6] << 16) | ((uint32_t)b[7] << 24);
    for (i = 0; i < 16; i++) {
        uint32_t s = (idx >> (2 * i)) & 3u, al = alpha[i];
        if (!wide && c0 <= c1 && s == 3) al = 0;
        out[i] = (al << 24) | (c[s] & 0x00FFFFFFu);
    }
}

#if defined(__aarch64__)
/* reT2T: the same texels sixteen at a time. A block's four colours lie in one register and each row of indices (one byte) picks
 * the bytes to copy, so a block costs the palette and four table look-ups instead of sixteen loops; alpha likewise. The room
 * streaming hitches are mostly this (the executor unpacks every new texture). Checked against resot_dxt_block bit by bit on the
 * Mac (33 million random blocks of every kind, odd sizes included). */
#include <arm_neon.h>
static uint8_t s_dxt_row[256][16];   /* index byte -> byte numbers of the four texels */
static uint8_t s_x5[32], s_x6[64];   /* d3d8_expand_channel: v * 255 / 31 and / 63, rounded down (not the usual copied bits) */
static void resot_dxt_tables(void)
{
    uint32_t v, i, b;
    for (v = 0; v < 32; v++) s_x5[v] = (uint8_t)d3d8_expand_channel(v, 5);
    for (v = 0; v < 64; v++) s_x6[v] = (uint8_t)d3d8_expand_channel(v, 6);
    for (v = 0; v < 256; v++) for (i = 0; i < 4; i++) for (b = 0; b < 4; b++)
        s_dxt_row[v][i * 4 + b] = (uint8_t)(((v >> (2 * i)) & 3u) * 4 + b);
}
static inline uint32_t resot_565(uint32_t v)
{
    return (uint32_t)s_x5[(v >> 11) & 31u] << 16 | (uint32_t)s_x6[(v >> 5) & 63u] << 8 | s_x5[v & 31u];
}
/* One colour part (8 bytes) as four rows of ARGB; alpha 0 where `wide`, else 255 (0 for the fourth entry of a three-colour block). */
static inline __attribute__((always_inline)) void resot_dxt_rows(const uint8_t *b, int wide, uint8x16_t row[4])
{
    uint32_t w, c0, c1, p0, p1, c[4];
    memcpy(&w, b, 4);
    c0 = w & 0xFFFFu; c1 = w >> 16;
    p0 = resot_565(c0); p1 = resot_565(c1);
    c[0] = p0; c[1] = p1;
    if (c0 > c1 || wide) {
        /* thirds of 0..765: x / 3 == x * 0xAAAB >> 17 in that range */
        uint32_t i;
        c[2] = c[3] = 0;
        for (i = 0; i < 24; i += 8) {
            uint32_t m0 = (p0 >> i) & 255u, m1 = (p1 >> i) & 255u;
            c[2] |= ((2 * m0 + m1) * 0xAAABu >> 17) << i;
            c[3] |= ((m0 + 2 * m1) * 0xAAABu >> 17) << i;
        }
        if (!wide) { c[0] |= 0xFF000000u; c[1] |= 0xFF000000u; c[2] |= 0xFF000000u; c[3] |= 0xFF000000u; }
    } else {    /* halves, byte by byte; the fourth is black without alpha */
        c[2] = ((p0 & p1) + (((p0 ^ p1) & 0x00FEFEFEu) >> 1)) | 0xFF000000u;
        c[3] = 0;
        c[0] |= 0xFF000000u; c[1] |= 0xFF000000u;
    }
    {
        const uint8x16_t t = vreinterpretq_u8_u32(vld1q_u32(c));
        row[0] = vqtbl1q_u8(t, vld1q_u8(s_dxt_row[b[4]]));
        row[1] = vqtbl1q_u8(t, vld1q_u8(s_dxt_row[b[5]]));
        row[2] = vqtbl1q_u8(t, vld1q_u8(s_dxt_row[b[6]]));
        row[3] = vqtbl1q_u8(t, vld1q_u8(s_dxt_row[b[7]]));
    }
}
/* The alpha part (8 bytes) of DXT3 (0x0E) or DXT5 (0x0F) as sixteen bytes. */
static inline __attribute__((always_inline)) uint8x16_t resot_dxt_alpha(const uint8_t *b, uint32_t fmt)
{
    if (fmt == 0x0E) {
        const uint8x8_t v = vld1_u8(b), lo = vand_u8(v, vdup_n_u8(15)), hi = vshr_n_u8(v, 4);
        const uint8x16_t n = vcombine_u8(vzip1_u8(lo, hi), vzip2_u8(lo, hi));
        return vorrq_u8(n, vshlq_n_u8(n, 4));
    } else {
        uint32_t a0 = b[0], a1 = b[1], i;
        uint64_t bits, lo = 0, hi = 0;
        uint8_t a[8];
        memcpy(&bits, b, 8); bits >>= 16;
        a[0] = (uint8_t)a0; a[1] = (uint8_t)a1;
        if (a0 > a1) for (i = 1; i < 7; i++) a[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) * 9363u >> 16);   /* / 7 for 0..1785 */
        else { for (i = 1; i < 5; i++) a[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) * 13108u >> 16); a[6] = 0; a[7] = 255; } /* / 5 for 0..1275 */
        for (i = 0; i < 8; i++) { lo |= ((bits >> (3 * i)) & 7u) << (8 * i); hi |= ((bits >> (3 * (i + 8))) & 7u) << (8 * i); }
        return vqtbl1q_u8(vcombine_u8(vld1_u8(a), vdup_n_u8(0)), vcombine_u8(vcreate_u8(lo), vcreate_u8(hi)));
    }
}
static const uint8_t s_dxt_a[4][16] = {   /* alpha i goes to the top byte of texel i; 255: zero */
    {255,255,255,0, 255,255,255,1, 255,255,255,2, 255,255,255,3}, {255,255,255,4, 255,255,255,5, 255,255,255,6, 255,255,255,7},
    {255,255,255,8, 255,255,255,9, 255,255,255,10, 255,255,255,11}, {255,255,255,12, 255,255,255,13, 255,255,255,14, 255,255,255,15}};
static void resot_dxt_image(uint32_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t fmt)
{
    const uint32_t wide = fmt != 0x0C, bb = wide ? 16 : 8, bw = (w + 3) >> 2, bh = (h + 3) >> 2;
    const uint8x16_t a0 = vld1q_u8(s_dxt_a[0]), a1 = vld1q_u8(s_dxt_a[1]), a2 = vld1q_u8(s_dxt_a[2]), a3 = vld1q_u8(s_dxt_a[3]);
    uint32_t bx, by, j;
    for (by = 0; by < bh; by++) {
        const uint32_t rows = h - by * 4 < 4 ? h - by * 4 : 4;
        for (bx = 0; bx < bw; bx++, src += bb) {
            const uint32_t cols = w - bx * 4 < 4 ? w - bx * 4 : 4;
            uint32_t *d = dst + (size_t)(by * 4) * w + bx * 4;
            uint8x16_t row[4];
            __builtin_prefetch(src + 256);
            if (wide) {
                const uint8x16_t al = resot_dxt_alpha(src, fmt);
                resot_dxt_rows(src + 8, 1, row);
                row[0] = vorrq_u8(row[0], vqtbl1q_u8(al, a0)); row[1] = vorrq_u8(row[1], vqtbl1q_u8(al, a1));
                row[2] = vorrq_u8(row[2], vqtbl1q_u8(al, a2)); row[3] = vorrq_u8(row[3], vqtbl1q_u8(al, a3));
            } else resot_dxt_rows(src, 0, row);
            if (rows == 4 && cols == 4) {
                vst1q_u8((uint8_t *)d, row[0]); vst1q_u8((uint8_t *)(d + w), row[1]);
                vst1q_u8((uint8_t *)(d + (size_t)w * 2), row[2]); vst1q_u8((uint8_t *)(d + (size_t)w * 3), row[3]);
            } else for (j = 0; j < rows; j++) { uint32_t px[4]; vst1q_u8((uint8_t *)px, row[j]); memcpy(d + (size_t)w * j, px, cols * 4u); }
        }
    }
}
/* Whole rows of 32-bit texels: a film's picture, 640x480 thirty times a second. */
static inline int resot_linear32(uint32_t *dst, const uint8_t *src, uint32_t w, uint32_t h, uint32_t pitch, uint32_t lin)
{
    uint32_t x, y;
    if (lin != 0x12 && lin != 0x1E) return 0;
    for (y = 0; y < h; y++, src += pitch, dst += w) {
        if (lin == 0x12) { memcpy(dst, src, (size_t)w * 4); continue; }
        for (x = 0; x + 16 <= w; x += 16) {
            const uint32x4_t top = vdupq_n_u32(0xFF000000u);
            uint32x4x4_t q = vld1q_u32_x4((const uint32_t *)(const void *)(src + (size_t)x * 4));
            q.val[0] = vorrq_u32(q.val[0], top); q.val[1] = vorrq_u32(q.val[1], top); q.val[2] = vorrq_u32(q.val[2], top); q.val[3] = vorrq_u32(q.val[3], top);
            vst1q_u32_x4(dst + x, q);
        }
        for (; x < w; x++) { uint32_t t; memcpy(&t, src + (size_t)x * 4, 4); dst[x] = t | 0xFF000000u; }
    }
    return 1;
}
/* RESOT_DXT_FAST=0: block by block, texel by texel, as before. */
static int resot_dxt_fast(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RESOT_DXT_FAST");
        resot_dxt_tables();
        on = !(e && *e == '0');
    }
    return on;
}
#endif

/* `pitch` is the row stride of a linear (LIN_) source; ignored otherwise. */
static int resot_decode_fast(uint32_t *dst, const uint8_t *src,
    uint32_t w, uint32_t h, uint32_t pitch, uint32_t fmt)
{
    uint32_t x, y, lin;
    if (!w || !h) return 0;
    if (fmt == 0x0C || fmt == 0x0E || fmt == 0x0F) {
        uint32_t bb = fmt == 0x0C ? 8 : 16, bw = (w + 3) >> 2, bh = (h + 3) >> 2, bx, by;
        uint32_t px[16];
#if defined(__aarch64__)
        if (resot_dxt_fast()) { resot_dxt_image(dst, src, w, h, fmt); return 1; }   /* reT2T */
#endif
        for (by = 0; by < bh; by++) for (bx = 0; bx < bw; bx++) {
            uint32_t i, j, rows = h - by*4 < 4 ? h - by*4 : 4, cols = w - bx*4 < 4 ? w - bx*4 : 4;
            resot_dxt_block(src + ((size_t)by * bw + bx) * bb, fmt, px);
            for (j = 0; j < rows; j++) for (i = 0; i < cols; i++)
                dst[(size_t)(by*4 + j) * w + bx*4 + i] = px[j*4 + i];
        }
        return 1;
    }
    lin = resot_lin_twin(fmt);
    if (!lin) return 0;
    if (d3d8_format_is_swizzled(fmt)) {
        uint32_t mx, my, sx, sy = 0;
        xbox_swizzle_masks(w, h, &mx, &my);
        for (y = 0; y < h; y++) {
            sx = 0;
            for (x = 0; x < w; x++) {
                *dst++ = resot_texel(lin, src, sx | sy);
                sx = (sx - mx) & mx;
            }
            sy = (sy - my) & my;
        }
    } else {
#if defined(__aarch64__)
        if (resot_linear32(dst, src, w, h, pitch, lin)) return 1;   /* reT2T */
#endif
        for (y = 0; y < h; y++, src += pitch)
            for (x = 0; x < w; x++) *dst++ = resot_texel(lin, src, x);
    }
    return 1;
}
#endif
