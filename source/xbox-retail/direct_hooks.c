/* reWW: the direct renderer's title side (docs/DIRECT-RENDERER.md in reSOT/rePOP),
 * ported from rePOP's source/xbox-retail/target_hooks.c (Sands of Time retail).
 *
 * Warrior Within links the same Direct3D 8 build as SoT retail: 280 lifted D3D
 * routines are identical once addresses are normalised (devdata/tools/reww-align,
 * align_d3d.py / addr_map.py), with 3917 address pairs and no conflicting pair; the
 * D3D globals sit at SoT + 0x125910 (device 0x0037B648 -> 0x004A0F58). Every address
 * below was translated through that map, instruction addresses in comments by their
 * offset inside the matched routine. SoT 0x0036DF80/0x0036DFF0 have two identical
 * twins in WW (0x004936C0/0x00493730, taken in order). SoT 0x0036DE50/0x0036DEE0 have
 * no exact twin in WW (0x00493580/0x00493620 differ): those stay on the ring path.
 * Device offsets are unchanged (same D3D). RESOT_DIRECT_DRAW=0 turns the path off.
 * Original work: FulGerNet (reSOT), rePOP Switch port. */
#include <math.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif
#include "target.h"
#if defined(_MSC_VER)
#define RESOT_TLS __declspec(thread)
#else
#define RESOT_TLS __thread
#endif
#ifndef RESOT_REGS_PINNED
extern RESOT_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_esi;
#endif
extern RESOT_TLS uint32_t g_ebp;
extern ptrdiff_t g_xbox_mem_offset;
#ifdef RESOT_REGS_PINNED   /* reWW: the same value, kept in x26 (switch_prelude.h) */
#define g_xbox_mem_offset ((ptrdiff_t)g_pin_membase)
#endif
#define GMEM32(va) (*(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + (uint32_t)(va)))
#define GMEMF(va)  (*(volatile float *)((uintptr_t)g_xbox_mem_offset + (uint32_t)(va)))
#define D3D_DEVICE_GLOBAL  0x004A0F58u   /* = RESOT_D3D_DEVICE_GLOBAL */

/* -- Graphics calls without the pushbuffer (docs/DIRECT-RENDERER.md) --
 *
 * The demo's direct path (source/xbox-demo/target_hooks.c), carried over routine by
 * routine. Each retail routine was aligned with the demo's instruction by instruction
 * (research/xbox-retail/direct-align.json: same instruction shapes in all 76, operands
 * differing only by address); every address, device offset, global and table below is
 * the aligned operand of this XBE. Retail differences: device +4 in 0x770..0x96C, +0x10
 * from 0x970; globals 0x002A8000.. at 0x004A0AC0.. Exceptions checked by hand: 0x00493730
 * (the demo's 0x0029C2B0), Clear's jump tables at 0x004912E0, 0x004912EC and 0x00491308
 * (entries map onto the aligned code), DrawVertices (absent here). RESOT_DIRECT_DRAW=1.
 *
 * sub_0049B440 is D3D's DrawIndexedVertices(prim, count, indices), ret 0xC. It
 * flushes state with the device's base vertex index (0x0049B44E..0x0049B458), sets
 * device +8 bit 0x800, copies the list into the ring as ARRAY_ELEMENT packets, then
 * clears bits 0x1800 and, if 0x1000 was set, issues a fence (0x0049B66F..0x0049B68C).
 * What replaces the copy keeps all of that. Not taken: while recording (device +8
 * bit 2), where the words must land in the recorded buffer. */
#include "../../port/third_party/xboxrecomp/src/kernel/nv2a_direct.h"
extern void sub_0049B440_gen(void);
extern void sub_0049A820(void);
extern void sub_00495AC0(void);
extern void sub_00495740(void);
static void census(int kind, uint32_t units);
void sub_0049B440(void)
{
    uint32_t prim = GMEM32(g_esp + 4), count = GMEM32(g_esp + 8), indices = GMEM32(g_esp + 12);
    uint32_t dev = GMEM32(D3D_DEVICE_GLOBAL), token, flags, put;

    census(0, count);
    if (!nv2a_direct_mode_fast() || (GMEM32(dev + 8) & 4) ||
        !(token = nv2a_direct_prepare(prim, count, indices))) {
        sub_0049B440_gen();
        return;
    }
    g_ecx = dev;
    g_esp -= 4; GMEM32(g_esp) = GMEM32(dev + 0x1C);
    g_esp -= 4; GMEM32(g_esp) = 0x0049B45Du;
    sub_0049A820();
    GMEM32(dev + 8) |= 0x800u;
    g_esp -= 4; GMEM32(g_esp) = 2;
    g_esp -= 4; GMEM32(g_esp) = 0x0049B473u;
    sub_00495AC0();
    put = g_eax;
    GMEM32(put) = 0x00040000u | NV097_RESOT_DIRECT_RUN;
    GMEM32(put + 4) = token;
    GMEM32(dev) = put + 8;
    flags = GMEM32(dev + 8);
    GMEM32(dev + 8) = flags & 0xFFFFE7FFu;
    if (flags & 0x1000u) {
        g_esp -= 4; GMEM32(g_esp) = 1;
        g_esp -= 4; GMEM32(g_esp) = 0x0049B691u;
        sub_00495740();
    }
    g_esp += 16;                         /* ret 0xC */
}

/* RESOT_DRAW_CENSUS=1: who calls D3D's draw entries, every 5 s: sub_0049B440
 * DrawIndexedVertices(prim, count, indices), sub_0049B0F0 DrawVerticesUP(prim, count,
 * data, stride). This XBE has no DrawVertices: kind 1 stays empty. Diagnostic only. */
#define CENSUS_CALLERS 64
static struct { uint32_t ret; uint64_t calls, units, recording; } s_census[3][CENSUS_CALLERS];
static void census(int kind, uint32_t units)
{
    static int on = -1;
    static uint64_t last;
    uint32_t ret;
    if (on < 0) on = getenv("RESOT_DRAW_CENSUS") != NULL;
    if (!on) return;
    ret = GMEM32(g_esp);
    for (int i = 0; i < CENSUS_CALLERS; i++) {
        if (s_census[kind][i].ret == ret || !s_census[kind][i].ret) {
            s_census[kind][i].ret = ret;
            s_census[kind][i].calls++; s_census[kind][i].units += units;
            if (GMEM32(GMEM32(D3D_DEVICE_GLOBAL) + 8) & 4) s_census[kind][i].recording++;
            break;
        }
    }
    {
        uint64_t now = GetTickCount64();
        if (now - last < 5000) return;
        last = now;
        for (int k = 0; k < 3; k++)
            for (int i = 0; i < CENSUS_CALLERS && s_census[k][i].ret; i++)
                if (s_census[k][i].calls > 16)
                    fprintf(stderr, "[CENSUS] %s ret %08X: %llu calls, %llu units, %llu recording\n",
                        k == 0 ? "indexed" : k == 1 ? "arrays" : "up", s_census[k][i].ret,
                        (unsigned long long)s_census[k][i].calls, (unsigned long long)s_census[k][i].units,
                        (unsigned long long)s_census[k][i].recording);
    }
}

/* sub_0049B0F0 is DrawVerticesUP(prim, count, data, stride), ret 0x10. 0x0049A9C0
 * computes the walk: words per vertex at device +0xBC8, skip to the first at +0xBCC,
 * skip added to the stride at +0xBD0, count of (words, skip) pairs at +0xC54, pairs
 * from +0xBD4, whose last skip takes the stride sum (0x0049B161). Words are copied
 * here as the original copied them into INLINE_ARRAY packets (0x0049B1F6..0x0049B204);
 * flags and fence as 0x0049B132 and 0x0049B232..0x0049B24A. A refusal after the flush
 * runs the flush again in the original: it recomputes the same values. */
extern void sub_0049B0F0_gen(void);
extern void sub_0049A9C0(void);
void sub_0049B0F0(void)
{
    uint32_t prim = GMEM32(g_esp + 4), count = GMEM32(g_esp + 8), data = GMEM32(g_esp + 12);
    uint32_t stride = GMEM32(g_esp + 16), dev = GMEM32(D3D_DEVICE_GLOBAL);
    uint32_t pairs, skip, token, flags, put, from, *to;

    census(2, count);
    if (!nv2a_direct_mode_fast() || (GMEM32(dev + 8) & 4)) {
        sub_0049B0F0_gen();
        return;
    }
    g_ecx = dev;
    g_esp -= 4; GMEM32(g_esp) = 0x0049B109u;
    sub_0049A9C0();
    if (!(to = nv2a_direct_up_begin(prim, count * GMEM32(dev + 0xBC8), &token))) {
        sub_0049B0F0_gen();
        return;
    }
    pairs = GMEM32(dev + 0xC54);
    from = GMEM32(dev + 0xBCC) + data;
    skip = GMEM32(dev + 0xBD0) + stride;
    GMEM32(dev + 0xBD4 + pairs * 8 - 4) = skip;
    {   /* reT2T: ~23000 words a frame, one by one until now. The pairs are read once (they cannot change under us), vertices that
         * use every word of theirs go over in one piece, the others 16 bytes at a time. */
        const uint8_t *src = (const uint8_t *)(uintptr_t)g_xbox_mem_offset + from;
        uint32_t w0 = GMEM32(dev + 0xBD4), s0 = GMEM32(dev + 0xBD8);
        if (pairs == 1 && !s0) memcpy(to, src, (size_t)count * w0 * 4);
        else if (pairs <= 16) {
            uint32_t pw[16], ps[16];
            for (uint32_t p = 0; p < pairs; p++) { pw[p] = GMEM32(dev + 0xBD4 + p * 8); ps[p] = GMEM32(dev + 0xBD8 + p * 8); }
            for (uint32_t v = 0; v < count; v++)
                for (uint32_t p = 0; p < pairs; p++) {
                    uint32_t n = pw[p], w = 0;
                    for (; w + 4 <= n; w += 4) memcpy(to + w, src + w * 4, 16);
                    for (; w < n; w++) memcpy(to + w, src + w * 4, 4);
                    to += n; src += (int32_t)(n * 4 + ps[p]);
                }
        } else
        for (uint32_t v = 0; v < count; v++) {
            for (uint32_t p = 0; p < pairs; p++) {
                uint32_t words = GMEM32(dev + 0xBD4 + p * 8);
                for (uint32_t w = 0; w < words; w++, from += 4) *to++ = GMEM32(from);
                from += GMEM32(dev + 0xBD8 + p * 8);
            }
        }
    }
    GMEM32(dev + 8) |= 0x800u;
    g_esp -= 4; GMEM32(g_esp) = 2;
    g_esp -= 4; GMEM32(g_esp) = 0x0049B1A4u;
    sub_00495AC0();
    put = g_eax;
    GMEM32(put) = 0x00040000u | NV097_RESOT_DIRECT_UP;
    GMEM32(put + 4) = token;
    GMEM32(dev) = put + 8;
    flags = GMEM32(dev + 8);
    GMEM32(dev + 8) = flags & 0xFFFFE7FFu;
    if (flags & 0x1000u) {
        g_esp -= 4; GMEM32(g_esp) = 1;
        g_esp -= 4; GMEM32(g_esp) = 0x0049B24Fu;
        sub_00495740();
    }
    g_esp += 20;                         /* ret 0x10 */
}

/* sub_0049C3C0 is RunPushBuffer(buffer, fixup), ret 8. Where it thinks the buffer idle
 * (0x0049C451, from the GPU time) it writes a JUMP into the ring and patches the
 * buffer's closing JUMP to return after it (0x0049C320). Fences are published ahead
 * of the walk here (resot_ordered_fences), so a second run can repatch the same
 * buffer before the executor has read the first: the first run then returned past
 * its PUT into the ring's previous lap, consumed tokens and all, and floats were read
 * as commands (demo logs: JUMP at 0x8002B5B8, closing JUMP to 0x8002B7A0, PUT
 * 0x8002B698, then a black scene). Tokens make that likely by leaving the title far
 * less to write between runs. So with them on, what was written is consumed first.
 * Here KickOff (0x00495620) is asynchronous by default (RESOT_KICK_AHEAD=1):
 * xbox_Nv2aCaughtUp also waits for every issued kick to be scanned and for the
 * fences recorded with it to be published.
 *
 * That wait held the title for a quarter to a third of its samples (RESOT_PROFILE_MS,
 * 2026-11-02): it drained the executor at every call. So the buffer is no longer run
 * where it lies. Its fix-ups are applied as 0x0049C320 applies them, then its words
 * are copied behind one token, as D3D itself copies buffers flagged so (0x0049C630):
 * nothing in the ring points into the buffer, and it may be patched again at once.
 * The bookkeeping is the idle branch's: run stamp +0x14 from device +0x54
 * (0x0049C498), device +0x3C and the fence past 0x004A36F0 (0x0049C599..0x0049C5BE),
 * time stamps +8 (0x0049C612..0x0049C626). A buffer whose words are not plain method
 * packets (a JUMP, CALL or RETURN in it), or too long for a slot, takes the old way. */
