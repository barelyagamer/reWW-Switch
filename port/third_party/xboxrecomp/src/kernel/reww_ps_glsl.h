/* reWW: one NV2A register-combiner state as short GLSL, straight for uam.
 *
 * The specialized program (resot_native_specialize.h) is the reference shader with
 * its selectors folded; what stays are the clamps of every combiner input and
 * output, which no compiler can drop because it does not know that a texture or a
 * vertex colour is already 0..1. The one-stage "simple" program is worse: one
 * shader for all its states, 179 instructions (227 with the alpha test) where
 * texture * colour * 2 with fog needs 30 (37). On the console the flame of the
 * Recall altar, 20 layers of it over the screen, took 28 ms of GPU for that.
 *
 * This follows resot_ps_emit (same statements, same order) but keeps the range of
 * every value and writes a clamp only where it can change something. The results
 * are checked against the reference program over random inputs
 * (devdata/tools/pstest). Needs a canonical key. */
#ifndef REWW_PS_GLSL_H
#define REWW_PS_GLSL_H
#include "resot_native_combiner.h"
#include <stdarg.h>

#define REWW_PS_GLSL_VERSION 2u

typedef struct { char s[72]; float lo, hi; } RwVal;      /* a vec3 or float expression: a name or a constant */
typedef struct { char *out; size_t cap, len; int bad, tmp; } RwOut;
static inline void rw_put(RwOut *o, const char *f, ...)
{
    va_list a; int n;
    if (o->bad) return;
    va_start(a, f); n = vsnprintf(o->out + o->len, o->cap - o->len, f, a); va_end(a);
    if (n < 0 || (size_t)n >= o->cap - o->len) o->bad = 1; else o->len += (size_t)n;
}
static inline RwVal rw_const(float v)
{
    RwVal r; snprintf(r.s, sizeof r.s, v < 0 ? "(%.1f)" : "%.1f", (double)v); r.lo = r.hi = v; return r;
}
static inline int rw_is(const RwVal *v, float c) { return v->lo == c && v->hi == c; }
/* a new variable holding the expression; wide: vec3 */
static inline RwVal rw_new(RwOut *o, int wide, float lo, float hi, const char *f, ...)
{
    RwVal r; char e[400]; va_list a;
    if (lo == hi) return rw_const(lo);
    va_start(a, f); vsnprintf(e, sizeof e, f, a); va_end(a);
    snprintf(r.s, sizeof r.s, "v%d", o->tmp++); r.lo = lo; r.hi = hi;
    rw_put(o, wide ? " vec3 %s=vec3(%s);\n" : " float %s=%s;\n", r.s, e);
    return r;
}
static inline RwVal rw_clamp(RwOut *o, int wide, RwVal x, float lo, float hi)
{
    if (x.lo >= lo && x.hi <= hi) return x;
    if (x.lo == x.hi) return rw_const(x.lo < lo ? lo : hi);
    return rw_new(o, wide, x.lo > lo ? x.lo : lo, x.hi < hi ? x.hi : hi, "clamp(%s,%.1f,%.1f)", x.s, (double)lo, (double)hi);
}
/* the input mappings (map_in) */
static inline RwVal rw_map_in(RwOut *o, int wide, RwVal x, uint32_t bits)
{
    uint32_t m = (bits >> 5) & 7;
    RwVal p;
    if (m == 6) return x;
    if (m == 7) return rw_new(o, wide, -x.hi, -x.lo, "-%s", x.s);
    if (m == 1) { p = rw_clamp(o, wide, x, 0.0f, 1.0f); return rw_new(o, wide, 1.0f - p.hi, 1.0f - p.lo, "1.0-%s", p.s); }
    p = x;
    if (x.lo < 0.0f) p = x.hi <= 0.0f ? rw_const(0.0f) : rw_new(o, wide, 0.0f, x.hi, wide ? "max(%s,vec3(0.0))" : "max(%s,0.0)", x.s);
    if (m == 0) return p;
    if (m == 2) return rw_new(o, wide, 2 * p.lo - 1, 2 * p.hi - 1, "2.0*%s-1.0", p.s);
    if (m == 3) return rw_new(o, wide, 1 - 2 * p.hi, 1 - 2 * p.lo, "1.0-2.0*%s", p.s);
    if (m == 4) return rw_new(o, wide, p.lo - 0.5f, p.hi - 0.5f, "%s-0.5", p.s);
    return rw_new(o, wide, 0.5f - p.hi, 0.5f - p.lo, "0.5-%s", p.s);
}
static inline RwVal rw_mul(RwOut *o, int wide, RwVal a, RwVal b)
{
    float q[4], lo, hi; int i;
    if (rw_is(&a, 0) || rw_is(&b, 0)) return rw_const(0);
    if (rw_is(&a, 1)) return b;
    if (rw_is(&b, 1)) return a;
    q[0] = a.lo * b.lo; q[1] = a.lo * b.hi; q[2] = a.hi * b.lo; q[3] = a.hi * b.hi;
    lo = hi = q[0];
    for (i = 1; i < 4; i++) { if (q[i] < lo) lo = q[i]; if (q[i] > hi) hi = q[i]; }
    return rw_new(o, wide, lo, hi, "%s*%s", a.s, b.s);
}
static inline RwVal rw_dot(RwOut *o, RwVal a, RwVal b)
{
    RwVal m; char t[2][80]; float q[4], lo, hi; int i;
    if (rw_is(&a, 0) || rw_is(&b, 0)) return rw_const(0);
    q[0] = a.lo * b.lo; q[1] = a.lo * b.hi; q[2] = a.hi * b.lo; q[3] = a.hi * b.hi;
    lo = hi = q[0];
    for (i = 1; i < 4; i++) { if (q[i] < lo) lo = q[i]; if (q[i] > hi) hi = q[i]; }
    if (lo == hi) return rw_const(3 * lo);
    snprintf(t[0], sizeof t[0], "vec3(%s)", a.s); snprintf(t[1], sizeof t[1], "vec3(%s)", b.s);
    m = rw_new(o, 1, 3 * lo, 3 * hi, "dot(%s,%s)", t[0], t[1]);
    return m;
}
static inline RwVal rw_add(RwOut *o, int wide, RwVal a, RwVal b)
{
    if (rw_is(&a, 0)) return b;
    if (rw_is(&b, 0)) return a;
    return rw_new(o, wide, a.lo + b.lo, a.hi + b.hi, "%s+%s", a.s, b.s);
}
static inline RwVal rw_sel(RwOut *o, int wide, const char *c, RwVal a, RwVal b)   /* c ? a : b */
{
    if (!strcmp(a.s, b.s)) return a;
    return rw_new(o, wide, a.lo < b.lo ? a.lo : b.lo, a.hi > b.hi ? a.hi : b.hi, wide ? "%s?vec3(%s):vec3(%s)" : "%s?%s:%s", c, a.s, b.s);
}
/* the output scale and bias, and the registers' -1..1 (map_out3) */
static inline RwVal rw_map_out(RwOut *o, int wide, RwVal x, uint32_t m)
{
    if (m == 0x08) x = rw_new(o, wide, x.lo - 0.5f, x.hi - 0.5f, "%s-0.5", x.s);
    else if (m == 0x10) x = rw_new(o, wide, x.lo * 2, x.hi * 2, "%s*2.0", x.s);
    else if (m == 0x18) x = rw_new(o, wide, (x.lo - 0.5f) * 2, (x.hi - 0.5f) * 2, "(%s-0.5)*2.0", x.s);
    else if (m == 0x20) x = rw_new(o, wide, x.lo * 4, x.hi * 4, "%s*4.0", x.s);
    else if (m == 0x30) x = rw_new(o, wide, x.lo * 0.5f, x.hi * 0.5f, "%s*0.5", x.s);
    return rw_clamp(o, wide, x, -1.0f, 1.0f);
}
typedef struct { RwVal c, a; } RwReg;                    /* rgb, alpha */
static inline RwVal rw_named(const char *s, const char *part, float lo, float hi)
{
    RwVal r; snprintf(r.s, sizeof r.s, "%s.%s", s, part); r.lo = lo; r.hi = hi; return r;
}
static inline RwReg rw_reg(const char *s) { RwReg r; r.c = rw_named(s, "rgb", 0, 1); r.a = rw_named(s, "a", 0, 1); return r; }
static inline RwVal rw_rgb(RwOut *o, const RwReg *q, uint32_t b)
{
    const RwReg *r = &q[b & 15];
    RwVal x = r->c;
    if (b & 0x10) { x = r->a; if (x.lo != x.hi) snprintf(x.s, sizeof x.s, "vec3(%s)", r->a.s); }
    return rw_map_in(o, 1, x, b);
}
static inline RwVal rw_alpha(RwOut *o, const RwReg *q, uint32_t b)
{
    const RwReg *r = &q[b & 15];
    RwVal x = r->a;
    if (!(b & 0x10)) {
        x = r->c;
        if (x.lo != x.hi) {   /* its blue */
            size_t n = strlen(x.s);
            if (n > 4 && !strcmp(x.s + n - 4, ".rgb")) strcpy(x.s + n - 3, "b");
            else strcat(x.s, ".b");
        }
    }
    return rw_map_in(o, 0, x, b);
}
/* reT2T: a stage that looks its texture up with the result of the stage before (p),
 * as NV2A's texture modes do: 15 with alpha and red, 16 with green and blue (T2T's
 * last pass: the picture's tone from a 256x1 table), 6 the own coordinates shifted
 * by that texel's blue and green, signed bytes, through a 2x2 matrix (heat haze:
 * the picture behind, read through a ripple texture). The matrix is in subr[2s] as
 * 00 01 11 10 (ng_constants). The signed bytes are filtered after their sign is
 * known: four texels, weighted here. The guest border is not applied. */