extern void sub_0049C3C0_gen(void);
extern int xbox_Nv2aCaughtUp(void);
static uint32_t ring_room(uint32_t dev, uint32_t ret);
static int pushbuffer_is_methods(uint32_t from, uint32_t n)
{
    for (uint32_t at = 0; at < n; ) {
        uint32_t w = GMEM32(from + at * 4), count = (w >> 18) & 0x7FFu;
        if ((w & 0x00030003u) || ((w & 0xE0000000u) && (w & 0xE0000000u) != 0x40000000u) || at + 1 + count > n)
            return 0;
        at += 1 + count;
    }
    return 1;
}
void sub_0049C3C0(void)
{
    uint32_t dev = GMEM32(D3D_DEVICE_GLOBAL), buffer = GMEM32(g_esp + 4), fixup = GMEM32(g_esp + 8);
    uint32_t data, bytes, n, token = 0, put, *to = NULL;
    static unsigned copied, refused;
    static int in_place;                 /* a run in place may still be read from the buffer */

    if (!nv2a_direct_mode_fast() || (GMEM32(dev + 8) & 4)) {
        sub_0049C3C0_gen();
        return;
    }
    /* A buffer flagged in its first word D3D copies into the ring whole (0x0049C630):
     * ([buffer+0xC]-4)/4 words from [buffer+4], room reserved with 0x00495AC0, after the
     * state flush at 0x0049C3D2; no fix-up, stamp or fence. Retail Vulkan, heavy scene
     * (2026-11-02, [DRAWS]): about two thirds of all draws, as index packets. One token
     * instead, for a record the title compares word for word (nv2a_direct_pushbuffer):
     * its draws become direct draws with resident geometry. The lookup reads the buffer
     * only, so a refusal still takes the original from its start. */
    if ((int32_t)GMEM32(buffer) < 0) {
        n = (GMEM32(buffer + 0xC) - 4) >> 2;
        if (!(token = nv2a_direct_pushbuffer(GMEM32(buffer + 4), n))) {
            sub_0049C3C0_gen();
            return;
        }
        g_ecx = dev;
        g_esp -= 4; GMEM32(g_esp) = 0;
        g_esp -= 4; GMEM32(g_esp) = 0x0049C3D7u;
        sub_0049A820();
        put = ring_room(dev, 0x0049C63Fu);
        GMEM32(put) = 0x00040000u | NV097_RESOT_DIRECT_PUSHBUFFER;
        GMEM32(put + 4) = token;
        GMEM32(dev) = put + 8;
        g_esp += 12;                     /* ret 8 */
        return;
    }
    g_ecx = dev;
    g_esp -= 4; GMEM32(g_esp) = 0;
    g_esp -= 4; GMEM32(g_esp) = 0x0049C3D7u;
    sub_0049A820();
    if (in_place) {                      /* before any fix-up: as the old way */
        g_ecx = dev;
        g_esp -= 4; GMEM32(g_esp) = 0x0049C3C0u;
        sub_00495620();
        while (!xbox_Nv2aCaughtUp()) Sleep(0);
        in_place = 0;
    }
    data = GMEM32(buffer + 4);
    bytes = GMEM32(buffer + 0xC) - 4;
    n = bytes / 4;
    if (fixup) {
        uint32_t rec = GMEM32(fixup + 4) + GMEM32(fixup + 0xC), size;
        while ((size = GMEM32(rec)) != 0xFFFFFFFFu) {
            memcpy((uint8_t *)(uintptr_t)g_xbox_mem_offset + data + GMEM32(rec + 4),
                   (const uint8_t *)(uintptr_t)g_xbox_mem_offset + rec + 8, size);
            rec += 8 + size;
        }
    }
    if (!n || !pushbuffer_is_methods(data, n) || !(to = nv2a_direct_up_begin(0, n, &token))) {
        if (refused++ < 4)
            fprintf(stderr, "[DIRECT] RunPushBuffer %08X (%u words) run in place\n", buffer, n);
        g_ecx = dev;
        g_esp -= 4; GMEM32(g_esp) = 0x0049C3C0u;
        sub_00495620();
        while (!xbox_Nv2aCaughtUp()) Sleep(0);
        sub_0049C3C0_gen();
        in_place = 1;
        return;
    }
    if (!copied++)
        fprintf(stderr, "[DIRECT] RunPushBuffer: buffers copied behind a token\n");
    memcpy(to, (const uint8_t *)(uintptr_t)g_xbox_mem_offset + data, (size_t)n * 4);
    put = ring_room(dev, 0x0049C438u);
    GMEM32(put) = 0x00040000u | NV097_RESOT_DIRECT_PACKETS;
    GMEM32(put + 4) = token;
    GMEM32(dev) = put + 8;
    GMEM32(buffer + 0x14) = GMEM32(dev + 0x54);
    GMEM32(dev + 0x3C) += bytes;
    if (GMEM32(dev + 0x3C) > GMEM32(0x004A36F0u)) {
        g_esp -= 4; GMEM32(g_esp) = 0;
        g_esp -= 4; GMEM32(g_esp) = 0x0049C5BEu;
        sub_00495740();
    }
    GMEM32(buffer + 8) = GMEM32(dev + 0x2C);
    if (fixup) GMEM32(fixup + 8) = GMEM32(dev + 0x2C);
    g_esp += 12;                         /* ret 8 */
}

/* sub_004998C0 is the state flush's fog step (device), ret 4, called only from
 * 0x0049A7E3, so a token here sits exactly where its packets sat. It calls 0x004945D0,
 * then derives the fog from 0x004A0E30 enable, 0x004A0E34 mode, 0x004A0E38 start,
 * 0x004A0E3C end, 0x004A0E40 density (0x004998DC..0x0049999A). Methods 0x02A0 and 0x09C8
 * have no consumer in the runtime and are not carried. The final combiner it may
 * write (0x00499A02..0x00499A22, 0x00499A6E..0x00499A8C) is its own token. Recording
 * stays in the original. */
extern void sub_004998C0_gen(void);
extern void sub_004945D0(void);
extern void sub_00495AC0(void);
static double fog_float(uint32_t va) { uint32_t v = GMEM32(va); float f; memcpy(&f, &v, 4); return f; }
void sub_004998C0(void)
{
    uint32_t dev = GMEM32(g_esp + 4), enable, mode = 0x2601, token, put, *to, p0, p1;
    float f0 = 1.0f, f1 = 1.0f;

    if (!nv2a_direct_mode_fast() || (GMEM32(dev + 8) & 4)) {
        sub_004998C0_gen();
        return;
    }
    g_ecx = dev;
    g_esp -= 4; GMEM32(g_esp) = 0x004998CFu;
    sub_004945D0();
    enable = GMEM32(0x004A0E30u);
    if (enable) {
        uint32_t table = GMEM32(0x004A0E34u);
        double start = fog_float(0x004A0E38u), end = fog_float(0x004A0E3Cu), density = fog_float(0x004A0E40u);
        if (table == 3) {
            double one = fog_float(0x005865C4u);
            double k = start == end ? fog_float(0x0049FC48u) : one / (end - start);
            f0 = (float)(end * k + one);
            f1 = (float)-k;
        } else if (table) {
            f0 = 1.5f;                       /* 0x00499978 */
            f1 = (float)(density * fog_float(table == 1 ? 0x0054BD28u : 0x0054BD24u));
            mode = table == 1 ? 0x800u : 0x801u;
        }
    }
    if (!(to = nv2a_direct_up_begin(0, 4, &token))) {
        sub_004998C0_gen();
        return;
    }
    memcpy(&p0, &f0, 4); memcpy(&p1, &f1, 4);
    to[0] = enable ? 1u : 0u; to[1] = mode; to[2] = p0; to[3] = p1;
    g_esp -= 4; GMEM32(g_esp) = 5;
    g_esp -= 4; GMEM32(g_esp) = 0x004999AAu;
    sub_00495AC0();
    put = g_eax;
    GMEM32(put) = 0x00040000u | NV097_RESOT_DIRECT_FOG;
    GMEM32(put + 4) = token;
    put += 8;
    if (!GMEM32(dev + 0x784) || !GMEM32(dev + 0x788)) {
        uint32_t two_sided = GMEM32(0x004A0E5Cu) != 0;
        GMEM32(put) = 0x00040000u | NV097_RESOT_DIRECT_FINAL;
        GMEM32(put + 4) = enable ? 0x130C0300u + (two_sided ? 0x020000u : 0u) : 0xCu + (two_sided ? 2u : 0u);
        put += 8;
    }
    GMEM32(dev) = put;
    g_esp += 8;                          /* ret 4 */
}

/* sub_0048FAC0 is SetRenderTarget(colour, zeta), ret 8; a null colour keeps the current
 * one. Everything but its surface packets is called as the original calls it, in order
 * (0x0048FAE4..0x0048FB5B, 0x0048FC85, 0x0048FD07..0x0048FD25). The packets at
 * 0x0048FBA0..0x0048FC75 write pitch and both offsets twice with NOPs and waits, which
 * nothing in the runtime reads; so does 0x032C. The pitch's derivation is 0x0048FBA9..
 * 0x0048FC1B. FLIP_STALL (0x0048FCD5..0x0048FCF8) and 0x0290 stay in the ring. */
extern void sub_0048FAC0_gen(void);
extern void sub_00491460(void);
extern void sub_004915F0(void);
extern void sub_00497040(void);
extern void sub_0048F900(void);
extern void sub_00493060(void);
extern void sub_00496F20(void);
extern void sub_00493190(void);
extern void sub_00492830(void);
extern void sub_00495AB0(void);
static void surface_release(uint32_t dev, uint32_t surface, uint32_t ret)
{
    uint32_t owner = GMEM32(surface + 0x14) ? GMEM32(surface + 0x14) : surface;
    GMEM32(owner + 8) = GMEM32(dev + 0x2C);
    g_esp -= 4; GMEM32(g_esp) = surface;
    g_esp -= 4; GMEM32(g_esp) = ret;
    sub_004915F0();
}
void sub_0048FAC0(void)
{
    uint32_t colour = GMEM32(g_esp + 4), zeta = GMEM32(g_esp + 8), dev = GMEM32(D3D_DEVICE_GLOBAL);
    uint32_t token, put, pitch, flags, *to;

    if (!nv2a_direct_mode_fast() || (GMEM32(dev + 8) & 4) || !(to = nv2a_direct_up_begin(0, 4, &token))) {
        sub_0048FAC0_gen();
        return;
    }
    if (!colour) colour = GMEM32(dev + 0x1A04);
    g_esp -= 4; GMEM32(g_esp) = colour;
    g_esp -= 4; GMEM32(g_esp) = 0x0048FAE9u;
    sub_00491460();
    if (GMEM32(dev + 0x1A04)) surface_release(dev, GMEM32(dev + 0x1A04), 0x0048FB0Eu);
    {
        uint32_t old_zeta = GMEM32(dev + 0x1A08);
        GMEM32(dev + 0x1A04) = colour;
        if (old_zeta) surface_release(dev, old_zeta, 0x0048FB39u);
    }
    GMEM32(dev + 0x1A08) = zeta;
    if (zeta) {
        g_esp -= 4; GMEM32(g_esp) = zeta;
        g_esp -= 4; GMEM32(g_esp) = 0x0048FB4Du;
        sub_00491460();
        g_esp -= 4; GMEM32(g_esp) = dev + 0x948;
        g_esp -= 4; GMEM32(g_esp) = zeta;
        g_esp -= 4; GMEM32(g_esp) = 0x0048FB5Au;
        sub_00497040();
        g_esp -= 4; GMEM32(g_esp) = zeta;
        g_esp -= 4; GMEM32(g_esp) = 0x0048FB60u;
        sub_0048F900();
        GMEM32(dev + 0x94C) = g_eax;
    }
    if (GMEM32(colour + 0x10)) {
        pitch = ((GMEM32(colour + 0x10) >> 24) + 1) << 6;
    } else {
        uint32_t width = 1u << ((GMEM32(colour + 0xC) >> 20) & 0xF);
        uint32_t format = (GMEM32(colour + 0xC) >> 8) & 0xFF;
        if (format == 0xC) pitch = width * 2;
        else if (format == 0xE || format == 0xF) pitch = width * 4;
        else pitch = (((GMEM32(0x0049EAE0u + (format & ~3u)) >> ((format & 3) * 8)) & 0x3C) * width) >> 3;
    }
    to[0] = (GMEM32(dev + 0x94C) << 16) | (pitch & 0xFFFFu);
    to[1] = GMEM32(colour + 4);
    to[2] = zeta ? GMEM32(zeta + 4) : 0;
    to[3] = GMEM32(0x004A0EFCu) && GMEM32(dev + 0x1A08);
    put = GMEM32(dev);
    if (put >= GMEM32(dev + 4)) {
        g_esp -= 4; GMEM32(g_esp) = 0x0048FB72u;
        sub_00495AB0();
        put = g_eax;
    }
    GMEM32(put) = 0x00040000u | NV097_RESOT_DIRECT_SURFACE;
    GMEM32(put + 4) = token;
    put += 8;
    flags = GMEM32(dev + 8);
    if ((flags & 0x100u) && colour == GMEM32(dev + 0x1A14)) {
        GMEM32(dev + 8) = flags & 0xFFFFFEFFu;
        GMEM32(put) = 0x00040130u;
        GMEM32(put + 4) = 0;
        put += 8;
    }
    GMEM32(dev) = put;
    g_esp -= 4; GMEM32(g_esp) = zeta;
    g_esp -= 4; GMEM32(g_esp) = colour;
    g_esp -= 4; GMEM32(g_esp) = 0x0048FD0Cu;
    sub_00496F20();
    GMEM32(dev + 0x1A0C) = g_eax;
    g_ecx = dev; g_edx = 0x0049EA48u;
    g_esp -= 4; GMEM32(g_esp) = 0x0048FD1Eu;
    sub_00493190();
    g_esp -= 4; GMEM32(g_esp) = GMEM32(0x004A0F3Cu);
    g_esp -= 4; GMEM32(g_esp) = 0x0048FD2Au;
    sub_00492830();
    g_esp += 12;                         /* ret 8 */
}

/* sub_00496C60(resource, flags), ret 8: 0x1710 at 0x00496C7D has no consumer in the
 * runtime, so with the direct path it is not written. The rest is 0x00496C8F..0x00496CA8. */
extern void sub_00496C60_gen(void);
extern void sub_00495BB0(void);
void sub_00496C60(void)
{
    uint32_t resource = GMEM32(g_esp + 4), flags = GMEM32(g_esp + 8);

    if (!nv2a_direct_mode_fast() || (GMEM32(GMEM32(D3D_DEVICE_GLOBAL) + 8) & 4)) {
        sub_00496C60_gen();
        return;
    }
    if (!(flags & 0xA0u)) {
        g_esp -= 4; GMEM32(g_esp) = resource;
        g_esp -= 4; GMEM32(g_esp) = 0x00496C9Eu;
        sub_00495BB0();
    }
    g_eax = GMEM32(resource + 4) | 0x80000000u;
    g_esp += 12;                         /* ret 8 */
}

/* -- Render state setters (0x004925A0..0x00493930) --
 *
 * Each keeps its stores and calls. A method the runtime reads becomes a token in the
 * same place in the ring; one it does not read (no case in nv2a_pb_exec.c or
 * nv2a_hw_d3d11.inc, and listed unhandled in the logs) is no longer written. Recording
 * stays in the original: those words must land in the recorded buffer. */
#define DIRECT_OFF(dev) (!nv2a_direct_mode_fast() || (GMEM32((dev) + 8) & 4))
#define D3D_DEV GMEM32(D3D_DEVICE_GLOBAL)
/* reWW (console run 18: the constant and program uploads below 2.3% of the title thread): guest
 * words into a slot 16 bytes at a time. GMEM32 is volatile, so the loops copied word by word. */
static inline void slot_copy(uint32_t *to, uint32_t from, uint32_t n)
{
    const uint8_t *p = (const uint8_t *)((uintptr_t)g_xbox_mem_offset + from);
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4) memcpy(to + i, p + i * 4, 16);
    for (; i < n; i++) memcpy(to + i, p + i * 4, 4);
}
static uint32_t ring_room(uint32_t dev, uint32_t ret)
{
    uint32_t put = GMEM32(dev);
    if (put >= GMEM32(dev + 4)) {
        g_esp -= 4; GMEM32(g_esp) = ret;
        sub_00495AB0();
        put = g_eax;
    }
    return put;
}
/* reT2T: the vertices between Begin and End, collected here and sent as one slot (list_send) */
extern int resot_is_title_thread(void);
#define LIST_WORDS 160
static struct { uint32_t open, first, prim, n, words[LIST_WORDS]; } s_list;
static void list_send(uint32_t dev, uint32_t ret, uint32_t last);
static void direct_token(uint32_t dev, uint32_t ret, uint32_t method, uint32_t param)
{
    uint32_t put;
    if (__builtin_expect(s_list.open, 0)) list_send(dev, ret, 0); /* anything else between Begin and End keeps its place */
    put = ring_room(dev, ret);
    GMEM32(put) = 0x00040000u | method;
    GMEM32(put + 4) = param;
    GMEM32(dev) = put + 8;
}
/* Keeps a routine's ring words out of the ring: they go to a slot behind one token.
 * Room first, so that the routine does not kick what it is writing; a kick all the
 * same (seen from the count) means the words stay where they are, which is the old
 * path. Not for routines that can reach a fence: D3D patches those words in the ring
 * (0x004958B4). Nested captures belong to the outermost. */
extern long xbox_Nv2aKickTotal(void);
static int s_capture_depth;
static uint32_t s_capture_put;
static long s_capture_kicks;
static void capture_begin(uint32_t dev, uint32_t ret)
{
    uint32_t ecx = g_ecx, edx = g_edx;   /* some of these routines take them as arguments */
    if (s_capture_depth++) return;
    g_esp -= 4; GMEM32(g_esp) = 0x400;
    g_esp -= 4; GMEM32(g_esp) = ret;
    sub_00495AC0();
    s_capture_put = ring_room(dev, ret);
    GMEM32(dev) = s_capture_put;
    s_capture_kicks = xbox_Nv2aKickTotal();
    g_ecx = ecx; g_edx = edx;
}
static void capture_end(uint32_t dev, uint32_t ret)
{
    uint32_t end = GMEM32(dev), saved = g_eax, n, token, *to;
    if (--s_capture_depth) return;
    if (end <= s_capture_put || xbox_Nv2aKickTotal() != s_capture_kicks) return;
    n = (end - s_capture_put) / 4;
    if (n > 65536u) return;
    while (!(to = nv2a_direct_up_begin(0, n, &token))) Sleep(1);
    memcpy(to, (const void *)((uintptr_t)g_xbox_mem_offset + s_capture_put), (size_t)n * 4); /* reWW: was word by word (volatile) */
    GMEM32(s_capture_put) = 0x00040000u | NV097_RESOT_DIRECT_PACKETS;
    GMEM32(s_capture_put + 4) = token;
    GMEM32(dev) = s_capture_put + 8;
    g_eax = saved;
    (void)ret;
}
static uint32_t guest_byte(uint32_t va) { return (GMEM32(va & ~3u) >> ((va & 3) * 8)) & 0xFFu; }
extern void sub_004925A0_gen(void);
void sub_004925A0(void)                  /* 0x0320, 0x0324 */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_004925A0_gen(); return; }
    GMEM32(0x004A0F1Cu) = GMEM32(g_esp + 4);
    g_esp += 8;
}
extern void sub_004925E0_gen(void);
void sub_004925E0(void)                  /* 0x1E6C */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_004925E0_gen(); return; }
    GMEM32(0x004A0F30u) = GMEM32(g_esp + 4);
    g_esp += 8;
}
extern void sub_00492620_gen(void);
void sub_00492620(void)                  /* FOG_COLOR, R and B swapped as 0x00492638..0x00492658 */
{
    uint32_t dev = D3D_DEV, v = GMEM32(g_esp + 4);
    if (DIRECT_OFF(dev)) { sub_00492620_gen(); return; }
    direct_token(dev, 0x00492634u, NV097_RESOT_DIRECT_FOG_COLOR,
        ((v >> 16) & 0xFFu) | ((v & 0xFFu) << 16) | (v & 0xFF00FF00u));
    GMEM32(0x004A0EE8u) = v;
    g_esp += 8;
}
static void cull_state(uint32_t dev, uint32_t v, uint32_t ret)
{
    direct_token(dev, ret, NV097_RESOT_DIRECT_CULL,
        v ? ((0x404u + (v != GMEM32(0x004A0F08u))) << 16) | 1u : 0u);
    GMEM32(0x004A0F0Cu) = v;
}
extern void sub_00492670_gen(void);
void sub_00492670(void)                  /* CULL_FACE_ENABLE, CULL_FACE */
{
    uint32_t dev = D3D_DEV;
    if (DIRECT_OFF(dev)) { sub_00492670_gen(); return; }
    cull_state(dev, GMEM32(g_esp + 4), 0x00492683u);
    g_esp += 8;
}
extern void sub_004926E0_gen(void);
void sub_004926E0(void)                  /* FRONT_FACE, then 0x00492670 with the current cull */
{
    uint32_t dev = D3D_DEV, v = GMEM32(g_esp + 4);
    if (DIRECT_OFF(dev)) { sub_004926E0_gen(); return; }
    direct_token(dev, 0x004926F3u, NV097_RESOT_DIRECT_FRONT, v);
    GMEM32(0x004A0F08u) = v;
    cull_state(dev, GMEM32(0x004A0F0Cu), 0x00492683u);
    g_esp += 8;
}
extern void sub_00492720_gen(void);
void sub_00492720(void)                  /* 0x03A4 */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_00492720_gen(); return; }
    GMEM32(0x004A0AB8u) |= 0x200u;
    GMEM32(0x004A0EF8u) = GMEM32(g_esp + 4);
    g_esp += 8;
}
extern void sub_004927C0_gen(void);
void sub_004927C0(void)                  /* 0x0380; its value is derived only for the method */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_004927C0_gen(); return; }
    GMEM32(0x004A0F34u) = GMEM32(g_esp + 4);
    g_esp += 8;
}
extern void sub_00492830_gen(void);
void sub_00492830(void)                  /* 0x0110 and NOP 8 or 0x28, which only the logs read */
{
    uint32_t dev = D3D_DEV, v = GMEM32(g_esp + 4), want = 0;
    if (DIRECT_OFF(dev)) { sub_00492830_gen(); return; }
    if ((guest_byte(0x0049EAE0u + guest_byte(GMEM32(dev + 0x1A04) + 0xD)) & 0x3Cu) == 0x20u) want = v;
    if (want != (GMEM32(dev + 8) & 1u)) GMEM32(dev + 8) ^= 1u;
    GMEM32(0x004A0F3Cu) = v;
    g_esp += 8;
}
extern void sub_00492930_gen(void);
void sub_00492930(void)                  /* 0x17BC */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_00492930_gen(); return; }
    GMEM32(0x004A0F18u) = GMEM32(g_esp + 4);
    g_esp += 8;
}
extern void sub_00492990_gen(void);
void sub_00492990(void)                  /* 0x038C */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_00492990_gen(); return; }
    GMEM32(0x004A0EECu) = GMEM32(g_esp + 4);
    g_esp += 8;
}
extern void sub_004929E0_gen(void);
void sub_004929E0(void)                  /* 0x038C */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_004929E0_gen(); return; }
    GMEM32(0x004A0EF0u) = GMEM32(g_esp + 4);
    g_esp += 8;
}
extern void sub_00492A40_gen(void);
void sub_00492A40(void)                  /* 0x17C4, 0x038C */
{
    uint32_t v = GMEM32(g_esp + 4);
    if (DIRECT_OFF(D3D_DEV)) { sub_00492A40_gen(); return; }
    if (v) GMEM32(0x004A0AB8u) |= 0x9000u;
    GMEM32(0x004A0EF4u) = v;
    g_esp += 8;
}
extern void sub_00492AC0_gen(void);
void sub_00492AC0(void)                  /* 0x0328 */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_00492AC0_gen(); return; }
    GMEM32(0x004A0AB8u) |= 0x200u;
    GMEM32(0x004A0EE4u) = GMEM32(g_esp + 4);
    g_esp += 8;
}
extern void sub_004934F0_gen(void);
extern void sub_00492460(void);
extern void sub_00492E70(void);
void sub_004934F0(void)                  /* DEPTH_TEST_ENABLE; 0x1D78 unread. Tail as 0x0049353C.. */
{
    uint32_t dev = D3D_DEV, v = GMEM32(g_esp + 4), old;
    if (DIRECT_OFF(dev)) { sub_004934F0_gen(); return; }
    direct_token(dev, 0x00493503u, NV097_RESOT_DIRECT_DEPTH_TEST, v && GMEM32(dev + 0x1A08));
    old = GMEM32(0x004A0EFCu);
    GMEM32(0x004A0EFCu) = v;
    if (old == 2 || v == 2) {
        g_esp -= 4; GMEM32(g_esp) = 0x00493556u;
        sub_00492460();
        g_ecx = dev;
        g_esp -= 4; GMEM32(g_esp) = 0x0049355Du;
        sub_004945D0();
        capture_begin(dev, 0x00493569u);
        g_edx = GMEM32(dev); g_ecx = dev;
        g_esp -= 4; GMEM32(g_esp) = 0x00493579u;
        sub_00492E70();
        GMEM32(dev) = g_eax;
        capture_end(dev, 0x00493579u);
    }
    g_esp += 8;
}
/* reWW: SoT's 0x0036DE50 and 0x0036DEE0 have no exact twin in WW (0x00493580 and
 * 0x00493620 differ); they are left to the ring path. */
extern void sub_004936C0_gen(void);
void sub_004936C0(void)                  /* 0x1D84 */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_004936C0_gen(); return; }
    GMEM32(0x004A0F44u) = GMEM32(g_esp + 4);
    g_esp += 8;
}
extern void sub_00493730_gen(void);
void sub_00493730(void)                  /* 0x1D84 */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_00493730_gen(); return; }
    GMEM32(0x004A0F48u) = GMEM32(g_esp + 4);
    g_esp += 8;
}
extern void sub_00493860_gen(void);
void sub_00493860(void)                  /* 0x1D7C unread; the calls as 0x00493873, 0x004938C6 */
{
    uint32_t dev = D3D_DEV;
    if (DIRECT_OFF(dev)) { sub_00493860_gen(); return; }
    GMEM32(0x004A0F20u) = GMEM32(g_esp + 4);
    g_ecx = dev;
    g_esp -= 4; GMEM32(g_esp) = 0x00493878u;
    sub_004945D0();
    capture_begin(dev, 0x004938C2u);
    g_edx = GMEM32(dev); g_ecx = dev;
    g_esp -= 4; GMEM32(g_esp) = 0x004938CBu;
    sub_00492E70();
    GMEM32(dev) = g_eax;
    capture_end(dev, 0x004938CBu);
    g_esp += 8;
}
extern void sub_004938E0_gen(void);
void sub_004938E0(void)                  /* 0x1D7C */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_004938E0_gen(); return; }
    GMEM32(0x004A0F24u) = GMEM32(g_esp + 4);
    g_esp += 8;
}
extern void sub_00493930_gen(void);
void sub_00493930(void)                  /* 0x1D7C */
{
    if (DIRECT_OFF(D3D_DEV)) { sub_00493930_gen(); return; }
    GMEM32(0x004A0F38u) = GMEM32(g_esp + 4);
    g_esp += 8;
}

/* -- State flush steps whose methods nothing reads (called from 0x0049A7A0) --
 *
 * Fixed-function state: the runtime has no case for these methods, and each routine
 * only writes the ring. Fog is 0x004998C0 above; the texture, combiner and vertex
 * array steps have consumers and are separate. */
extern void sub_004991E0_gen(void);
void sub_004991E0(void)                  /* 0x0318, 0x043C, 0x0A30 */
{
    if (DIRECT_OFF(GMEM32(g_esp + 4))) { sub_004991E0_gen(); return; }
    g_esp += 8;
}
extern void sub_00499AA0_gen(void);
void sub_00499AA0(void)                  /* 0x0420 and the texture matrices */
{
    if (DIRECT_OFF(GMEM32(g_esp + 4))) { sub_00499AA0_gen(); return; }
    g_esp += 8;
}
extern void sub_0049A5A0_gen(void);
void sub_0049A5A0(void)                  /* 0x0480, 0x0580, 0x0680 */
{
    if (DIRECT_OFF(GMEM32(g_esp + 4))) { sub_0049A5A0_gen(); return; }
    g_esp += 12;
}
/* sub_0049A250(device, flags), lighting: 0x0294, 0x0298, 0x0314, 0x03B8, 0x03BC and the
 * lights through 0x0049A110, 0x00499F50, 0x00499E60. Its one store is the result of
 * 0x00499140 at device +0x7D0 (0x0049A2FD), under the tests 0x0049A26C..0x0049A2B3. */
extern void sub_0049A250_gen(void);
extern void sub_00499140(void);
void sub_0049A250(void)
{
    uint32_t dev = GMEM32(g_esp + 4), flags = GMEM32(g_esp + 8);
    if (DIRECT_OFF(dev)) { sub_0049A250_gen(); return; }
    if ((flags & 0x1000u) && !(GMEM32(GMEM32(dev + 0x794) + 4) & 0x12u) && GMEM32(0x004A0E58u) &&
        (GMEM32(dev + 0x1928) & 0xFFFFFFEFu) != 1u) {
        g_esp -= 4; GMEM32(g_esp) = 0x0049A2FDu;
        sub_00499140();
        GMEM32(dev + 0x7D0) = g_eax;
    }
    g_esp += 12;
}

/* -- Vertex arrays and texture stages --
 *
 * A slot request cannot fail for want of slots (nv2a_direct.inc); these routines have
 * already changed device state by the time they need one, so they wait instead. */