static inline void rw_dependent(RwOut *o, uint32_t s, uint32_t mode, const RwReg *p, int ripple)
{
    if (mode == 6) {
        uint32_t q = s - 1;
        if (ripple) rw_put(o, " vec2 bw%u=fract(u%u*vec2(textureSize(tex%u,0))-0.5);\n"
            " vec4 bx%u=textureGather(tex%u,u%u,2),by%u=textureGather(tex%u,u%u,1);\n"
            " bx%u-=step(0.5,bx%u)*1.00392157;by%u-=step(0.5,by%u)*1.00392157;\n"
            " vec2 bd%u=2.00787402*vec2(mix(mix(bx%u.w,bx%u.z,bw%u.x),mix(bx%u.x,bx%u.y,bw%u.x),bw%u.y),"
            "mix(mix(by%u.w,by%u.z,bw%u.x),mix(by%u.x,by%u.y,bw%u.x),bw%u.y));\n",
            s, q, q, s, q, q, s, q, q, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s, s);
        else rw_put(o, " vec2 bd%u=vec2(0.0);\n", s);
        rw_put(o, " vec2 u%u=(t%u.xy/(t%u.w!=0.0?t%u.w:1.0)+vec2(subr[%u].x*bd%u.x+subr[%u].w*bd%u.y,subr[%u].y*bd%u.x+subr[%u].z*bd%u.y))*tscale[%u].xy;\n",
               s, s, s, s, 2 * s, s, 2 * s, s, 2 * s, s, 2 * s, s, s);
    } else if (p->c.lo == p->c.hi) rw_put(o, " vec2 u%u=vec2(%s);\n", s, p->c.s);
    else {
        char n[8]; size_t e = strcspn(p->c.s, ".");   /* its variable: s0.rgb -> s0 */
        if (e >= sizeof n) { o->bad = 1; return; }
        memcpy(n, p->c.s, e); n[e] = 0;
        if (mode == 16) rw_put(o, " vec2 u%u=%s.gb;\n", s, n);
        else rw_put(o, " vec2 u%u=vec2(%s,%s.r);\n", s, p->a.s, n);
    }
    rw_put(o, " vec4 s%u=texture(tex%u,u%u);\n", s, s, s);
}
/* Returns the text's length, 0 when it does not fit. flat, cube: the texture slots
 * it samples (cube maps in 4-7), for the bindings. */