static uint32_t *direct_slot(uint32_t words, uint32_t *token)
{
    uint32_t *to;
    while (!(to = nv2a_direct_up_begin(0, words, token))) Sleep(1);
    return to;
}
extern void sub_0049A7A0(void);
/* sub_0049A820(base index), ecx device, ret 4: 0x0049A854..0x0049A9A5. Formats come from the
 * vertex shader's attribute table, offsets from each attribute's stream at the table
 * 0x004A3400 (stride, offset, buffer). A base index of 0 only skips the multiply. */
extern void sub_0049A820_gen(void);
void sub_0049A820(void)
{
    uint32_t dev = g_ecx, base = GMEM32(g_esp + 4), dirty, shader, map, *to, token;

    if (DIRECT_OFF(dev)) { sub_0049A820_gen(); return; }
    dirty = GMEM32(0x004A0AB8u);
    GMEM32(0x004A0AB8u) = dirty & 0xFFFFFFAFu;
    if (dirty & 0x3FFFFF8Fu) {
        g_esp -= 4; GMEM32(g_esp) = 0x0049A848u;
        sub_0049A7A0();
    }
    if ((dirty & 0x40000000u) || (!(dirty & 0x40u) && GMEM32(dev + 0x20) == base)) {
        g_esp += 8;
        return;
    }
    GMEM32(dev + 0x20) = base;
    shader = GMEM32(dev + 0x794);
    map = 0x0058CF18u + (GMEM32(shader + 4) & 0x10u);
    to = direct_slot(34, &token);
    to[0] = (dirty & 0x10u) != 0;
    to[17] = 0;
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t attr = shader + guest_byte(map + i) * 16, stream = 0x004A3400u + GMEM32(attr + 0x14) * 12;
        uint32_t format = GMEM32(attr + 0x1C), buffer = GMEM32(stream + 8);
        to[1 + i] = (GMEM32(stream) << 8) + format;
        if (format != 2 && buffer) {
            to[17] |= 1u << i;
            to[18 + i] = GMEM32(stream) * base + GMEM32(buffer + 4) + GMEM32(attr + 0x18) + GMEM32(stream + 4);
        }
    }
    direct_token(dev, 0x0049A88Fu, NV097_RESOT_DIRECT_VERTEX_STATE, token);
    g_esp += 8;                          /* ret 4 */
}
/* sub_0049A9C0, ecx device, ret: the formats for inline vertices, and the walk through
 * them that DrawVerticesUP copies by (0x0049A9E4..0x0049AAF2). */
extern void sub_0049A9C0_gen(void);
void sub_0049A9C0(void)
{
    uint32_t dev = g_ecx, dirty = GMEM32(0x004A0AB8u), shader, map, *to, token;
    uint32_t pairs = 0, words = 0, end = 0, first = 0;

    if (DIRECT_OFF(dev)) { sub_0049A9C0_gen(); return; }
    if (dirty & 0x3FFFFF8Fu) {
        g_esp -= 4; GMEM32(g_esp) = 0x0049A9D7u;
        sub_0049A7A0();
        dirty = GMEM32(0x004A0AB8u);
    }
    if (!(dirty & 0x20u)) {
        g_esp += 4;
        return;
    }
    GMEM32(0x004A0AB8u) = (dirty & 0xFFFFFFDFu) | 0x50u;
    shader = GMEM32(dev + 0x794);
    map = 0x0058CF18u + (GMEM32(shader + 4) & 0x10u);
    to = direct_slot(34, &token);
    to[0] = 1;
    to[17] = 0;
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t attr = shader + guest_byte(map + i) * 16, format = GMEM32(attr + 0x1C);
        to[1 + i] = format;
        if (format != 2) {
            uint32_t at = GMEM32(attr + 0x18);
            uint32_t n = (guest_byte(0x0049ED24u + ((format >> 4) & 0xF)) * guest_byte(0x0049ED1Cu + (format & 0xF)) + 3) >> 2;
            if (!pairs) {
                first = at;
                GMEM32(dev + 0xBD4) = n;
                pairs = 1;
            } else if (at == end) {
                GMEM32(dev + 0xBCC + pairs * 8) += n;
            } else {
                GMEM32(dev + 0xBD0 + pairs * 8) = at - end;
                GMEM32(dev + 0xBD4 + pairs * 8) = n;
                pairs++;
            }
            words += n;
            end = at + n * 4;
        }
    }
    GMEM32(dev + 0xBC8) = words;
    GMEM32(dev + 0xC54) = pairs;
    GMEM32(dev + 0xBCC) = first;
    GMEM32(dev + 0xBD0) = first - end;
    direct_token(dev, 0x0049AA20u, NV097_RESOT_DIRECT_VERTEX_STATE, token);
    g_esp += 4;                          /* ret */
}
/* sub_00494830(declaration, streams, table), ret 0xC: a null declaration has no ring
 * words and stays as it is. Otherwise 0x004948AC..0x004949D4. */
extern void sub_00494830_gen(void);
extern void sub_00491380(void);
void sub_00494830(void)
{
    uint32_t decl = GMEM32(g_esp + 4), count = GMEM32(g_esp + 8), table = GMEM32(g_esp + 12);
    uint32_t dev = D3D_DEV, held, *to, token;

    if (!decl || DIRECT_OFF(dev)) { sub_00494830_gen(); return; }
    for (uint32_t i = 0; i < 5; i++)     /* the 16 attributes read below (console run 18: cold) */
        __builtin_prefetch((const uint8_t *)((uintptr_t)g_xbox_mem_offset + decl + 0x13 + i * 64));
    for (uint32_t i = 0; i < count; i++) GMEM32(GMEM32(table + i * 12)) += 0x080000u;
    held = 0;
    while (held < GMEM32(dev + 0xB04)) {
        uint32_t buffer = GMEM32(dev + 0xB08 + held * 12), refs;
        GMEM32(buffer + 8) = GMEM32(dev + 0x2C);
        refs = GMEM32(buffer) + 0xFFF80000u;
        GMEM32(buffer) = refs;
        if (!(refs & 0x0078FFFFu)) {
            g_esp -= 4; GMEM32(g_esp) = buffer;
            g_esp -= 4; GMEM32(g_esp) = 0x00494906u;
            sub_00491380();
        }
        held++;
    }
    GMEM32(0x004A0AB8u) = (GMEM32(0x004A0AB8u) & 0xFFFFFF8Fu) | 0x40000000u;
    GMEM32(dev + 0xB00) = decl;
    GMEM32(dev + 0xB04) = count;
    for (uint32_t i = 0; i < count * 3; i++) GMEM32(dev + 0xB08 + i * 4) = GMEM32(table + i * 4);
    to = direct_slot(34, &token);
    to[0] = 1;
    to[17] = 0xFFFFu;
    {   /* reWW: each stream's data address and stride once, not once per attribute */
        uint32_t data[16], stride[16], known = 0;
        for (uint32_t i = 0; i < 16; i++) {
            const uint8_t *at = (const uint8_t *)((uintptr_t)g_xbox_mem_offset + decl + 0x13 + i * 16);
            uint32_t a[3], n, k;
            memcpy(a, at, 12);
            n = a[0];
            k = n & 15u;
            if (!(known >> k & 1u) || n > 15u) {
                uint32_t stream = table + n * 12;
                uint32_t d = GMEM32(GMEM32(stream) + 4) + GMEM32(stream + 8), w = GMEM32(stream + 4) << 8;
                to[18 + i] = a[1] + d;
                to[1 + i] = w + a[2];
                if (n > 15u) continue;
                data[k] = d; stride[k] = w; known |= 1u << k;
                continue;
            }
            to[18 + i] = a[1] + data[k];
            to[1 + i] = stride[k] + a[2];
        }
    }
    direct_token(dev, 0x00494969u, NV097_RESOT_DIRECT_VERTEX_STATE, token);
    g_esp += 16;                         /* ret 0xC */
}
/* sub_004996D0(device, stages), ret 8: for each set bit, a stage's address, control0 and
 * filter from its render-state block at 0x004A0AC4 + 0x80 per stage, and the copy at
 * device +0x774 (0x0049970B..0x00499878). */
extern void sub_004996D0_gen(void);
extern void sub_00496D40(void);
void sub_004996D0(void)
{
    uint32_t dev = GMEM32(g_esp + 4), stages = GMEM32(g_esp + 8);

    if (DIRECT_OFF(dev)) { sub_004996D0_gen(); return; }
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t s = 0x004A0AC4u + i * 0x80, copy = dev + 0x774 + i * 4;
        uint32_t address, control, filter, mag, min, extra = 0x2000, bias, token, *to;
        float lod;
        if (!(stages >> i & 1)) continue;
        address = (((GMEM32(s + 4) << 8) | GMEM32(s)) << 8) |
            GMEM32(0x004A0E48u + (GMEM32(s + 0x6C) & 0xFFFFu) * 4) | GMEM32(s - 4);
        control = (GMEM32(s + 0x18) << 26) | GMEM32(s + 0x28) | GMEM32(s + 0x20) | 0x03FFC0u;
        if (GMEM32(copy + 0x814)) control |= 0x40000000u;
        mag = GMEM32(s + 0xC);
        min = GMEM32(s + 8);
        if (mag >= 3 || min >= 3) {
            if (mag <= 3 && min <= 3) {
                uint32_t aniso = GMEM32(s + 0x1C);
                if (!aniso) mag = min = 1;
                else { control |= (aniso - 1) << 4; mag = min = 2; }
            } else {
                if (mag == 5 || min == 5) extra = 0x4000;
                extra |= 0x070000u;
                mag = 2; min = 4;
            }
        }
        GMEM32(copy) = control | 0x40000000u;
        lod = (float)(((double)fog_float(s + 0x14) + fog_float(dev + 0x968)) * fog_float(0x00586660u) + fog_float(0x00586658u));
        memcpy(&bias, &lod, 4);
        g_esp -= 4; GMEM32(g_esp) = bias;
        g_esp -= 4; GMEM32(g_esp) = 0x004997F6u;
        sub_00496D40();
        bias = g_eax;
        if ((int32_t)bias < -4096) bias = 0xFFFFF000u;
        else if ((int32_t)bias > 0xFFF) bias = 0xFFFu;
        filter = (bias & 0x1FFFu) | GMEM32(0x0049ECF8u + (GMEM32(s + 0x10) + mag * 3) * 4) | (min << 24) |
            (GMEM32(s + 0x2C) >= 0x19 ? 0xC0000000u : GMEM32(s + 0x24)) | extra;
        to = direct_slot(4, &token);
        to[0] = i; to[1] = address; to[2] = control; to[3] = filter;
        direct_token(dev, 0x00499855u, NV097_RESOT_DIRECT_TEXTURE, token);
    }
    g_esp += 12;                         /* ret 8 */
}

/* -- Routines captured, not rewritten (capture_begin) --
 *
 * Checked: none of these reaches a fence, a kick or an indirect call through direct
 * calls. They still build NV2A methods; the executor decodes them from the slot. */

/* -- Combiner programs, immediate mode, scissor, clear -- */
static uint32_t round_guest(double v)
{
    float f = (float)v;
    uint32_t bits;
    memcpy(&bits, &f, 4);
    g_esp -= 4; GMEM32(g_esp) = bits;
    g_esp -= 4; GMEM32(g_esp) = 0x00496D40u;
    sub_00496D40();
    return g_eax;
}
/* 0x00492E00, bump-environment words: from the texture stage blocks, or the program's
 * shadow blocks when a combiner program is set. */
static void bump_state(uint32_t dev, uint32_t ret)
{
    uint32_t token, *to = direct_slot(18, &token), from = 0x004A0B18u + (GMEM32(dev + 0x784) ? 0x80u : 0u);
    for (uint32_t s = 0; s < 3; s++, from += 0x80)
        for (uint32_t i = 0; i < 6; i++)
            to[s * 6 + i] = GMEM32(from + i * 4);
    direct_token(dev, ret, NV097_RESOT_DIRECT_BUMP, token);
}
/* reWW diag (mast lantern): the two lifted writers of the current-material colour
 * 0x005AAB44 call this (local gen edit, backups devdata/backups/halow). Logs the
 * value when it has the lantern's purple pattern (memory order FF FF gg rr) plus
 * the first value of each site; HALOF compares the colour it draws with the last
 * value written here. RESOT_HALO_LOG=1. */
static uint32_t s_halo_last_v, s_halo_last_src; static int s_halo_last_site;
extern uint32_t reww_halo_watch;
void reww_halo_w(int site, uint32_t v, uint32_t src)
{
    static int on = -1; static unsigned lines, first;
    if (__builtin_expect(on < 0, 0)) { const char *e = getenv("RESOT_HALO_LOG"); on = e && *e == '1'; }
    if (!on) return;
    s_halo_last_v = v; s_halo_last_src = src; s_halo_last_site = site;
    int purple = (v >> 16) == 0xFFFFu && (v & 0xFFu) > 2u && (v & 0xFFu) < 0xFDu;
    static int seen_site[128]; static unsigned nsite; unsigned j;
    (void)first;
    for (j = 0; j < nsite && seen_site[j] != site; j++) {}
    if (j == nsite && nsite < 128) { seen_site[nsite++] = site; purple = 1; }  /* first value of every site */
    if (purple && lines < 400) {
        uint32_t r = GMEM32(g_esp), k;
        lines++;
        fprintf(stderr, "[HALOW] site %d value %08X from %08X esp-ret %08X ebx %08X edi %08X src-block:", site, v, src, r, g_ebx, g_edi);
        if (site == 26564) {   /* sub_000C71A0: (ctx+4 | MEM32(0x5AAB54)) ^ ctx+0x5E3E4 */
            uint32_t ctx = GMEM32(GMEM32(0x0091F1B8u) + 0x960u);
            if (0 && reww_halo_watch != ctx + 4u && (v >> 16) == 0xFFFFu && (v & 0xFFu) > 2u && (v & 0xFFu) < 0xFDu) {
                reww_halo_watch = ctx + 4u;   /* halost4: catch whoever writes the context colour */
                fprintf(stderr, "[HALOW] watching ctx+4 = %08X\n", ctx + 4u);
            }
            fprintf(stderr, " ctx %08X c4 %08X mask %08X x5E3E4 %08X around:", ctx, GMEM32(ctx + 4u),
                    GMEM32(0x005AAB54u), GMEM32(ctx + 0x5E3E4u));
            for (k = 0; k < 8; k++) fprintf(stderr, " %08X", GMEM32(ctx + 0x5E3D4u + 4u * k));
        } else if (src - 0x2124u - 0x1000u < 0x03FFF000u && site == 2)
            for (k = 0; k < 12; k++) fprintf(stderr, " %08X", GMEM32(src - 0x2124u + 0x2100u + 4u * k));
        else if (src - 0x1000u < 0x03FFF000u)
            for (k = 0; k < 12; k++) fprintf(stderr, " %08X", GMEM32(src - 4u + 4u * k));
        fprintf(stderr, "\n");
    }
}

/* reWW diag (mast lantern), step 2: the material whose colour word (+8) changes
 * between frames (the lantern flicker) is watched; every lifted 32-bit store to
 * "reg" or "reg + 8" (local gen edit, backups devdata/backups/halow-all) checks the
 * address and reports its file:line. RESOT_HALO_LOG=1. */
uint32_t reww_halo_watch = 1u;   /* 1: no lifted store is to Xbox VA 1 */
void reww_halo_mat(uint32_t m, uint32_t v)
{
    static int on = -1; static unsigned lines; static uint32_t tm[256], tv[256]; static unsigned nt;
    if (__builtin_expect(on < 0, 0)) { const char *e = getenv("RESOT_HALO_LOG"); on = e && *e == '1'; }
    if (!on) return;
    unsigned j;
    for (j = 0; j < nt && tm[j] != m; j++) {}
    if (j == nt) { if (nt < 256) { tm[nt] = m; tv[nt] = v; nt++; } return; }
    if (tv[j] == v) return;
    if (lines < 120) {
        lines++;
        fprintf(stderr, "[HALOMAT] material %08X colour %08X (was %08X)%s\n", m, v, tv[j],
                reww_halo_watch == 1u ? " -> watching +8" : "");
    }
    tv[j] = v;
    /* halost7: watch the material whose colour flickers in the purple pattern (00FFggrr) */
    if (((v >> 16) & 0xFFu) == 0xFFu && (v & 0xFFu) > 2u && (v & 0xFFu) < 0xFDu && reww_halo_watch != m + 8u) {
        reww_halo_watch = m + 8u;
        fprintf(stderr, "[HALOMAT] watching material %08X +8\n", m);
    }
}
/* halost8: sub_0008D1B0 (light flicker) packs a channel < 0 -> FF smear (purple). Log inputs. */
void reww_halo_neg(uint32_t lt, uint32_t obj, uint32_t I, uint32_t F, uint32_t ret, uint32_t r, uint32_t g, uint32_t b)
{
    static int on = -1; static unsigned lines, calls;
    if (__builtin_expect(on < 0, 0)) { const char *e = getenv("RESOT_HALO_LOG"); on = e && *e == '1'; }
    if (!on) return;
    calls++;
    int neg = ((int32_t)r < 0) || ((int32_t)g < 0) || ((int32_t)b < 0);
    if ((neg && lines < 200) || calls <= 8 || (calls % 2000) == 0) {
        lines++;
        fprintf(stderr, "[HALONEG] n%u ret %08X light %08X base %08X obj %08X I %08X F %08X min %08X max %08X k1 %08X k2 %08X out %d %d %d%s\n",
                calls, ret, lt, GMEM32(lt + 8u), obj, I, F, GMEM32(obj + 0x18u), GMEM32(obj + 0x1Cu),
                GMEM32(0x00586744u), GMEM32(0x0058662Cu), (int32_t)r, (int32_t)g, (int32_t)b, neg ? " NEG" : "");
    }
}
/* reWW lantern fix (2026-12-16): sub_0008D1B0 (light flicker) multiplies each base colour
 * channel by a factor F, the caller's 1st stack argument. Caller 000CC63D passes MEM32(esi+0x34),
 * which in this port is sometimes uninitialised memory (seen F7040004 = -2.6e33, 011FF150 = a stack
 * address); the channels then go negative (0x80000000) and smear FF into the packed colour = the
 * purple/rainbow mast-lantern halo. The other two callers pass 0.0. A factor that is not a sane
 * float (NaN, inf, negative, > 1e4) is treated as 0. RESOT_LANTERN_FIX=0 turns this off. */
float reww_flicker_f(float f)
{
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) { const char *e = getenv("RESOT_LANTERN_FIX"); on = !(e && *e == '0'); }
    if (on && !(f >= 0.0f && f <= 1.0e4f)) return 0.0f;
    return f;
}
void reww_halo_st(const char *f, int l, uint32_t v)
{
    static unsigned lines; static int seen_l[64]; static const char *seen_f[64]; static unsigned ns;
    unsigned j;
    for (j = 0; j < ns && !(seen_l[j] == l && seen_f[j] == f); j++) {}
    if (j == ns && ns < 64) { seen_l[ns] = l; seen_f[ns] = f; ns++; }
    else if (lines >= 40) return;
    lines++;
    const char *b = strrchr(f, '/');
    fprintf(stderr, "[HALOST] %s:%d stored %08X at %08X (ret %08X)\n", b ? b + 1 : f, l, v, reww_halo_watch, GMEM32(g_esp));
}

/* sub_00492760(factor), ret 4: both factors of all stages, when no program is set. */
extern void sub_00492760_gen(void);
void sub_00492760(void)
{
    uint32_t dev = D3D_DEV, v = GMEM32(g_esp + 4);
    {   /* reWW diag (the mast lantern's halo: c0 = TEXTUREFACTOR with a random red and
         * green and blue/alpha 0xFF every frame). RESOT_HALO_LOG=1 logs the call site,
         * its caller's return address and the value; 300 lines at most. */
        static int on = -1; static unsigned lines;
        if (__builtin_expect(on < 0, 0)) { const char *e = getenv("RESOT_HALO_LOG"); on = e && *e == '1'; }
        static uint64_t seen[512]; static unsigned nseen;
        /* ebp is only a frame pointer in some callers: read through it only inside
         * Xbox RAM (retail 64 MB; a stray ebp faulted the first run, halof4). */
#define HALOF_RD(a) ((uint32_t)(a) - 0x1000u < 0x03FFF000u ? GMEM32(a) : 0xDEADDEADu)
        if (on) {
            uint32_t r1 = HALOF_RD(g_ebp + 4u), fp1 = HALOF_RD(g_ebp), r2 = HALOF_RD(fp1 + 4u);
            uint64_t key = ((uint64_t)r1 << 32) | GMEM32(g_esp);
            int purple = (v >> 24) == 0xFFu && (v & 0xFFu) == 0xFFu && ((v >> 16) & 0xFFu) > 2u && ((v >> 16) & 0xFFu) < 0xFDu;
            unsigned j;
            for (j = 0; j < nseen && seen[j] != key; j++) {}
            if (j == nseen && nseen < 512) { seen[nseen++] = key; purple = 1; }  /* first value of every call path */
            if (lines < 300 && purple) {
                lines++;
                fprintf(stderr, "[HALOF] ret %08X caller-ret %08X caller2-ret %08X factor %08X\n", GMEM32(g_esp),
                        r1, r2, v);
            }
            /* the material at the 0x000C79C7 call site (esi; factor = its +4 colour, R/B
             * swapped): 24 words and the words its first two pointers point at, 60 dumps */
            if (GMEM32(g_esp) == 0x000C79C7u && lines < 300 && purple)
                fprintf(stderr, "[HALOF2] mat colour %08X; last writer site %d value %08X from %08X\n",
                        GMEM32(0x005AAB44u), s_halo_last_site, s_halo_last_v, s_halo_last_src);
            static unsigned dumps;
            if (GMEM32(g_esp) == 0x000C79C7u && dumps < 60 && (v & 0xFFu) == 0xFFu && (v >> 24) == 0xFFu &&
                ((v >> 16) & 0xFFu) > 2u && ((v >> 16) & 0xFFu) < 0xFDu && g_esi - 0x1000u < 0x03FFF000u) {
                uint32_t m = g_esi, k;
                dumps++;
                fprintf(stderr, "[HALOM] esi %08X ebx %08X edi %08X ebp %08X factor %08X:", m, g_ebx, g_edi, g_ebp, v);
                for (k = 0; k < 24; k++) fprintf(stderr, " %08X", GMEM32(m + 4u * k));
                for (k = 0; k < 2; k++) {
                    uint32_t q = GMEM32(m + 4u * k * 2u), w;
                    if (q - 0x1000u >= 0x03FFF000u) continue;
                    fprintf(stderr, " | [%08X]:", q);
                    for (w = 0; w < 8; w++) fprintf(stderr, " %08X", GMEM32(q + 4u * w));
                }
                fprintf(stderr, "\n");
            }
        }
#undef HALOF_RD
    }
    if (DIRECT_OFF(dev)) { sub_00492760_gen(); return; }
    if (!GMEM32(dev + 0x784))
        direct_token(dev, 0x0049277Du, NV097_RESOT_DIRECT_FACTOR, v);
    GMEM32(0x004A0F10u) = v;
    g_esp += 8;
}
/* sub_0049AB90(program), ret 4, SetPixelShader: stores as the original; 0x1E74 and 0x1E78
 * have no consumer. */
extern void sub_0049AB90_gen(void);
void sub_0049AB90(void)
{
    uint32_t dev = D3D_DEV, program = GMEM32(g_esp + 4), old, object, combined, token, *to;

    if (DIRECT_OFF(dev)) { sub_0049AB90_gen(); return; }
    old = GMEM32(dev + 0x784);
    GMEM32(dev + 0x784) = program;
    if (!program) {
        GMEM32(0x004A0AB8u) |= 0x4800u;
        if (GMEM32(dev + 0x788)) GMEM32(0x004A0AB8u) |= 0x2000u;
        g_esp -= 4; GMEM32(g_esp) = GMEM32(0x004A0F10u);
        g_esp -= 4; GMEM32(g_esp) = 0x0049ABE4u;
        sub_00492760();
        bump_state(dev, 0x0049ABF0u);
        g_esp += 8;
        return;
    }
    object = GMEM32(program + 8);
    {   /* reWW diag (mast lantern): RESOT_HALO_LOG=1 logs halo-like programs (c0 with alpha
         * 0xFF, t0*c0 colour combiner 0x08010000 in stage 0): object, c0, the call site and
         * two callers up, when c0 changes; 400 lines at most. */
        static int on = -1; static unsigned lines; static uint32_t last_obj, last_c0;
        if (__builtin_expect(on < 0, 0)) { const char *e = getenv("RESOT_HALO_LOG"); on = e && *e == '1'; }
        uint32_t c0 = GMEM32(object + 0x28);
        if (on && lines < 400 && GMEM32(object + 0x88) == 0x08010000u && (object != last_obj || c0 != last_c0)) {
            lines++; last_obj = object; last_c0 = c0;
            fprintf(stderr, "[HALOP] prog %08X obj %08X c0 %08X c1 %08X ret %08X caller-ret %08X caller2-ret %08X\n",
                    program, object, c0, GMEM32(object + 0x48), GMEM32(g_esp),
                    (g_ebp + 4u) - 0x1000u < 0x03FFF000u ? GMEM32(g_ebp + 4u) : 0xDEADDEADu,
                    g_ebp - 0x1000u < 0x03FFF000u && GMEM32(g_ebp) + 4u - 0x1000u < 0x03FFF000u
                        ? GMEM32(GMEM32(g_ebp) + 4u) : 0xDEADDEADu);
        }
    }
    combined = GMEM32(object + 0x24) | GMEM32(object + 0x20);
    if (!combined && GMEM32(dev + 0x788)) GMEM32(0x004A0AB8u) |= 0x2000u;
    GMEM32(dev + 0x788) = combined;
    GMEM32(dev + 0x78C) = GMEM32(object + 0xEC) & 0x100u;
    GMEM32(dev + 0x790) = GMEM32(object + 0xD8);
    GMEM32(0x004A0AB8u) |= 0x4000u;
    if (!(GMEM32(dev + 8) & 0x10u)) {
        slot_copy((uint32_t *)((uintptr_t)g_xbox_mem_offset + 0x004A0CC0u), object, 0x39);
        GMEM32(0x004A0EE0u) = GMEM32(object + 0xD8);
    }
    if (!old) bump_state(dev, 0x0049AC71u);
    to = direct_slot(0x3A, &token);
    to[0] = combined != 0;
    slot_copy(to + 1, object, 0x39);
    direct_token(dev, 0x0049AC71u, NV097_RESOT_DIRECT_COMBINER, token);
    g_esp += 8;                          /* ret 4 */
}
/* reT2T: the game draws its 2D pictures and every letter with Begin, 9 to 28 SetVertexData calls and End, ~150 times a
 * frame in play and ~400 in the menu; each call was a slot and a token of its own on both threads. */