static inline size_t reww_ps_glsl(char *out, size_t cap, const uint32_t key[RESOT_PS_KEY_WORDS], uint32_t *flat, uint32_t *cube)
{
    RwOut o_ = {out, cap, 0, 0, 0}, *o = &o_;
    RwReg Q[16];
    uint32_t flags = key[RESOT_PS_FLAGS], ctl = key[32], sp = key[33], f0 = key[34], f1 = key[35], s, n, i;
    uint32_t test = key[36], func = key[37], cpm = key[38], clip = 0;
    char name[8];
    RwVal oc, oa;
    *flat = *cube = 0;
    rw_put(o, "#version 460\n"
        "layout(binding=0,std140) uniform PSC{uvec4 cw[8];vec4 fac0[8];vec4 fac1[8];uvec4 ctl;uvec4 atest;vec4 finc0;vec4 finc1;"
        "vec4 fogc;vec4 tscale[4];uvec4 misc;vec4 border[4];vec4 border_info[4];vec4 subr[8];};\n"
        "layout(location=0) in vec4 d0;layout(location=1) in vec4 d1;layout(location=2) in vec4 fog;\n"
        "layout(location=3) in vec4 t0;layout(location=4) in vec4 t1;layout(location=5) in vec4 t2;layout(location=6) in vec4 t3;\n"
        "layout(location=0) out vec4 o;\n");
    for (s = 0; s < 4; s++) if (flags >> (RESOT_PS_BOUND + s) & 1) {
        if (flags >> (RESOT_PS_CUBE + s) & 1) { *cube |= 1u << (s + 4); rw_put(o, "layout(binding=%u) uniform samplerCube tex%u;\n", s + 4, s + 4); }
        else { *flat |= 1u << s; rw_put(o, "layout(binding=%u) uniform sampler2D%s tex%u;\n", s, flags >> (RESOT_PS_DEPTHCMP + s) & 1 ? "Shadow" : "", s); }
        if (flags >> (RESOT_PS_BORDER + s) & 1) clip |= 2;
    }
    if (clip && flags >> REWW_PS_BORDER_UV & 1) rw_put(o, "vec4 guest_border(vec4 x,vec2 uv,vec4 info,vec4 color){"
        "vec2 w=clamp(min(uv,1.0-uv)*info.xy+0.5,0.0,1.0);return mix(color,x,w.x*w.y);}\n");
    else if (clip) rw_put(o, "vec4 guest_border(vec4 x,vec2 uv,vec4 info,vec4 color){vec2 w=vec2(1.0);\n"
        " if(info.z>0.0)w.x=clamp(min(uv.x*info.x+0.5,(1.0-uv.x)*info.x+0.5),0.0,1.0);else if(info.z<0.0)w.x=uv.x>=0.0&&uv.x<1.0?1.0:0.0;\n"
        " if(info.w>0.0)w.y=clamp(min(uv.y*info.y+0.5,(1.0-uv.y)*info.y+0.5),0.0,1.0);else if(info.w<0.0)w.y=uv.y>=0.0&&uv.y<1.0?1.0:0.0;\n"
        " return mix(color,x,w.x*w.y);}\n");
    rw_put(o, "void main(){\n");
    for (i = 0; i < 16; i++) Q[i].c = Q[i].a = rw_const(0);
    for (clip = s = 0; s < 4; s++) {
        uint32_t mode = (sp >> (s * 5)) & 31, bound = flags >> (RESOT_PS_BOUND + s) & 1;
        RwReg x;
        int dep = bound && s && key[39] && !(flags >> (RESOT_PS_CUBE + s) & 1) && resot_ps_dependent(mode);
        x.c = x.a = rw_const(1);
        if (dep) {   /* reT2T: coordinates from the stage before (rw_dependent) */
            rw_dependent(o, s, mode, &Q[7 + s], (flags >> (RESOT_PS_BOUND + s - 1) & 1) && !(flags >> (RESOT_PS_CUBE + s - 1) & 1) && ((sp >> (s * 5 - 5)) & 31) == 1);
            snprintf(name, sizeof name, "s%u", s);
            x = rw_reg(name);
            if (flags >> (RESOT_PS_ALPHA1 + s) & 1) x.a = rw_const(1);
        } else if (bound && key[39] && resot_ps_dot_table(s, mode)) {
            /* reT2T: a lamp on a bumpy surface (T2T 000C0600, 000C06BB): the light's brightness from a table, by the angle to the
             * lamp and to the shine. Stage 1 holds the surface's direction, bytes counted as -1..1 with 128 as zero (dot mapping
             * 1, "D3D"); the coordinates of stages 2 and 3 hold the other two directions. The game's only settings, 0x110 and
             * 0x110000: ng_constants tells when there are others. */
            rw_put(o, " vec3 n3=(vec3(%s)*255.0-128.0)/127.0;\n vec4 s3=texture(tex3,vec2(dot(t2.xyz,n3),dot(t3.xyz,n3))*tscale[3].xy);\n", Q[9].c.s);
            dep = 1;
            x = rw_reg("s3");
            if (flags >> (RESOT_PS_ALPHA1 + 3) & 1) x.a = rw_const(1);
        } else if (bound && flags >> (RESOT_PS_DEPTHCMP + s) & 1) {
            /* reT2T: 1 where the light reaches this point: the sampler compares r/q (in the map's 0..65535, subr.x
             * scales it) with four stored depths and filters the answers. Nothing drawn there (depth 1) or behind the light: lit. */
            rw_put(o, " vec4 s%u=vec4(t%u.w>0.0?textureLod(tex%u,vec3(t%u.xy/t%u.w*tscale[%u].xy,clamp(t%u.z/t%u.w*subr[%u].x,0.0,0.99999)),0.0):1.0);\n",
                   s, s, s, s, s, s, s, s, 2 * s);
            snprintf(name, sizeof name, "s%u", s);
            x = rw_reg(name);
        } else if (bound) {
            snprintf(name, sizeof name, "s%u", s);
            if (!(flags >> (RESOT_PS_CUBE + s) & 1) || (flags & (0x11000u << s)))   /* border or shadow, too */
                rw_put(o, " vec2 u%u=t%u.xy/(t%u.w!=0.0?t%u.w:1.0)*tscale[%u].xy;\n", s, s, s, s, s);
            if (flags >> (RESOT_PS_CUBE + s) & 1) rw_put(o, " vec4 s%u=texture(tex%u,t%u.xyz);\n", s, s + 4, s);
            else if (flags >> (RESOT_PS_SUBRECT + s) & 1)
                rw_put(o, " vec4 s%u=texture(tex%u,clamp(u%u*subr[%u].xy+subr[%u].zw,subr[%u].zw+subr[%u].xy,subr[%u].zw));\n",
                       s, s, s, 2 * s, 2 * s, 2 * s, 2 * s + 1, 2 * s + 1);
            else rw_put(o, " vec4 s%u=texture(tex%u,u%u);\n", s, s, s);
            x = rw_reg(name);
            if (flags >> (RESOT_PS_ALPHA1 + s) & 1) {
                if (flags & (0x11000u << s)) rw_put(o, " s%u.a=1.0;\n", s);   /* the next two may still change it */
                else x.a = rw_const(1);
            }
            if (flags >> (RESOT_PS_BORDER + s) & 1) rw_put(o, " s%u=guest_border(s%u,u%u,border_info[%u],border[%u]);\n", s, s, s, s, s);
            if (flags >> (RESOT_PS_SHADOW + s) & 1)
                rw_put(o, " if(!(all(greaterThanEqual(u%u,vec2(0.0)))&&all(lessThanEqual(u%u,vec2(1.0)))))s%u=vec4(0.0);\n", s, s, s);
        }
        if (dep) { }
        else if (mode == 0) { x.c = rw_const(0); x.a = rw_const(1); }
        else if (mode == 4) {
            snprintf(name, sizeof name, "k%u", s);
            rw_put(o, " vec4 k%u=clamp(t%u,0.0,1.0);\n", s, s);
            x = rw_reg(name);
        } else if (mode > 3) {
            x.c = x.a = rw_const(0);
            if (mode == 5) for (i = 0; i < 4; i++)
                rw_put(o, " if(t%u.%c%s0.0)discard;\n", s, "xyzw"[i], cpm >> (s * 4 + i) & 1 ? ">=" : "<");
        }
        if (!key[39] && s == 0 && bound) clip = 1;   /* no program: colour * texture 0, whatever the stage's mode */
        Q[8 + s] = x;
    }
    if (!key[39]) {
        RwReg d = rw_reg("d0"), t = rw_reg("s0");
        if (flags >> RESOT_PS_ALPHA1 & 1 && !(flags & 0x11000u)) t.a = rw_const(1);
        oc = d.c; oa = d.a;
        if (clip) { oc = rw_mul(o, 1, oc, t.c); oa = rw_mul(o, 0, oa, t.a); }
    } else {
        uint32_t cf = ctl >> 8;
        Q[3].c = rw_named("fogc", "rgb", 0, 1);
        Q[3].a = rw_named("fog", "x", -1e9f, 1e9f); Q[3].a = rw_clamp(o, 0, Q[3].a, 0, 1);
        Q[4] = rw_reg("d0"); Q[5] = rw_reg("d1");
        Q[12].a = sp & 31 ? Q[8].a : rw_const(1);
        n = ctl & 255; if (n > 8) n = 8;
        for (s = 0; s < n; s++) {
            static const uint32_t shift[4] = {24, 16, 8, 0};
            uint32_t icw = key[s * 4], aicw = key[s * 4 + 1], ocw = key[s * 4 + 2], aocw = key[s * 4 + 3];
            uint32_t fl = ocw >> 12, afl = aocw >> 12, j, d;
            RwVal A[4], a[4], pab, pcd, sum, ab, cd, ms, qab, qcd, qs, aab, acd, ams;
            char mux[24] = "";
            snprintf(name, sizeof name, "fac0[%u]", 0u);
            {   char f[12];
                snprintf(f, sizeof f, "fac0[%u]", cf & 0x010 ? s : 0); Q[1] = rw_reg(f);
                snprintf(f, sizeof f, "fac1[%u]", cf & 0x100 ? s : 0); Q[2] = rw_reg(f); }
            if ((fl & 4) || (afl & 4)) {
                snprintf(mux, sizeof mux, "m%u", s);
                if (cf & 1) rw_put(o, " bool m%u=%s>=0.5;\n", s, Q[12].a.s);
                else rw_put(o, " bool m%u=(uint(%s*255.0)&1u)!=0u;\n", s, Q[12].a.s);
            }
            for (j = 0; j < 4; j++) A[j] = rw_rgb(o, Q, icw >> shift[j]);
            for (j = 0; j < 4; j++) a[j] = rw_alpha(o, Q, aicw >> shift[j]);
            pab = fl & 2 ? rw_dot(o, A[0], A[1]) : rw_mul(o, 1, A[0], A[1]);
            pcd = fl & 1 ? rw_dot(o, A[2], A[3]) : rw_mul(o, 1, A[2], A[3]);
            qab = rw_mul(o, 0, a[0], a[1]); qcd = rw_mul(o, 0, a[2], a[3]);
            ab = cd = ms = aab = acd = ams = rw_const(0);
            if (ocw >> 4 & 15) ab = rw_map_out(o, 1, pab, fl & 0x38);
            if (ocw & 15) cd = rw_map_out(o, 1, pcd, fl & 0x38);
            if (ocw >> 8 & 15) { sum = fl & 4 ? rw_sel(o, 1, mux, pcd, pab) : rw_add(o, 1, pab, pcd); ms = rw_map_out(o, 1, sum, fl & 0x38); }
            if (aocw >> 4 & 15) aab = rw_map_out(o, 0, qab, afl & 0x38);
            if (aocw & 15) acd = rw_map_out(o, 0, qcd, afl & 0x38);
            if (aocw >> 8 & 15) { qs = afl & 4 ? rw_sel(o, 0, mux, qcd, qab) : rw_add(o, 0, qab, qcd); ams = rw_map_out(o, 0, qs, afl & 0x38); }
#define RW_BLUE(v) do { RwVal b_ = (v); if (b_.lo != b_.hi) { size_t z_ = strlen(b_.s); \
        if (z_ > 4 && !strcmp(b_.s + z_ - 4, ".rgb")) strcpy(b_.s + z_ - 3, "b"); else strcat(b_.s, ".b"); } Q[d].a = b_; } while (0)
            d = ocw >> 4 & 15;  if (d) { Q[d].c = ab; if (fl & 0x80) RW_BLUE(ab); }
            d = ocw & 15;       if (d) { Q[d].c = cd; if (fl & 0x40) RW_BLUE(cd); }
            d = ocw >> 8 & 15;  if (d) Q[d].c = ms;
            d = aocw >> 4 & 15; if (d) Q[d].a = aab;
            d = aocw & 15;      if (d) Q[d].a = acd;
            d = aocw >> 8 & 15; if (d) Q[d].a = ams;
            Q[0].c = Q[0].a = rw_const(0);
#undef RW_BLUE
        }
        oc = Q[12].c; oa = Q[12].a;
        if (f0 || f1) {
            uint32_t ff = f1 & 255;
            RwVal fa = Q[5].c, fb = Q[12].c, x, y, fA, fB, fC, fD, inv;
            Q[1] = rw_reg("finc0"); Q[2] = rw_reg("finc1");
            if (ff & 0x40) fa = rw_new(o, 1, 1 - fa.hi, 1 - fa.lo, "1.0-%s", fa.s);
            if (ff & 0x20) fb = rw_new(o, 1, 1 - fb.hi, 1 - fb.lo, "1.0-%s", fb.s);
            x = rw_add(o, 1, fa, fb);
            Q[14].c = ff & 0x80 ? rw_clamp(o, 1, x, 0, 1) : x; Q[14].a = rw_const(0);
            x = rw_rgb(o, Q, f1 >> 24); y = rw_rgb(o, Q, f1 >> 16);
            Q[15].c = rw_mul(o, 1, x, y); Q[15].a = rw_const(0);
            fA = rw_rgb(o, Q, f0 >> 24); fB = rw_rgb(o, Q, f0 >> 16); fC = rw_rgb(o, Q, f0 >> 8); fD = rw_rgb(o, Q, f0);
            inv = rw_new(o, 1, 1 - fA.hi, 1 - fA.lo, "1.0-%s", fA.s);
            x = rw_mul(o, 1, fC, inv); y = rw_mul(o, 1, fB, fA);
            oc = rw_add(o, 1, fD, x); oc = rw_add(o, 1, oc, y);
            if (fA.lo >= 0 && fA.hi <= 1 && fD.lo == 0 && fD.hi == 0) {   /* a blend of the two */
                oc.lo = fB.lo < fC.lo ? fB.lo : fC.lo; oc.hi = fB.hi > fC.hi ? fB.hi : fC.hi;
            }
            oa = rw_alpha(o, Q, f1 >> 8);
        }
    }
    oa = rw_clamp(o, 0, oa, 0, 1);
    if (test && func >= 0x200 && func <= 0x206) {
        static const char *const fail[] = {"true", ">=", "!=", ">", "<=", "==", "<"};
        if (func == 0x200) rw_put(o, " discard;\n");
        else rw_put(o, " if(int(%s*255.0+0.5)%sint(atest.z&255u))discard;\n", oa.s, fail[func - 0x200]);
    }
    if (flags >> REWW_PS_ALPHA_ONLY & 1) rw_put(o, " o=vec4(0.0,0.0,0.0,%s);\n}\n", oa.s);
    else { oc = rw_clamp(o, 1, oc, 0, 1); rw_put(o, " o=vec4(vec3(%s),%s);\n}\n", oc.s, oa.s); }
    return o->bad ? 0 : o->len;
}
#endif