static void list_send(uint32_t dev, uint32_t ret, uint32_t last)
{
    uint32_t token, *to, n = s_list.n;
    s_list.open = 0;
    to = direct_slot(n + 1, &token);
    to[0] = (s_list.prim & 0xFFu) | s_list.first << 8 | last << 9;
    memcpy(to + 1, s_list.words, n * 4);
    direct_token(dev, ret, NV097_RESOT_DIRECT_LIST, token);
    s_list.first = 0; s_list.n = 0; s_list.open = !last;
}
static int list_allowed(void)            /* RESOT_VERTEX_LIST=0: a token per call, as before */
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_VERTEX_LIST"); on = !(e && *e == '0'); }
    return on && resot_is_title_thread();
}
static void immediate(uint32_t dev, uint32_t ret, uint32_t method, const uint32_t *v, uint32_t n)
{
    uint32_t token, *to;
    if (s_list.open) {
        uint32_t at = s_list.n;
        if (at + 1 + n > LIST_WORDS) { list_send(dev, ret, 0); at = 0; }
        s_list.words[at] = method | n << 16;
        for (uint32_t i = 0; i < n; i++) s_list.words[at + 1 + i] = v[i];
        s_list.n = at + 1 + n;
        return;
    }
    to = direct_slot(n + 1, &token);
    to[0] = method;
    for (uint32_t i = 0; i < n; i++) to[1 + i] = v[i];
    direct_token(dev, ret, NV097_RESOT_DIRECT_IMMEDIATE, token);
}
extern void sub_0049B6A0_gen(void);
void sub_0049B6A0(void)                  /* SetVertexData2f(register, x, y), ret 0xC */
{
    uint32_t dev = D3D_DEV, v[2];
    if (DIRECT_OFF(dev)) { sub_0049B6A0_gen(); return; }
    v[0] = GMEM32(g_esp + 8); v[1] = GMEM32(g_esp + 12);
    immediate(dev, 0x0049B6B3u, 0x1880 + GMEM32(g_esp + 4) * 8, v, 2);
    g_esp += 16;
}
extern void sub_0049B6E0_gen(void);
void sub_0049B6E0(void)                  /* SetVertexData4f(register or -1, x, y, z, w), ret 0x14 */
{
    uint32_t dev = D3D_DEV, reg = GMEM32(g_esp + 4), v[4];
    if (DIRECT_OFF(dev)) { sub_0049B6E0_gen(); return; }
    for (uint32_t i = 0; i < 4; i++) v[i] = GMEM32(g_esp + 8 + i * 4);
    immediate(dev, 0x0049B6F3u, reg == 0xFFFFFFFFu ? 0x1518u : (reg + 0x1A0u) << 4, v, 4);
    g_esp += 24;
}
extern void sub_0049B740_gen(void);
void sub_0049B740(void)                  /* SetVertexDataColor(register, colour), ret 8; R and B swap */
{
    uint32_t dev = D3D_DEV, c = GMEM32(g_esp + 8), v;
    if (DIRECT_OFF(dev)) { sub_0049B740_gen(); return; }
    v = ((c >> 16) & 0xFFu) | ((c & 0xFFu) << 16) | (c & 0xFF00FF00u);
    immediate(dev, 0x0049B754u, 0x1940 + GMEM32(g_esp + 4) * 4, &v, 1);
    g_esp += 12;
}
extern void sub_0049B790_gen(void);
void sub_0049B790(void)                  /* Begin(prim), ret 4 */
{
    uint32_t dev = D3D_DEV;
    if (DIRECT_OFF(dev)) { sub_0049B790_gen(); return; }
    g_esp -= 4; GMEM32(g_esp) = 0x0049B79Cu;
    sub_0049A7A0();
    if (list_allowed()) { s_list.first = 1; s_list.prim = GMEM32(g_esp + 4); s_list.n = 0; s_list.open = 1; }
    else direct_token(dev, 0x0049B7A8u, NV097_RESOT_DIRECT_BEGIN, GMEM32(g_esp + 4));
    GMEM32(dev + 8) |= 0x800u;
    g_esp += 8;
}
/* sub_004907F0(count, flags, rects), ret 0xC, SetScissors: only the surface clip has a
 * consumer (0x00490820..0x0049095F, 0x004909B5..0x004909D6). Rectangles and count are
 * kept at device +0x1B80 and +0x1C00, as 0x00490AB2..0x00490AE2. */
extern void sub_004907F0_gen(void);
void sub_004907F0(void)
{
    uint32_t dev = D3D_DEV, count = GMEM32(g_esp + 4), flags = GMEM32(g_esp + 8), rects = GMEM32(g_esp + 12);
    uint32_t horizontal, vertical, token, *to;
    double sx = fog_float(dev + 0x95C), sy = fog_float(dev + 0x960), half = fog_float(0x00586658u);

    if (DIRECT_OFF(dev)) { sub_004907F0_gen(); return; }
    if (!count) {
        uint32_t x = round_guest((double)GMEM32(dev + 0xEE0) * sx + half);
        uint32_t y = round_guest((double)GMEM32(dev + 0xEE4) * sy + half);
        uint32_t w = round_guest((double)GMEM32(dev + 0xEE8) * sx + half);
        uint32_t h = round_guest((double)GMEM32(dev + 0xEEC) * sy + half);
        horizontal = (w << 16) | x; vertical = (h << 16) | y;
    } else if (count == 1 && !flags) {
        uint32_t x = round_guest((double)(int32_t)GMEM32(rects) * sx + half);
        uint32_t y = round_guest((double)(int32_t)GMEM32(rects + 4) * sy + half);
        uint32_t w = round_guest((double)(int32_t)GMEM32(rects + 8) * sx + half) - x;
        uint32_t h = round_guest((double)(int32_t)GMEM32(rects + 12) * sy + half) - y;
        horizontal = (w << 16) | x; vertical = (h << 16) | y;
    } else {
        horizontal = GMEM32(dev + 0x954) << 16; vertical = GMEM32(dev + 0x958) << 16;
    }
    to = direct_slot(2, &token);
    to[0] = horizontal; to[1] = vertical;
    direct_token(dev, 0x00490820u, NV097_RESOT_DIRECT_CLIP, token);
    for (uint32_t i = 0; i < count * 4; i++) GMEM32(dev + 0x1B80 + i * 4) = GMEM32(rects + i * 4);
    GMEM32(dev + 0x1C00) = count;
    GMEM32(dev + 0x1C04) = flags;
    g_esp += 16;
}
/* sub_004930C0, ret: 0x00493133..0x00493187 pokes the GPU's microcode constants through
 * the clear registers; nothing models them, and the next clear rewrites those fields. */
extern void sub_004930C0_gen(void);
void sub_004930C0(void)
{
    uint32_t dev = D3D_DEV;
    if (DIRECT_OFF(dev)) { sub_004930C0_gen(); return; }
    GMEM32(dev + 0x2428) = (GMEM32(dev + 0x2428) & 0xFFFFFFF7u) | (GMEM32(0x004A0F54u) ? 8u : 0u);
    GMEM32(dev + 0x242C) = (GMEM32(dev + 0x242C) & 0xE7EFFFFFu) | (GMEM32(0x004A0F4Cu) ? 0x100000u : 0u) |
        (GMEM32(0x004A0F50u) ? 0x8000000u : 0u);
    g_esp += 4;
}
/* sub_00490F40(count, rects, flags, colour, z, stencil), ret 0x18, Clear. The two jump
 * tables (0x004912E0, 0x00491308) are read where the original reads them. */
extern void sub_00490F40_gen(void);
extern void sub_00496F20(void);
void sub_00490F40(void)
{
    uint32_t dev = D3D_DEV, count = GMEM32(g_esp + 4), rects = GMEM32(g_esp + 8), flags = GMEM32(g_esp + 12);
    uint32_t colour = GMEM32(g_esp + 16), zbits = GMEM32(g_esp + 20), stencil = GMEM32(g_esp + 24);
    uint32_t target, zeta, format, restore = 0, depth = 0;
    int32_t left, top, right, bottom;
    uint32_t whole[4];

    if (DIRECT_OFF(dev)) { sub_00490F40_gen(); return; }
    zeta = GMEM32(dev + 0x1A08);
    target = GMEM32(dev + 0x1A04);
    format = guest_byte(target + 0xD);
    if (guest_byte(0x0049EAE0u + format) & 1u) {
        g_esp -= 4; GMEM32(g_esp) = zeta;
        g_esp -= 4; GMEM32(g_esp) = target;
        g_esp -= 4; GMEM32(g_esp) = 0x00490F79u;
        sub_00496F20();
        restore = g_eax;
        direct_token(dev, 0x00490F9Au, NV097_RESOT_DIRECT_FORMAT, (restore & 0xFFFFFDFFu) | 0x100u);
    }
    if ((flags & 0xF0u) && format >= 3 && format - 3 <= 0x19) {
        uint32_t to = GMEM32(0x004912E0u + guest_byte(0x004912ECu + format - 3) * 4);
        if (to == 0x00490FCEu)
            colour = ((((colour >> 3) & 0x1F0000u) | (colour & 0xFC00u)) >> 2 | (colour & 0xF8u)) >> 3;
        else if (to == 0x00490FEBu)
            colour = ((((colour >> 3) & 0x1F0000u) | (colour & 0xF800u)) >> 3 | (colour & 0xF8u)) >> 3;
    }
    if (!zeta) {
        flags &= 0xFFFFFFFCu;
        if (!flags) { g_esp += 28; return; }
    }
    if (flags & 1u) {
        uint32_t to = GMEM32(0x00491308u + (guest_byte(zeta + 0xD) - 0x2A) * 4);
        float z;
        memcpy(&z, &zbits, 4);
        if (to == 0x0049103Du) {
            int32_t v = (int32_t)round_guest((double)z * fog_float(0x00586864u));
            depth = v < 0 ? 0 : v > 0xFFFF ? 0xFFFFu : (uint32_t)v;
        } else if (to == 0x0049106Fu) {
            int32_t v = (int32_t)round_guest((double)z * fog_float(0x0054BD18u));
            depth = (v < 0 ? 0 : v > 0xFFFFFF ? 0xFFFFFFu : (uint32_t)v) << 8;
        } else if ((to == 0x004910A1u || to == 0x004910D9u) && zbits != GMEM32(0x00586638u)) {
            uint32_t words[2];
            double wide;
            memcpy(words, (const void *)((uintptr_t)g_xbox_mem_offset + (to == 0x004910A1u ? 0x0054BD10u : 0x0054BD08u)), 8);
            memcpy(&wide, words, 8);
            wide *= (double)z;
            memcpy(words, &wide, 8);
            depth = to == 0x004910A1u ? ((words[1] >> 8) - 0x8000u) & 0xFFFFu
                                      : ((words[1] + 0xF8000000u) & 0xFFFFFFF0u) << 4;
        }
    }
    left = (int32_t)GMEM32(dev + 0xEE0); top = (int32_t)GMEM32(dev + 0xEE4);
    right = left + (int32_t)GMEM32(dev + 0xEE8); bottom = top + (int32_t)GMEM32(dev + 0xEEC);
    whole[0] = (uint32_t)left; whole[1] = (uint32_t)top; whole[2] = (uint32_t)right; whole[3] = (uint32_t)bottom;
    for (uint32_t i = 0; i < (count ? count : 1u); i++) {
        int32_t x0 = (int32_t)(count ? GMEM32(rects + i * 16) : whole[0]);
        int32_t y0 = (int32_t)(count ? GMEM32(rects + i * 16 + 4) : whole[1]);
        int32_t x1 = (int32_t)(count ? GMEM32(rects + i * 16 + 8) : whole[2]);
        int32_t y1 = (int32_t)(count ? GMEM32(rects + i * 16 + 12) : whole[3]);
        double sx = fog_float(dev + 0x95C), sy = fog_float(dev + 0x960), half = fog_float(0x00586658u);
        uint32_t token, *to;
        if (x0 < left) x0 = left;
        if (y0 < top) y0 = top;
        if (x1 > right) x1 = right;
        if (y1 > bottom) y1 = bottom;
        if (x0 >= x1 || y0 >= y1) continue;
        {
            uint32_t ax = round_guest(x0 * sx + half), bx = round_guest(x1 * sx + half);
            uint32_t ay = round_guest(y0 * sy + half), by = round_guest(y1 * sy + half);
            to = direct_slot(5, &token);
            to[0] = ((bx << 16) - 0x10000u) | ax;
            to[1] = ((by << 16) - 0x10000u) | ay;
            to[2] = depth | stencil;
            to[3] = colour;
            to[4] = flags;
            direct_token(dev, 0x0049123Du, NV097_RESOT_DIRECT_CLEAR, token);
        }
    }
    if (restore) direct_token(dev, 0x004912C6u, NV097_RESOT_DIRECT_FORMAT, restore);
    g_esp += 28;                         /* ret 0x18 */
}

/* sub_00494130(ecx first register, edx source, count words), ret 4: 0x0049414A..0x00494177,
 * and 0x0049417A.. for whole packets of 16. */
extern void sub_00494130_gen(void);
void sub_00494130(void)
{
    uint32_t dev = D3D_DEV, first = g_ecx, from = g_edx, count = GMEM32(g_esp + 4), token, *to;
    if (DIRECT_OFF(dev) || !count) { sub_00494130_gen(); return; }
    to = direct_slot(count + 1, &token);
    to[0] = first;
    slot_copy(to + 1, from, count);
    direct_token(dev, 0x0049414Au, NV097_RESOT_DIRECT_CONSTANTS, token);
    g_esp += 8;
}

/* -- Vertex programs --
 *
 * RESOT_DIRECT_PROGRAMS=0 returns these to the captured form, for comparison. */
static int programs_typed(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_DIRECT_PROGRAMS"); on = !(e && *e == '0'); }
    return on;
}
extern void sub_00493BA0(void);
extern void sub_00493A60(void);
/* 0x00492E70 takes the ring in edx and returns it: its callers each hold it open. */
static void viewport_captured(uint32_t dev, uint32_t ret)
{
    g_edx = ring_room(dev, ret); g_ecx = dev;
    g_esp -= 4; GMEM32(g_esp) = ret;
    sub_00492E70();
    GMEM32(dev) = g_eax;
}
static void program_words_token(uint32_t dev, uint32_t ret, uint32_t slot, uint32_t from, uint32_t count)
{
    uint32_t token, *to = direct_slot(count + 1, &token);
    to[0] = slot;
    slot_copy(to + 1, from, count);
    direct_token(dev, ret, NV097_RESOT_DIRECT_PROGRAM, token);
}
/* A shader object's body at +0x114 is ring words already: packets of up to 32 slots of
 * 0x0B00 (log: 00800B00 first, 205 words for 200 of program). Only their payload is
 * program; loaded whole, the headers shifted it and left a program with no inputs. */
static int program_is_packets(uint32_t from, uint32_t count)
{
    for (uint32_t at = 0; at < count; ) {
        uint32_t w = GMEM32(from + at * 4), n = (w >> 18) & 0x7FFu;
        if ((w & 0xFFFC0003u & ~(0x7FFu << 18)) || (w & 0x1FFCu) != 0x0B00u || !n || at + 1 + n > count) return 0;
        at += 1 + n;
    }
    return 1;
}
static void program_packets_token(uint32_t dev, uint32_t ret, uint32_t slot, uint32_t from, uint32_t count)
{
    uint32_t token, *to = direct_slot(count + 1, &token), out = 1;
    to[0] = slot;
    for (uint32_t at = 0; at < count; ) {
        uint32_t n = (GMEM32(from + at * 4) >> 18) & 0x7FFu;
        at++;
        slot_copy(to + out, from + at * 4, n); out += n; at += n;
    }
    /* The slot is freed by its own size: only what was copied is program. */
    nv2a_direct_up_trim(token, out);
    direct_token(dev, ret, NV097_RESOT_DIRECT_PROGRAM, token);
}
/* sub_00494350(handle, slot), ret 8, LoadVertexShader. */
extern void sub_00494350_gen(void);
void sub_00494350(void)
{
    uint32_t dev = D3D_DEV, handle = GMEM32(g_esp + 4), slot = GMEM32(g_esp + 8), object = handle - 1;
    if (DIRECT_OFF(dev)) { sub_00494350_gen(); return; }
    /* reWW (perf): the program is read twice below and is rarely in the cache (console run 18: 0.7% of the title
     * thread, most of it waiting for the packet headers): ask for its first 1 KB at once. No loop: a loop would
     * change this function's shape and lose its recorded profile. */
#define PROG_PF(k) __builtin_prefetch((const uint8_t *)((uintptr_t)g_xbox_mem_offset + object + 0x114u + (k) * 64u))
    PROG_PF(0); PROG_PF(1); PROG_PF(2); PROG_PF(3); PROG_PF(4); PROG_PF(5); PROG_PF(6); PROG_PF(7);
    PROG_PF(8); PROG_PF(9); PROG_PF(10); PROG_PF(11); PROG_PF(12); PROG_PF(13); PROG_PF(14); PROG_PF(15);
#undef PROG_PF
    if (!programs_typed() || !program_is_packets(object + 0x114, GMEM32(object + 0xC))) {
        capture_begin(dev, 0x00494350u); sub_00494350_gen(); capture_end(dev, 0x00494350u); return;
    }
    if (!(GMEM32(dev + 8) & 0x10u)) {
        g_esp -= 4; GMEM32(g_esp) = slot;
        g_esp -= 4; GMEM32(g_esp) = object;
        g_esp -= 4; GMEM32(g_esp) = 0x00494371u;
        sub_00493BA0();
    }
    program_packets_token(dev, 0x0049437Du, slot, object + 0x114, GMEM32(object + 0xC));
    g_esp += 12;
}
/* sub_00494570(words, count), ret 8. */
extern void sub_00494570_gen(void);
void sub_00494570(void)
{
    uint32_t dev = D3D_DEV;
    if (DIRECT_OFF(dev) || !GMEM32(g_esp + 8)) { sub_00494570_gen(); return; }
    if (!programs_typed()) { capture_begin(dev, 0x00494570u); sub_00494570_gen(); capture_end(dev, 0x00494570u); return; }
    program_words_token(dev, 0x00494583u, 0, GMEM32(g_esp + 4), GMEM32(g_esp + 8));
    g_esp += 12;
}
/* sub_004943B0(handle, slot), ret 8, SelectVertexShader. */
extern void sub_004943B0_gen(void);
void sub_004943B0(void)
{
    uint32_t dev = D3D_DEV, handle = GMEM32(g_esp + 4), slot = GMEM32(g_esp + 8);
    if (DIRECT_OFF(dev)) { sub_004943B0_gen(); return; }
    if (!programs_typed()) { capture_begin(dev, 0x004943B0u); sub_004943B0_gen(); capture_end(dev, 0x004943B0u); return; }
    if (handle) {
        uint32_t was = GMEM32(GMEM32(dev + 0x794) + 4), object = handle - 1;
        GMEM32(dev + 0x794) = object;
        GMEM32(dev + 0x798) = handle;
        GMEM32(0x004A0AB8u) |= 0x70u;
        if ((GMEM32(object + 4) ^ was) & 0x13u) {
            GMEM32(0x004A0AB8u) |= 0x1000u;
            viewport_captured(dev, 0x00494408u);
            direct_token(dev, 0x004943FFu, NV097_RESOT_DIRECT_MODE,
                0x80000000u | (6u << 8) | (GMEM32(object + 4) & 1u));
        }
    }
    direct_token(dev, 0x00494430u, NV097_RESOT_DIRECT_START, slot);
    GMEM32(dev + 0x79C) = slot;
    g_esp += 12;
}
/* sub_004946C0(handle), ret 4, SetVertexShader. 0x194C..0x1960 have no consumer. */
extern void sub_004946C0_gen(void);
void sub_004946C0(void)
{
    uint32_t dev = D3D_DEV, handle = GMEM32(g_esp + 4), shader, was, program, object, flags;

    if (DIRECT_OFF(dev)) { sub_004946C0_gen(); return; }
    if (!programs_typed()) { capture_begin(dev, 0x004946C0u); sub_004946C0_gen(); capture_end(dev, 0x004946C0u); return; }
    shader = GMEM32(dev + 0x794);
    was = GMEM32(shader + 4);
    program = GMEM32(shader + 0x10);
    if (handle & 1u) {
        object = handle - 1;
        if (guest_byte(handle + 3) & 0x10u) {
            g_esp -= 4; GMEM32(g_esp) = 0;
            g_esp -= 4; GMEM32(g_esp) = handle;
            g_esp -= 4; GMEM32(g_esp) = 0x004946F7u;
            sub_00494350();
            g_esp -= 4; GMEM32(g_esp) = 0;
            g_esp -= 4; GMEM32(g_esp) = handle;
            g_esp -= 4; GMEM32(g_esp) = 0x004946FEu;
            sub_004943B0();
            g_esp += 8;
            return;
        }
    } else {
        object = 0x004A35D8u;
        g_esp -= 4; GMEM32(g_esp) = handle;
        g_esp -= 4; GMEM32(g_esp) = object;
        g_esp -= 4; GMEM32(g_esp) = 0x00494712u;
        sub_00493A60();
    }
    GMEM32(0x004A0AB8u) |= 0x70u;
    if (program != GMEM32(object + 0x10)) GMEM32(0x004A0AB8u) |= 0x400u;
    if (was != GMEM32(object + 4)) GMEM32(0x004A0AB8u) |= 0x1600u;
    GMEM32(dev + 0x794) = object;
    GMEM32(dev + 0x798) = handle;
    GMEM32(dev + 0x79C) = 0;
    flags = GMEM32(object + 4);
    if (flags & 2u) {
        viewport_captured(dev, 0x004947CBu);
        direct_token(dev, 0x00494767u, NV097_RESOT_DIRECT_START, 0);
        direct_token(dev, 0x00494767u, NV097_RESOT_DIRECT_MODE, 0x80000000u | (6u << 8));
        g_ecx = dev;
        g_esp -= 4; GMEM32(g_esp) = 0x004947F1u;
        sub_004945D0();
    } else if ((flags ^ was) & 0x12u) {
        direct_token(dev, 0x00494767u, NV097_RESOT_DIRECT_MODE, 4u << 8);
        viewport_captured(dev, 0x00494819u);
    }
    g_esp += 8;
}

/* -- Viewport -- */
static uint32_t float_bits(double v) { float f = (float)v; uint32_t b; memcpy(&b, &f, 4); return b; }
/* sub_00492E70, ecx device, edx ring, returns the ring. 0x0394 has no consumer; its depth
 * values are kept at device +0x1C08.. and +0x1C10.. as the original keeps them. */
extern void sub_00492E70_gen(void);
extern void sub_00492330(void);
void sub_00492E70(void)
{
    uint32_t dev = g_ecx, ring = g_edx, mask = guest_byte(dev + 0x1C18), token, *to, have = 0;
    uint32_t offset[4] = {0, 0, 0, 0}, scale[4] = {0, 0, 0, 0}, sent = 1;
    double range = fog_float(dev + 0x944) * fog_float(dev + 0x93C) * fog_float(dev + 0x948);

    if (DIRECT_OFF(dev)) { sub_00492E70_gen(); return; }
    if (GMEM32(GMEM32(dev + 0x794) + 4) & 0x12u) {
        uint32_t buffers = g_esp - 0x20;
        g_esp = buffers;
        g_esp -= 4; GMEM32(g_esp) = buffers + 0x10;
        g_esp -= 4; GMEM32(g_esp) = buffers;
        g_esp -= 4; GMEM32(g_esp) = 0x00492E98u;
        sub_00492330();
        for (uint32_t i = 0; i < 4; i++) { offset[i] = GMEM32(buffers + i * 4); scale[i] = GMEM32(buffers + 0x10 + i * 4); }
        g_esp = buffers + 0x20;
        sent = !(GMEM32(dev + 8) & 0x200u);
        have = 1;
        if (!(mask & 2u)) {
            if (GMEM32(0x004A0EFCu) == 2) {
                GMEM32(dev + 0x1C14) = GMEM32(dev + 0x948);
                GMEM32(dev + 0x1C10) = float_bits(range);
            } else {
                GMEM32(dev + 0x1C10) = 0;
                GMEM32(dev + 0x1C14) = GMEM32(dev + 0x948);
            }
        }
    } else {
        double x = (double)GMEM32(dev + 0xEE0) * fog_float(dev + 0x95C) + fog_float(dev + 0xEF8);
        double y = (double)GMEM32(dev + 0xEE4) * fog_float(dev + 0x960) + fog_float(dev + 0xEFC);
        if ((GMEM32(dev + 8) & 0x8000u) && GMEM32(0x004A0F20u)) {
            x -= fog_float(0x00586658u);
            y -= fog_float(0x00586658u);
        }
        offset[0] = float_bits(x); offset[1] = float_bits(y);
        if (!(mask & 1u)) {
            if (GMEM32(0x004A0EFCu) == 2) {
                GMEM32(dev + 0x1C0C) = GMEM32(dev + 0x948);
                GMEM32(dev + 0x1C08) = float_bits(range);
            } else {
                GMEM32(dev + 0x1C08) = float_bits(fog_float(dev + 0xEF0) * fog_float(dev + 0x948));
                GMEM32(dev + 0x1C0C) = float_bits(fog_float(dev + 0xEF4) * fog_float(dev + 0x948));
            }
        }
    }
    if (sent) {
        to = direct_slot(9, &token);
        to[0] = have;
        for (uint32_t i = 0; i < 4; i++) { to[1 + i] = offset[i]; to[5 + i] = scale[i]; }
        GMEM32(ring) = 0x00040000u | NV097_RESOT_DIRECT_VIEWPORT;
        GMEM32(ring + 4) = token;
        ring += 8;
    }
    g_eax = ring;
    g_esp += 4;                          /* ret */
}
/* sub_004945D0, ecx device, ret: the fixed-function vertex program's constants and body,
 * for shaders flagged so (0x004945D9). Table by fog mode, 0x004945F1..0x0049460F. */
extern void sub_004945D0_gen(void);
void sub_004945D0(void)
{
    uint32_t dev = g_ecx, table, words, token, *to;
    double z, k;

    if (DIRECT_OFF(dev)) { sub_004945D0_gen(); return; }
    if (!programs_typed()) { capture_begin(dev, 0x004945D0u); sub_004945D0_gen(); capture_end(dev, 0x004945D0u); return; }
    if (!(GMEM32(GMEM32(dev + 0x794) + 4) & 2u)) { g_esp += 4; return; }
    if (!GMEM32(0x004A0E34u)) { table = 0x0049EF30u; words = 0x30; }
    else if (GMEM32(dev + 8) & 2u) { table = 0x0049EE80u; words = 0x2C; }
    else { table = 0x0049EDC0u; words = 0x30; }
    z = GMEM32(0x004A0EFCu) == 2 ? fog_float(dev + 0x948) * fog_float(dev + 0x944) : fog_float(0x005865C4u);
    k = (GMEM32(dev + 8) & 0x8000u) && GMEM32(0x004A0F20u) ? fog_float(0x00586658u) : fog_float(0x00586638u);
    to = direct_slot(9, &token);
    to[0] = 0;
    to[1] = GMEM32(dev + 0x95C);
    to[2] = GMEM32(dev + 0x960);
    to[3] = GMEM32(dev + 0x948);
    to[4] = float_bits(z);
    to[5] = float_bits(fog_float(dev + 0xEF8) - k);
    to[6] = float_bits(fog_float(dev + 0xEFC) - k);
    to[7] = 0;
    to[8] = 0;
    direct_token(dev, 0x0049461Du, NV097_RESOT_DIRECT_CONSTANTS, token);
    program_words_token(dev, 0x0049461Du, 0, table, words);
    g_esp += 4;                          /* ret */
}

/* -- Shader stages and fixed-function combiners -- */
/* 0x00499364..0x004993FF, a stage with no program: its texture's kind. */
static uint32_t stage_kind(uint32_t mode, uint32_t address, int checks_address)
{
    if ((int32_t)mode < 0) return 0;
    if (checks_address && address == 0x19) return 6;
    if (checks_address && address == 0x1A) return 7;
    if (mode & 4u) return 3;
    if ((mode & 0x40000000u) || (mode & 0xF0u) == 0x30u) return 2;
    return 1;
}
/* 0x004994CA..0x0049953E, a stage in a program that adapts to its texture. */
static uint32_t program_kind(uint32_t kind, uint32_t mode)
{
    if ((int32_t)mode < 0 && kind != 4 && kind != 5 && kind != 0xA && kind != 0x11) return 0;
    if (kind >= 1 && kind <= 3) {
        if (mode & 4u) return 3;
        return (mode & 0x40000000u) || (mode & 0xF0u) == 0x30u ? 2 : 1;
    }
    if (kind == 0xD || kind == 0xE) return mode & 4u ? 0xEu : 0xDu;
    return kind;
}
/* sub_00499350(device), ret 4: SHADER_STAGE_PROGRAM. */
extern void sub_00499350_gen(void);
void sub_00499350(void)
{
    uint32_t dev = GMEM32(g_esp + 4), program;

    if (DIRECT_OFF(dev)) { sub_00499350_gen(); return; }
    if (!GMEM32(dev + 0x784)) {
        program = stage_kind(GMEM32(dev + 0x18), GMEM32(0x004A0BF0u), 1) << 15 |
            stage_kind(GMEM32(dev + 0x14), GMEM32(0x004A0B70u), 1) << 10 |
            stage_kind(GMEM32(dev + 0x10), GMEM32(0x004A0AF0u), 1) << 5 |
            stage_kind(GMEM32(dev + 0xC), 0, 0);
    } else {
        program = GMEM32(dev + 0x790);
        if (GMEM32(dev + 0x78C)) {
            program = program_kind((program >> 15) & 0x1Fu, GMEM32(dev + 0x18)) << 15 |
                program_kind((program >> 10) & 0x1Fu, GMEM32(dev + 0x14)) << 10 |
                program_kind((program >> 5) & 0x1Fu, GMEM32(dev + 0x10)) << 5 |
                program_kind(program & 0x1Fu, GMEM32(dev + 0xC));
        }
    }
    direct_token(dev, 0x004996B9u, NV097_RESOT_DIRECT_STAGES, program);
    g_esp += 8;
}
/* sub_0049E010(device, flags), ret 8, returns flags: compiles the stage states into
 * combiners, 1.3 KB of table-driven code kept as it is. Only its result moves: what it
 * wrote at 0x0049E4EA.. is read back here, here on the title's thread, and leaves as
 * fields. The executor sees no method. 0x03B8 after them has no consumer. */
extern void sub_0049E010_gen(void);
/* reWW (perf, console run 8: 1.2% of the title): the same stage states compile to the
 * same combiners, so the last results are kept by their inputs. Everything the routine
 * (and sub_0049DF70 under it) reads: its flags argument, device +8 (+0x784 is 0 here),
 * 0x004A0E98 (first stage 0 or 3), 0x004A0E5C, the four words at 0x004A1EE8, and
 * +0x30..+0x4C of the four stage blocks at 0x004A0AC0 (stride 0x80; the loop stops at
 * stage 4); 0x004A0F68 bit 0x40 as well, which sub_0049DF70 may set. Everything it
 * leaves: device +8 (clears 0x10040, may set 0x10000), 0x004A0F68 (bit 0x40), the 33 combiner words
 * (the token, as above), eax. Its stack temporaries are below esp when it returns.
 * A hit writes the same token at the ring's put, after the same room check as the
 * other tokens. RESOT_COMBINER_MEMO=0: always compiled. */
#define CMB_MEMO 256                     /* reT2T: was 64: 17 % of the calls found their place taken by another */
#define CMB_KEY 41
typedef struct { uint32_t key[CMB_KEY], used, dev8, f68, result, words[33]; } CmbMemo;
static CmbMemo s_cmb_memo[CMB_MEMO];
static uint64_t s_cmb_calls, s_cmb_hits;
static int cmb_memo_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_COMBINER_MEMO"); on = !(e && *e == '0'); }
    return on;
}
static uint32_t cmb_key(uint32_t dev, uint32_t flags, uint32_t *k)
{
    uint32_t n = 0, h = 2166136261u;
    k[n++] = flags;
    k[n++] = GMEM32(dev + 8);
    k[n++] = GMEM32(0x004A0E98u);
    k[n++] = GMEM32(0x004A0E5Cu);
    k[n++] = GMEM32(0x004A0F68u) & 0x40u;
    for (uint32_t i = 0; i < 4; i++) k[n++] = GMEM32(0x004A1EE8u + i * 4);
    for (uint32_t st = 0; st < 4; st++)
        for (uint32_t o = 0x30; o < 0x50; o += 4) k[n++] = GMEM32(0x004A0AC0u + st * 0x80 + o);
#if defined(__ARM_FEATURE_CRC32)
    {   /* reT2T: was a multiply a word, one after the other */
        uint32_t a = 0x9E3779B9u, b = 0x85EBCA6Bu;
        uint64_t x, y;
        for (uint32_t i = 0; i + 4 <= CMB_KEY; i += 4) { memcpy(&x, k + i, 8); memcpy(&y, k + i + 2, 8); a = __crc32cd(a, x); b = __crc32cd(b, y); }
        return __crc32cw(a, k[CMB_KEY - 1]) ^ b * 0x9E3779B1u;
    }
#endif
    for (uint32_t i = 0; i < CMB_KEY; i++) h = (h ^ k[i]) * 16777619u;
    return h ^ (h >> 15);
}
void sub_0049E010(void)
{
    uint32_t dev = GMEM32(g_esp + 4), at, token, *to, result;
    uint32_t key[CMB_KEY], h = 0;
    CmbMemo *m = NULL;

    if (DIRECT_OFF(dev) || GMEM32(dev + 0x784) || s_capture_depth) { sub_0049E010_gen(); return; }
    if (cmb_memo_on()) {
        s_cmb_calls++;
        h = cmb_key(dev, GMEM32(g_esp + 8), key);
        m = &s_cmb_memo[h % CMB_MEMO];
        if (m->used && !memcmp(m->key, key, sizeof key)) {
            uint32_t put = ring_room(dev, 0x0049E4EAu);
            s_cmb_hits++;
            to = direct_slot(33, &token);
            memcpy(to, m->words, sizeof m->words);
            GMEM32(dev + 8) = (GMEM32(dev + 8) & ~0x00010040u) | m->dev8;
            GMEM32(0x004A0F68u) |= m->f68;
            GMEM32(put) = 0x00040000u | NV097_RESOT_DIRECT_FIXED_COMBINER;
            GMEM32(put + 4) = token;
            GMEM32(dev) = put + 8;
            g_eax = m->result;
            g_esp += 12;                 /* ret 8 */
            return;
        }
    }
    capture_begin(dev, 0x0049E010u);
    sub_0049E010_gen();
    result = g_eax;
    at = s_capture_put;
    if (GMEM32(at) == 0x00041E60u && GMEM32(at + 8) == 0x00200AC0u && GMEM32(at + 0x2C) == 0x00201E40u &&
        GMEM32(at + 0x50) == 0x00200260u && GMEM32(at + 0x74) == 0x00200AA0u &&
        xbox_Nv2aKickTotal() == s_capture_kicks) {
        s_capture_depth--;
        to = direct_slot(33, &token);
        to[0] = GMEM32(at + 4);
        for (uint32_t i = 0; i < 8; i++) {
            to[1 + i] = GMEM32(at + 0xC + i * 4);
            to[9 + i] = GMEM32(at + 0x30 + i * 4);
            to[17 + i] = GMEM32(at + 0x54 + i * 4);
            to[25 + i] = GMEM32(at + 0x78 + i * 4);
        }
        if (m) {                         /* keep it */
            memcpy(m->key, key, sizeof key);
            memcpy(m->words, to, sizeof m->words);
            m->dev8 = GMEM32(dev + 8) & 0x00010040u;   /* it clears both, may set 0x10000 */
            m->f68 = GMEM32(0x004A0F68u) & 0x40u & ~key[4];
            m->result = result;
            m->used = 1;
        }
        GMEM32(at) = 0x00040000u | NV097_RESOT_DIRECT_FIXED_COMBINER;
        GMEM32(at + 4) = token;
        GMEM32(dev) = at + 8;
    } else {
        capture_end(dev, 0x0049E010u);
    }
    g_eax = result;
    static uint64_t s_cmb_last;
    if (s_cmb_calls && GetTickCount64() - s_cmb_last >= 5000 && (s_cmb_last = GetTickCount64()))
        fprintf(stderr, "[DIRECT] combiner memo: %llu of %llu compiles reused\n",
            (unsigned long long)s_cmb_hits, (unsigned long long)s_cmb_calls);
}

/* sub_00493190, ecx device, edx passed on, ret: the surface scale from the render target.
 * Stores as 0x0049334E..0x0049344E; 0x0380 and 0x1D7C have no consumer. */
extern void sub_00493190_gen(void);
extern void sub_00490100(void);
static uint32_t surface_width(uint32_t s)
{
    uint32_t size = GMEM32(s + 0x10);
    return size ? (size & 0xFFFu) + 1 : 1u << ((GMEM32(s + 0xC) >> 20) & 0xF);
}
static uint32_t surface_height(uint32_t s)
{
    uint32_t size = GMEM32(s + 0x10);
    return size ? ((size >> 12) & 0xFFFu) + 1 : 1u << (guest_byte(s + 0xF) & 0xF);
}
void sub_00493190(void)
{
    uint32_t dev = g_ecx, arg = g_edx, target, antialias, width, height, format;
    double sx, sy, smallest, half = fog_float(0x00586658u);

    if (DIRECT_OFF(dev)) { sub_00493190_gen(); return; }
    target = GMEM32(dev + 0x1A04);
    if (target == GMEM32(dev + 0x1A14)) {
        uint32_t from = GMEM32(dev + 0x1A18), limit;
        antialias = GMEM32(0x004A0F28u);
        sx = fog_float(dev + 0x96C);
        sy = fog_float(dev + 0x970);
        width = round_guest((double)surface_width(from) * sx + half);
        height = round_guest((double)surface_height(from) * sy + half);
        limit = surface_width(target);
        if (width >= limit) width = limit;
        limit = surface_height(target);
        if (height >= limit) height = limit;
    } else {
        antialias = GMEM32(0x004A0F2Cu);
        sx = sy = fog_float(0x005865C4u);
        sx = 1.0;
        width = surface_width(target);
        height = surface_height(target);
    }
    format = GMEM32(dev + 0x1A0C);
    GMEM32(dev + 8) &= 0xFFFF7FFFu;
    if (antialias && !(format & 0x200u)) {
        sx *= half;
        GMEM32(dev + 8) |= 0x8000u;
        width = (width + 1) >> 1;
        if (antialias == 2) {
            sy *= half;
            height = (height + 1) >> 1;
            format |= 0x2000u;
        } else {
            format |= 0x1000u;
        }
    }
    GMEM32(dev + 0x960) = float_bits(sy);
    GMEM32(dev + 0x95C) = float_bits(sx);
    GMEM32(dev + 0x954) = width;
    GMEM32(dev + 0x958) = height;
    smallest = sx < sy ? sx : sy;
    direct_token(dev, 0x004933E4u, NV097_RESOT_DIRECT_FORMAT, format);
    if (float_bits(smallest) != GMEM32(dev + 0x964)) {
        GMEM32(dev + 0x964) = float_bits(smallest);
        GMEM32(dev + 0x968) = GMEM32(0x0049EC68u + round_guest(smallest + smallest + half) * 4);
        GMEM32(0x004A0AB8u) |= 0x10Fu;
    }
    if (GMEM32(GMEM32(dev + 0x794) + 4) & 2u) {
        g_ecx = dev;
        g_esp -= 4; GMEM32(g_esp) = 0x004934D3u;
        sub_004945D0();
    }
    g_esp -= 4; GMEM32(g_esp) = arg;
    g_esp -= 4; GMEM32(g_esp) = 0x004934DDu;
    sub_00490100();
    g_esp += 4;                          /* ret */
}

/* sub_00494450(mode), ret 4: the lighting set-up. Only the constants at register 0x3C
 * (0x0049ED90, 12 words) have a consumer: the matrices 0x0840.. through 0x00495260 and
 * 0x09D0, 0x0A50 do not. */
extern void sub_00494450_gen(void);
void sub_00494450(void)
{
    uint32_t dev = D3D_DEV, mode = GMEM32(g_esp + 4), token, *to;

    if (DIRECT_OFF(dev)) { sub_00494450_gen(); return; }
    if (mode & 0x10u) GMEM32(dev + 8) |= 0x200u;
    else GMEM32(dev + 8) &= 0xFFFFFDFFu;
    mode &= 0xFFFFFFEFu;
    GMEM32(dev + 0x1928) = mode;
    if (!mode) {
        GMEM32(0x004A0AB8u) |= 0x1600u;
        to = direct_slot(13, &token);
        to[0] = 0x3C;
        for (uint32_t i = 0; i < 12; i++) to[1 + i] = GMEM32(0x0049ED90u + i * 4);
        direct_token(dev, 0x00494498u, NV097_RESOT_DIRECT_CONSTANTS, token);
    }
    g_esp += 8;
}
/* sub_0049B7D0, ret: immediate mode's end, flags and fence as 0x0049B7F5..0x0049B80B. */
extern void sub_0049B7D0_gen(void);
void sub_0049B7D0(void)
{
    uint32_t dev = D3D_DEV, flags;

    if (DIRECT_OFF(dev)) { sub_0049B7D0_gen(); return; }
    if (s_list.open) list_send(dev, 0x0049B7E3u, 1);
    else direct_token(dev, 0x0049B7E3u, NV097_RESOT_DIRECT_END, 0);
    flags = GMEM32(dev + 8);
    GMEM32(dev + 8) = flags & 0xFFFFE7FFu;
    if (flags & 0x1000u) {
        g_esp -= 4; GMEM32(g_esp) = 1;
        g_esp -= 4; GMEM32(g_esp) = 0x0049B810u;
        sub_00495740();
    }
    g_esp += 4;
}
/* sub_00491F70, esi device, ret: rotates the swap chain's surfaces and flips. NOP and 0x0110
 * go; the NOP's parameter is never 5, which is all the runtime reads there. */
extern void sub_00491F70_gen(void);
void sub_00491F70(void)
{
    uint32_t dev = g_esi, last, prev, first_addr, first_size;

    if (DIRECT_OFF(dev)) { sub_00491F70_gen(); return; }
    last = GMEM32(dev + 0x1A10);
    prev = GMEM32(dev + 0x1A10 + last * 4);
    first_addr = GMEM32(prev + 4);
    first_size = GMEM32(prev + 8);
    for (uint32_t i = last - 1; i; i--) {
        uint32_t next = GMEM32(dev + 0x1A10 + i * 4);
        GMEM32(prev + 4) = GMEM32(next + 4);
        GMEM32(prev + 8) = GMEM32(next + 8);
        prev = next;
    }
    GMEM32(prev + 4) = first_addr;
    GMEM32(prev + 8) = first_size;
    if (nv2a_direct_flip_behind()) {     /* submit up to the previous flip first */
        g_ecx = dev;
        g_esp -= 4; GMEM32(g_esp) = 0x00491FC3u;
        sub_00495620();
    }
    nv2a_direct_flip_wait();             /* at most RESOT_FLIP_AHEAD flips ahead */
    if (GMEM32(dev + 0x1A04) == GMEM32(dev + 0x1A14) || GMEM32(0x004A0EBCu) == 0x80000000u) {
        direct_token(dev, 0x00491FC3u, NV097_RESOT_DIRECT_FLIP, 1);
    } else {
        GMEM32(dev + 8) |= 0x100u;
        direct_token(dev, 0x00491FC3u, NV097_RESOT_DIRECT_FLIP, 0);
    }
    direct_token(dev, 0x00491FC3u, NV097_RESOT_DIRECT_COLOR, GMEM32(GMEM32(dev + 0x1A14) + 4));
    /* The frame's last commands go to the executor now: D3D kicked them only at its
     * next KickOff, so at the next flip the executor had only just received this one,
     * and title and executor ran frame by frame in series (a view of 84 draws: about
     * 780 fps at first, 300 once the flip limit waited every frame, 2026-11-02). */
    g_ecx = dev;
    g_esp -= 4; GMEM32(g_esp) = 0x00491FC3u;
    sub_00495620();
    g_esp += 4;
}
