/* Warrior Within retail XDK integration. See docs/WW-HOOKS.md for evidence.
 * These addresses belong to SHA-256 8747A410...64599C only.
 * Code adapted from reSOT's verified XDK wrappers. SoT's timer, movie-skip
 * and Hor+ hooks are ported below to WW routines located in this XBE (the
 * evidence is in the comments and docs/WW-HOOKS.md); no SoT address is used.
 * RECOMP_USB=1 selects original XAPI.
 */
#include <math.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "target.h"
#if defined(_MSC_VER)
#define RESOT_TLS __declspec(thread)
#else
#define RESOT_TLS __thread
#endif
#ifndef RESOT_REGS_PINNED
extern RESOT_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_esi;
#endif
extern ptrdiff_t g_xbox_mem_offset;
#ifdef RESOT_REGS_PINNED   /* reWW: the same value, kept in x26 (switch_prelude.h) */
#define g_xbox_mem_offset ((ptrdiff_t)g_pin_membase)
#endif
#define GMEM32(va) (*(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset+(uint32_t)(va)))
#define GMEM8(va) (*(volatile uint8_t *)((uintptr_t)g_xbox_mem_offset+(uint32_t)(va)))
#define GMEMF(va)  (*(volatile float *)((uintptr_t)g_xbox_mem_offset+(uint32_t)(va)))

/* ── Frame timestep (RE-WW, from RE-SoT sub_00348128_enter) ──
 *
 * WW's frame clock sub_000DA5F0 stores the previous/new calibrated
 * microsecond timestamps at 0x00952CE8 / 0x00952CE0 (0x000DA5FE,
 * 0x000DA60A, 0x000DA623). With the fixed-refresh flag 0x0091EF38 set
 * (written as 1 at 0x000148DE and 0x0001A399, among others), it computes
 * 1000000 / (int(refresh) >> 1) from the float at 0x00945674, which no
 * instruction in this XBE writes: 0x000DA674/0x000DA710 are its only
 * references. A zero refresh divides by zero, _ftol 0x0047F548 (identical
 * to SoT's 0x00348128) returns the invalid integer at its call 0x000DA6A7,
 * and the 1000-us minimum at 0x000DA75D makes a 60-fps picture advance
 * 0.06 game seconds per wall second: the same failure as SoT retail.
 *
 * At only this _ftol call, replace the invalid reciprocal with the measured
 * interval the game already captured. Valid refresh values keep the
 * original path. RESOT_RAW_RETAIL_TIMESTEP=1 restores it for comparison. */
extern RESOT_TLS double g_fp_stack[8];
extern RESOT_TLS int g_fp_top;

static void cheats_frame(void);   /* below; once a frame, on the title thread */

void sub_0047F548_enter(void)
{
    static int configured, raw;
    static unsigned reports;
    float refresh;
    uint64_t now, previous, elapsed;
    double input;
    if (GMEM32(g_esp) != 0x000DA6ACu)  /* return of the call at 0x000DA6A7 */
        return;
    cheats_frame();
    {   /* reWW combo test: RESOT_WW_REFRESH=60 gives the game the refresh it never
         * gets, so it takes its own fixed step (1e6 / (60 >> 1) = 33333 us per frame,
         * as on the Xbox) from the next frame on. */
        static int fixed = -1;
        if (fixed < 0) {
            const char *e = getenv("RESOT_WW_REFRESH");
            fixed = e && atof(e) >= 2.0;
            if (fixed) { GMEMF(0x00945674u) = (float)atof(e);
                         fprintf(stderr, "[TIME] WW refresh set to %s: the game's own fixed step\n", e); }
        }
    }
    refresh = GMEMF(0x00945674u);
    if (isfinite(refresh) && refresh >= 2.0f)
        return;
    if (!configured) {
        const char *e = getenv("RESOT_RAW_RETAIL_TIMESTEP");
        raw = e && *e && *e != '0';
        configured = 1;
    }
    now = ((uint64_t)GMEM32(0x00952CE4u) << 32) | GMEM32(0x00952CE0u);
    previous = ((uint64_t)GMEM32(0x00952CECu) << 32) | GMEM32(0x00952CE8u);
    elapsed = now >= previous ? now - previous : 0;
    input = g_fp_stack[(unsigned)g_fp_top & 7u];
    if (!reports++ || (getenv("RESOT_TIMER_DIAG") && reports % 120 == 0))
        fprintf(stderr, "[TIME] WW invalid refresh %.3f, fixed-step input %.3f;"
                        " measured interval %llu us (%s)\n", refresh, input,
                (unsigned long long)elapsed, raw ? "original conversion" : "calibrated clock");
    if (!raw)
        g_fp_stack[(unsigned)g_fp_top & 7u] = (double)elapsed;
}

/* ── Movie skip (RE-WW, from RE-SoT sub_0001E970) ──
 *
 * sub_0003DB90 is WW's Bink frame/status routine, with the same shape as
 * SoT's 0x0001E970: Bink handle 0x005BEEC4 (read at 0x0003DB94), loop flag
 * 0x0091EC98 (0x0003DB9E), frame count +8 vs current +0x10, and return 0 at
 * EOF. Its calls are the WW matches of SoT's Bink routines: BinkWait
 * 0x004D8190, BinkDoFrame 0x004D86B0, BinkCopyToBuffer 0x004D8670 and
 * BinkNextFrame 0x004D8CC0 (unique normalized matches). Its only caller,
 * 0x00031E7B, tests the loop flag at 0x00031E91 after a 0 return and then
 * runs the normal close path (0x00031EC4 calls 0x0003E2D0, which clears the
 * handle at 0x0003E37B). Space / pad A reports EOF even where the movie's
 * own skip permission forbids skipping. */
#if defined(_WIN32)
#include <windows.h>
static uint64_t bink_diag_now_us(void)
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f);
    return (uint64_t)(c.QuadPart * 1000000.0 / (double)f.QuadPart);
}
#else
#include <time.h>
static uint64_t bink_diag_now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
#endif
extern int resot_movie_skip_down(void);
extern void sub_0003DB90_gen(void);

/* reWW: movie pace. sub_0003DB90 has two branches on the byte 0x0091EE10: set,
 * it spins on BinkWait 0x004D8190 before each frame (the silent LoadIn movies:
 * 30 fps here); clear, it shows the next movie frame on every call (BinkDoFrame
 * 0x004D86B0 at 0x0003DC6F, BinkNextFrame 0x004D8CC0 at 0x0003DC7C), which the
 * Xbox called at the movie's own rate. Here it ran once per 60 Hz frame: the
 * soundtrack movies (UBISOFT logos, CINE0100.bik, rate 2997/100 at handle
 * +0x14/+0x18) played twice as fast. On that branch a call that would get ahead
 * of the wall clock since the movie's first frame returns 1 (still playing)
 * without a new frame; a slower machine never gets ahead. RESOT_MOVIE_PACE=0
 * turns it off. */
static int movie_pace_hold(void)
{
    static int on = -1;
    static uint32_t handle, shown;
    static uint64_t start_us;
    uint32_t h = GMEM32(0x005BEEC4u), rate, div;
    uint64_t now;
    double allowed;
    if (on < 0) { const char *e = getenv("RESOT_MOVIE_PACE"); on = !(e && *e == '0'); }
    if (!on || !h || GMEM8(0x0091EE10u)) { handle = 0; return 0; }
    rate = GMEM32(h + 0x14u); div = GMEM32(h + 0x18u);
    if (!rate || !div) return 0;
    now = bink_diag_now_us();
    if (h != handle) { handle = h; shown = 0; start_us = now; }
    allowed = (double)(now - start_us) * rate / ((double)div * 1e6) + 1.0;
    if (shown + 30u < allowed) { start_us = now; shown = 0; allowed = 1.0; } /* a long stall: start again */
    if ((double)shown >= allowed) return 1;
    shown++;
    return 0;
}

extern volatile uint32_t g_reww_movie_calls; /* nv2a_hw_native.inc: movie textures */
void sub_0003DB90(void)
{
    static int was_down;
    if (GMEM32(0x005BEEC4u)) g_reww_movie_calls++;
    int down = resot_movie_skip_down();
    int pressed = down && !was_down;
    was_down = down;
    /* reWW: RESOT_BINK_DIAG=1 logs how many movie frames advance per wall
     * second (Bink handle +0x10 is the current frame, +8 the frame count). */
    {
        static int diag = -1;
        static uint32_t last_frame, last_handle;
        static uint64_t last_us;
        if (diag < 0) { const char *e = getenv("RESOT_BINK_DIAG"); diag = e && *e == '1'; }
        if (diag && GMEM32(0x005BEEC4u)) {
            uint32_t h = GMEM32(0x005BEEC4u), cur = GMEM32(h + 0x10u);
            uint64_t now = bink_diag_now_us();
            if (h != last_handle) { last_handle = h; last_frame = cur; last_us = now; }
            else if (now - last_us >= 2000000u) {
                /* BinkWait 0x004D8190: elapsed ms x rate (+0x14/+0x18) x the sound
                 * track's 16.16 factor ([+0x300]+0x68) when +0x2F8 is set. */
                uint32_t snd = GMEM32(h + 0x300u);
                fprintf(stderr, "[BINK] frame %u/%u: %.1f movie frames per second; rate %u/%u,"
                                " sound %u, track %08X factor %08X\n", cur,
                        GMEM32(h + 8u), (cur - last_frame) * 1e6 / (double)(now - last_us),
                        GMEM32(h + 0x14u), GMEM32(h + 0x18u), GMEM32(h + 0x2F8u), snd,
                        snd ? GMEM32(snd + 0x68u) : 0u);
                last_frame = cur; last_us = now;
            }
        }
    }
    if (!pressed && movie_pace_hold()) {
        g_eax = 1;                       /* same picture again; movie continues */
        g_esp += 4;
        return;
    }
    if (pressed && GMEM32(0x005BEEC4u)) {
        GMEM32(0x0091EC98u) = 0;         /* looping movies must also finish */
        fprintf(stderr, "[VIDEO] skipped movie (Space / A)\n");
        g_eax = 0;
        g_esp += 4;                      /* original status routine: ret */
        return;
    }
    sub_0003DB90_gen();
}

/* ── Widescreen: Hor+ (RE-WW, from RE-SoT sub_000CD970_enter) ──
 *
 * The renderer stretches the 640-pixel picture over a wider surface
 * (RECOMP_HW_ASPECT); the projection's horizontal scale shrinks by the same
 * factor so proportions stay right and more scene shows at the sides.
 *
 * WW's sub_000C3310 builds the projection at 0x00956480 (x scale +0x00
 * stored at 0x000C3563/0x000C356D, y scale +0x14 at 0x000C3582), copies it
 * (rep movsd at 0x000C35E4) to 0x00945740 and calls sub_000C8CC0 with
 * esi = 0x009456E0, returning to 0x000C35F0. Both copies are narrowed.
 * WW's own 16:9 flag (byte 0x00945678, never written in this XBE) also
 * squeezes 2D/HUD; the host already keeps 2D at 4:3, so it stays clear. */
#define PROJ_BUILT    0x00956480u
#define PROJ_COPY     0x00945740u
#define PROJ_HOLDER   0x009456E0u
#define PROJ_RET      0x000C35F0u

static float s_widen = -1.0f;

static float widen_factor(void)
{
    if (s_widen < 0.0f) {
        const char *e = getenv("RECOMP_HW_ASPECT"), *colon;
        float aspect = 4.0f / 3.0f;
        if (e && *e) {
            aspect = (float)atof(e);
            colon = strchr(e, ':');
            if (colon && atof(colon + 1) > 0.0)
                aspect /= (float)atof(colon + 1);
        }
        s_widen = (aspect >= 4.0f / 3.0f && aspect <= 4.0f) ? aspect / (4.0f / 3.0f) : 1.0f;
        /* RESOT_NO_FOV_HOOK=1: leave the projection alone (comparison runs). */
        if (getenv("RESOT_NO_FOV_HOOK"))
            s_widen = 1.0f;
        if (s_widen > 1.0f)
            fprintf(stderr, "[BOOT] widescreen: projection widened %.4fx horizontally\n",
                    s_widen);
    }
    return s_widen;
}

void sub_000C8CC0_enter(void)
{
    if (widen_factor() > 1.0f && GMEM32(g_esp) == PROJ_RET && g_esi == PROJ_HOLDER) {
        GMEMF(PROJ_BUILT) /= s_widen;
        GMEMF(PROJ_COPY) /= s_widen;
    }
}

/* Culling planes. sub_00397AF0 is WW's CAM_Engine_ComputePlans (SoT's
 * 0x002FD810 with the 16:9 flag test added at 0x00397AFE): half field of
 * view, then the side planes from the cosine sub_0006C6C0 (returning to
 * 0x00397B38) and the sine sub_0006C710 (returning to 0x00397B5F); the
 * up/down calls return to 0x00397B7F and 0x00397B99 and keep the original
 * angle. The cosine/sine are unique normalized matches of SoT's 0x000452F0 /
 * 0x00045340. The side calls get atan(widen * tan h). */
static void widen_side_plane_angle(uint32_t ret_side)
{
    float h, *arg;

    if (widen_factor() <= 1.0f || GMEM32(g_esp) != ret_side)
        return;
    arg = (float *)((uintptr_t)g_xbox_mem_offset + g_esp + 4);
    h = *arg;
    if (h > 0.0f && h < 1.5f) {
        static int told;
        *arg = atanf(s_widen * tanf(h));
        if (!told++)
            fprintf(stderr, "[BOOT] widescreen: culling half-angle %.4f -> %.4f rad\n",
                    h, *arg);
    }
}

void sub_0006C6C0_enter(void)
{
    widen_side_plane_angle(0x00397B38u);
}

void sub_0006C710_enter(void)
{
    widen_side_plane_angle(0x00397B5Fu);
}

extern void xbox_Nv2aKick(void);
extern void xbox_Nv2aWaitClear(uint32_t va, uint32_t mask);
extern void sub_004905A0(void);

#define D3D_DEVICE_GLOBAL  0x004A0F58u   /* [dev] +0x1C28: NV register base */
#define NV_PFB_WC_FLUSH    0x00100410u
#define D3D_SYNC_FLAG      0x004A0AB0u   /* nonzero: wait for an idle GPU */

static void wait_gpu_idle(uint32_t ret)
{
    do {
        g_esp -= 4;
        GMEM32(g_esp) = ret;
        sub_004905A0();                  /* eax != 0 while PGRAPH is busy */
    } while (g_eax);
}

void sub_00495620(void)
{
    uint32_t dev = g_ecx, flags, put, regs;

    g_esp -= 4;
    GMEM32(g_esp) = g_esi;               /* push esi */
    g_esi = dev;
    flags = GMEM32(dev + 8);
    g_eax = flags;
    put = (flags & 4) ? GMEM32(dev + 0x770) : GMEM32(dev);
    g_edx = put;
    if (flags & 0x2000) {                /* 0x00495696 */
        g_eax = GMEM32(dev);
        g_ecx = 0x004A0AA0u - 0x40u;
        GMEM32(dev + 0x1C20) = g_ecx;
        g_eax &= 0x0FFFFFFFu;
        GMEM32(g_ecx + 0x40) = g_eax;
        g_edx = GMEM32(dev + 0x1C20);
        GMEM32(g_edx + 0x44) = g_eax;
        g_eax = GMEM32(dev + 0x2C) - 2;
        g_ecx = GMEM32(dev + 0x30);
        GMEM32(g_ecx) = g_eax;
        g_edx = GMEM32(dev + 0x2478);
        GMEM32(dev + 0x1DE4) = g_edx;
    } else {
        regs = GMEM32(GMEM32(D3D_DEVICE_GLOBAL) + 0x1C28);
        g_eax = regs;
        g_ecx = GMEM32(regs + NV_PFB_WC_FLUSH) | 0x10000u;
        GMEM32(regs + NV_PFB_WC_FLUSH) = g_ecx;
        xbox_Nv2aWaitClear(regs + NV_PFB_WC_FLUSH, 0x10000u);   /* 0x00495660 */
        g_ecx = GMEM32(dev + 0x1C20);
        g_edx = put & 0x0FFFFFFFu;
        GMEM32(g_ecx + 0x40) = g_edx;    /* DMA_PUT */
        xbox_Nv2aKick();
        g_eax = GMEM32(D3D_SYNC_FLAG);
        if (g_eax) {
            wait_gpu_idle(0x00495689u);
            GMEM32(dev + 8) |= 0x2000u;
        }
    }
    g_esi = GMEM32(g_esp);               /* pop esi */
    g_esp += 4;
    g_esp += 4;                          /* ret */
}

void sub_004956D0(void)
{
    uint32_t dev = g_ecx, flags, put, regs;

    flags = GMEM32(dev + 8);
    g_eax = flags;
    g_esp -= 4;
    GMEM32(g_esp) = g_esi;               /* push esi */
    put = (flags & 4) ? GMEM32(dev + 0x770) : GMEM32(dev);
    g_esi = put;
    if (!(flags & 0x2000)) {
        regs = GMEM32(GMEM32(D3D_DEVICE_GLOBAL) + 0x1C28);
        g_eax = regs;
        g_edx = GMEM32(regs + NV_PFB_WC_FLUSH) | 0x10000u;
        GMEM32(regs + NV_PFB_WC_FLUSH) = g_edx;
        xbox_Nv2aWaitClear(regs + NV_PFB_WC_FLUSH, 0x10000u);   /* 0x00495710 */
        g_ecx = GMEM32(dev + 0x1C20);
        g_esi = put & 0x0FFFFFFFu;
        GMEM32(g_ecx + 0x40) = g_esi;    /* DMA_PUT */
        xbox_Nv2aKick();
        wait_gpu_idle(0x00495735u);
    }
    g_esi = GMEM32(g_esp);               /* pop esi */
    g_esp += 4;
    g_esp += 4;                          /* ret */
}

extern uint32_t xbox_HlePadState(uint32_t port, uint8_t *out);
extern void     xbox_HlePadRumble(uint32_t port, uint16_t left, uint16_t right);

extern void sub_00543A59_gen(void);
extern void sub_00543A7B_gen(void);
extern void sub_00543AE8_gen(void);
extern void sub_00543B3E_gen(void);
extern void sub_00543B4A_gen(void);
extern void sub_00543D22_gen(void);
extern void sub_00543D95_gen(void);

#define PAD_HANDLE 0x52455330u             /* "RES0": port 0's handle */

static int usb_input(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_USB");
        on = e && *e && *e != '0';
        if (!on)
            fprintf(stderr, "[BOOT] input: XAPI pad on port 0 from keyboard, mouse,"
                            " XInput pad or joystick (no USB)\n");
    }
    return on;
}

static uint32_t stdcall_arg(int i)
{
    return GMEM32(g_esp + 4 + 4 * (uint32_t)i);
}

static void stdcall_return(uint32_t value, int nargs)
{
    g_eax = value;
    g_esp += 4 + 4 * (uint32_t)nargs;
}

/* XGetDevices */
void sub_00543A59(void)
{
    if (usb_input()) { sub_00543A59_gen(); return; }
    stdcall_return(1u, 1);                 /* a gamepad on port 0 */
}

/* XGetDeviceChanges */
void sub_00543A7B(void)
{
    uint32_t ins, rem;
    if (usb_input()) { sub_00543A7B_gen(); return; }
    ins = stdcall_arg(1);
    rem = stdcall_arg(2);
    if (ins) GMEM32(ins) = 0;              /* nothing comes or goes */
    if (rem) GMEM32(rem) = 0;
    stdcall_return(0, 3);
}

/* XInputOpen */
void sub_00543AE8(void)
{
    if (usb_input()) { sub_00543AE8_gen(); return; }
    stdcall_return(stdcall_arg(1) == 0 ? PAD_HANDLE : 0, 4);
}

/* XInputClose */
void sub_00543B3E(void)
{
    if (usb_input()) { sub_00543B3E_gen(); return; }
    stdcall_return(0, 1);
}

/* XInputGetCapabilities */
void sub_00543B4A(void)
{
    uint32_t caps, i;
    if (usb_input()) { sub_00543B4A_gen(); return; }
    caps = stdcall_arg(1);
    if (stdcall_arg(0) != PAD_HANDLE || !caps) {
        stdcall_return(1167, 2);           /* ERROR_DEVICE_NOT_CONNECTED */
        return;
    }
    /* SubType, a reserved word, the gamepad's supported controls, rumble. */
    for (i = 0; i < 25; i++)
        *(volatile uint8_t *)((uintptr_t)g_xbox_mem_offset + caps + i) = 0xFF;
    *(volatile uint8_t *)((uintptr_t)g_xbox_mem_offset + caps) = 1;   /* GC_GAMEPAD */
    *(volatile uint8_t *)((uintptr_t)g_xbox_mem_offset + caps + 1) = 0;
    *(volatile uint8_t *)((uintptr_t)g_xbox_mem_offset + caps + 2) = 0;
    stdcall_return(0, 2);
}

/* XInputGetState: the unchanged XDK argument/state layout is verified in WW. */


void sub_00543D22(void)
{
    uint32_t st;
    if (usb_input()) { sub_00543D22_gen(); return; }
    st = stdcall_arg(1);
    if (stdcall_arg(0) != PAD_HANDLE || !st) {
        stdcall_return(1167, 2);
        return;
    }
    {
        uint8_t *state=(uint8_t *)((uintptr_t)g_xbox_mem_offset+st);
        uint32_t result=xbox_HlePadState(0,state);
        {   /* reWW combo diagnosis (RESOT_PAD_TRACE=1): reads per second by caller */
            static int on = -1;
            static uint32_t rets[4], counts[4];
            static uint64_t t0;
            uint32_t ret = GMEM32(g_esp); int i;
            if (on < 0) { const char *e = getenv("RESOT_PAD_TRACE"); on = e && *e == '1'; }
            if (on) {
                uint64_t now = bink_diag_now_us();
                for (i = 0; i < 4 && rets[i] && rets[i] != ret; i++) {}
                if (i < 4) { rets[i] = ret; counts[i]++; }
                if (!t0) t0 = now;
                if (now - t0 >= 1000000u) {
                    fprintf(stderr, "[PADTRACE] XInputGetState/s: %u@%08X %u@%08X %u@%08X %u@%08X X=%u\n",
                            counts[0], rets[0], counts[1], rets[1], counts[2], rets[2], counts[3], rets[3], state[6 + 2]);
                    memset(counts, 0, sizeof counts); t0 = now;
                }
            }
        }
        stdcall_return(result,2);
    }
}

/* XInputSetState */
void sub_00543D95(void)
{
    uint32_t fb;
    if (usb_input()) { sub_00543D95_gen(); return; }
    fb = stdcall_arg(1);
    if (stdcall_arg(0) != PAD_HANDLE || !fb) {
        stdcall_return(1167, 2);
        return;
    }
    /* XINPUT_FEEDBACK: the header's dwStatus, then the rumble at +0x42. The
     * game sends again once dwStatus has left ERROR_IO_PENDING
     * so the request completes at once. */
    xbox_HlePadRumble(0, *(volatile uint16_t *)((uintptr_t)g_xbox_mem_offset + fb + 0x42),
                      *(volatile uint16_t *)((uintptr_t)g_xbox_mem_offset + fb + 0x44));
    GMEM32(fb) = 0;
    stdcall_return(997, 2);                /* ERROR_IO_PENDING, already done */
}

/* RE-WW: observed callback registered at XBE 0x000477BE in slot 0x005BF214.
 * Exact 0x00088730..0x00088765 body: keep its register writes and cdecl RET,
 * or replace the first argument and tail-jump to 0x003A53D0. That entry
 * overwrites flags with TEST EAX,EAX at 0x003A53D4 before its first branch.
 * No synthetic guest return address belongs on the tail path. */
extern void sub_003A53D0(void);
void sub_00088730(void)
{
    g_ecx = GMEM32(g_esp + 4);
    g_eax = GMEM32(g_ecx + 0x0C);
    g_eax = GMEM32(g_eax + 0x134);
    if (g_eax) goto tail;
    g_eax = GMEM32(g_ecx + 0x18);
    if (!g_eax) goto done;
    g_eax = GMEM32(g_eax + 0x14);
    if (!g_eax) goto done;
    g_eax = GMEM32(g_eax);
    if (!g_eax) goto done;
    g_eax = GMEM32(g_eax + 4);
    if (!g_eax) goto done;
tail:
    GMEM32(g_esp + 4) = g_eax;  /* 0x0008875C */
    sub_003A53D0();             /* 0x00088760: JMP, not CALL */
    return;
done:
    g_esp += 4;                /* 0x00088765: RET, caller owns arguments */
}

/* ── Movie pace (RE-WW) ──
 * BinkWait 0x004D8190 (stdcall, the BINK handle; 1 = not yet, 0 = show the next
 * frame), called from sub_0003DB90 above. Movies with a soundtrack (+0x2F8 set:
 * UBISOFT logos, CINE0100.bik) take their clock from the sound track and here
 * advanced every displayed frame: ~60 movie frames a second in Ryujinx, twice
 * their 29.97 (+0x14 / +0x18). Silent ones (LoadIn) keep 30. This holds a frame
 * that would get ahead of the wall clock since the movie's first frame; a
 * slower machine never reaches the limit, and the sound itself is untouched.
 * Found later: sub_0003DB90 only calls BinkWait when 0x0091EE10 is set (it
 * spins on it, and those movies were right); the soundtrack movies take the
 * other branch, one movie frame per call. The pacing that fixes them is in
 * movie_pace_hold() above. This copy stays as a test (RESOT_MOVIE_PACE=2). */
extern void sub_004D8190_gen(void);

void sub_004D8190(void)
{
    static int on = -1;
    static uint32_t handle, shown;
    static uint64_t start_us;
    uint32_t h = GMEM32(g_esp + 4u);
    if (on < 0) { const char *e = getenv("RESOT_MOVIE_PACE"); on = e && *e == '2'; }
    sub_004D8190_gen();
    if (!on || !h || g_eax != 0) return;
    {
        uint32_t rate = GMEM32(h + 0x14u), div = GMEM32(h + 0x18u);
        uint64_t now = bink_diag_now_us();
        double allowed;
        if (h != handle) { handle = h; shown = 0; start_us = now; }
        if (!rate || !div) return;
        allowed = (double)(now - start_us) * rate / ((double)div * 1e6) + 1.0;
        if (shown + 30u < allowed) { /* far behind (a load, a pause): start again */
            start_us = now; shown = 0; allowed = 1.0;
        }
        if ((double)shown >= allowed) { g_eax = 1; return; } /* not yet */
        shown++;
    }
}

/* ── fabs (MSVC CRT, 0x00480326) ── RE-WW speed, Switch run 48.
 *
 * The title's out-of-line fabs: _ctrlfp(0x133F, 0xFFFF) (0x004847A8), a test
 * of the argument's exponent (word at [ebp+0Eh] & 7FF0h), then for a finite
 * argument the double with its sign bit cleared (stored at [ebp-8], fld) and
 * _ctrlfp(old, 0xFFFF) back. Console run 2: this routine and its two
 * _ctrlfp calls were 3.2% of the title thread (callers in the animation and
 * collision code, sub_000B4240 among them).
 *
 * The finite path is done here with every guest-visible result of the
 * original: st(0) = |x| pushed, the control word unchanged (set to 0x133F
 * and back), eax = 0x133F (the second _ctrlfp's return: the word it
 * replaced, sign-extended), ecx = 0xFFFF (the last argument popped),
 * edx/ebx/esi/edi as on entry, g_ebp/g_seh_ebp = the second _ctrlfp's frame
 * (entry esp - 36: fabs's ebp at esp - 4, then 7 dwords pushed and the
 * callee's own ebp), ret (esp + 4). Only the dead stack bytes below esp are
 * not written. NaN and infinity (exponent all ones) take the original body,
 * which goes through _sptype/_handle_qnan. RESOT_HLE_FABS=0: always it. */
extern RESOT_TLS uint32_t g_ebp, g_seh_ebp;
extern void sub_00480326_gen(void);

void sub_00480326(void)
{
    static int on = -1;
    uint32_t esp = g_esp, lo, hi;
    uint64_t bits;
    double v;
    if (__builtin_expect(on < 0, 0)) { const char *e = getenv("RESOT_HLE_FABS"); on = !(e && *e == '0'); }
    lo = GMEM32(esp + 4u);
    hi = GMEM32(esp + 8u);
    if (!on || ((hi >> 16) & 0x7FF0u) == 0x7FF0u) { sub_00480326_gen(); return; }
    bits = (uint64_t)(hi & 0x7FFFFFFFu) << 32 | lo;
    memcpy(&v, &bits, sizeof v);
    g_fp_top = (int)(((unsigned)g_fp_top + 7u) & 7u);
    g_fp_stack[g_fp_top] = v;
    g_eax = 0x133Fu;
    g_ecx = 0xFFFFu;
    g_ebp = g_seh_ebp = esp - 36u;
    g_esp = esp + 4u;
}

/* ── Infinite health / infinite sand (reWW, Switch settings menu) ──
 *
 * The Prince is the object with key 0x0E00027F in the loaded-object table at
 * 0x005F4398 (256 buckets of { sorted (key, address) pairs, count }; the
 * game's own lookups of him: 0x00322A23, and 0x000DA2F0 is the search). From
 * the object: +0x18 its extension, +4 of that the AI instance, +0x48 of that
 * his variables, and the instance's first word is his AI model.
 * Variables, from memory snapshots of two levels (2026-12-20): the ship fight
 * gave +0x90 and +0xAC 95, 81, 71, 41, 15, 1 beside the HUD's life ring, with
 * +0xB0 = 100, the full ring; +0xD4 went 2, 1, 0 over two uses of the sand in
 * the hall and 0, 2, 2, 3, 3, 3 in the fight, as the HUD's dots; +0xEC was 3.
 * The model's first block describes the variables: 0x1A8 bytes, 0x55 entries,
 * 0x68. Only the Prince's had those numbers, so anything else is left alone.
 * Those are copies: the game refreshes them every frame from the universe's
 * own variables (writing only the copies made the life ring flicker while the
 * real health went on falling). The universe is the AI instance with key
 * 0xCC000427 in the same table, its variables at +0x48: health +0x1F4, sand
 * tanks +0xA94, equal to the copies in every snapshot. These are written.
 * Health is not raised from 0: a life that has ended stays ended. */
#if defined(__SWITCH__)
extern int resot_game_infinite_health(void);
extern int resot_game_infinite_sand(void);
extern int guest_vmem_accessible(uint32_t address, uint32_t bytes);
static int cheat_word(uint32_t va, uint32_t *out)
{
    if ((va & 3u) || va < 0x10000u) return 0;
    if (va >= 0x04000000u && !guest_vmem_accessible(va, 4)) return 0;
    *out = GMEM32(va);
    return 1;
}
static uint32_t cheat_loaded(uint32_t key)
{
    uint32_t bucket = 0x005F4398u + (((key >> 8) + key) & 0xFFu) * 16u, pairs, count, lo = 0, hi, k, obj;
    if (!cheat_word(bucket, &pairs) || !cheat_word(bucket + 4u, &count) || !pairs || count > 0x100000u) return 0;
    for (hi = count; lo < hi;) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (!cheat_word(pairs + mid * 8u, &k)) return 0;
        if (k == key) return cheat_word(pairs + mid * 8u + 4u, &obj) && obj != 0xFFFFFFFFu ? obj : 0;
        if (key < k) hi = mid; else lo = mid + 1u;
    }
    return 0;
}
/* His variables, or 0 while no level is loaded. */
static uint32_t cheat_prince_vars(void)
{
    static uint32_t said;
    uint32_t obj = cheat_loaded(0x0E00027Fu), ext, inst, model, info, bytes, n1, n2, vars, last;
    if (!obj || !cheat_word(obj + 0x18u, &ext) || !cheat_word(ext + 4u, &inst) ||
        !cheat_word(inst, &model) || !cheat_word(model, &info) || !cheat_word(info + 4u, &bytes) ||
        !cheat_word(info + 12u, &n1) || !cheat_word(info + 16u, &n2) ||
        !cheat_word(inst + 0x48u, &vars) || !cheat_word(vars, &last) || !cheat_word(vars + 0x1A4u, &last))
        return 0;
    if (bytes != 0x1A8u || n1 != 0x55u || n2 != 0x68u) {
        if (said != model) {
            said = model;
            fprintf(stderr, "[CHEATS] the Prince has other variables here (%X %X %X): left alone\n", bytes, n1, n2);
        }
        return 0;
    }
    return vars;
}
static void cheats_frame(void)
{
    static uint32_t sand_vars, sand_best, n_health, n_sand;
    int health = resot_game_infinite_health(), sand = resot_game_infinite_sand();
    uint32_t vars, inst, uni, a, now;
    static int said = -1;
    if (said != health * 2 + sand) {
        said = health * 2 + sand;
        fprintf(stderr, "[CHEATS] infinite health %s, infinite sand %s\n", health ? "on" : "off", sand ? "on" : "off");
    }
    if (!health && !sand) { sand_vars = 0; return; }
    vars = cheat_prince_vars();
    if (!vars) return;
    inst = cheat_loaded(0xCC000427u);
    if (!inst || !cheat_word(inst + 0x48u, &uni) || !cheat_word(uni + 0x1F4u, &a) || !cheat_word(uni + 0xA94u, &now)) return;
    if (health) {
        uint32_t full = GMEM32(vars + 0xB0u);
        if (full >= 1u && full <= 1000u && a && a < full) {
            GMEM32(uni + 0x1F4u) = full;
            if (n_health++ < 8u) fprintf(stderr, "[CHEATS] health %u -> %u (%u)\n", a, full, n_health);
        }
    }
    if (sand) {
        uint32_t room = GMEM32(vars + 0xECu);
        if (vars != sand_vars) { sand_vars = vars; sand_best = 0; }
        if (room <= 10u && room > sand_best) sand_best = room;   /* 0 while a level starts */
        if (now <= 10u) {
            if (now > sand_best) sand_best = now;
            if (now < sand_best) {
                GMEM32(uni + 0xA94u) = sand_best;
                if (n_sand++ < 8u) fprintf(stderr, "[CHEATS] sand tanks %u -> %u (%u)\n", now, sand_best, n_sand);
            }
        }
    }
}
#else
static void cheats_frame(void) {}
#endif

/* reWW combo diagnosis: RESOT_PAD_TRACE=1 counts the calls of the per-frame
 * input update sub_000D5C70 by caller (return address) and prints them with the
 * X button's held / just-pressed words (0x5E33A8 / 0x5E33CC + 2*4) whenever
 * they change, so a press the update overwrites before the game reads it
 * shows up as a just-pressed lasting zero frames. */
extern void sub_000D5C70_gen(void);
void sub_000D5C70(void)
{
    static int on = -1;
    static uint32_t ret_a, ret_b, n_a, n_b, n_other, last_held, last_just;
    static uint64_t t0;
    uint32_t ret, held, just;
    if (__builtin_expect(on < 0, 0)) { const char *e = getenv("RESOT_PAD_TRACE"); on = e && *e == '1'; }
    if (!on) { sub_000D5C70_gen(); return; }
    ret = GMEM32(g_esp);
    if (!ret_a || ret == ret_a) { ret_a = ret; n_a++; }
    else if (!ret_b || ret == ret_b) { ret_b = ret; n_b++; }
    else n_other++;
    sub_000D5C70_gen();
    held = GMEM32(0x5E33A8u + 8u); just = GMEM32(0x5E33CCu + 8u);
    if (held != last_held || just != last_just) {
        fprintf(stderr, "[PADTRACE] X held %u just %u (call from 0x%08X)\n", held, just, ret);
        last_held = held; last_just = just;
    }
    {
        uint64_t now = bink_diag_now_us();
        if (!t0) t0 = now;
        if (now - t0 >= 1000000u) {
            fprintf(stderr, "[PADTRACE] input updates/s: %u from 0x%08X, %u from 0x%08X, %u other\n",
                    n_a, ret_a, n_b, ret_b, n_other);
            n_a = n_b = n_other = 0; t0 = now;
        }
    }
}

/* ── Native viewport/scale routine (reWW frame-rate work, 2026-12-14) ──
 *
 * sub_00492330 (Direct3D, 72 x86 instructions, cdecl-like ret 8; ~1% of the
 * title thread in console run 8). Lifted, its x87 values went through the
 * thread-local x87 stack at every branch (~6 KB of code). This is the same
 * arithmetic, operation for operation, with the precision control applied
 * after each one like the lifted code (RECOMP_FP_PC), and every guest-visible
 * result of the original: both 16-byte outputs written in the original order,
 * the four float temporaries in the dead stack area below esp, eax = the
 * second output, ecx = 0, edx = the bits of the third value it wrote there,
 * esp = entry + 12 (ret 8), the x87 stack depth unchanged.
 * Device = [0x004A0F58]; it reads the device's integer sizes at +0xEE0..+0xEEC
 * (as unsigned: fild, then +2^32 from [0x586644] when negative), the scales at
 * +0x948/+0x95C/+0x960, the offsets at +0xEF0..+0xEFC, the flag word at +8 and
 * [0x004A0F20]. RESOT_HLE_VIEWPORT=0: the lifted body. */
extern RESOT_TLS uint16_t g_fp_control_word;
extern void sub_00492330_gen(void);

static inline double hle_pc(double x)
{
    if (g_fp_control_word & 0x300u)
        return x;
    {
        double ax = fabs(x);
        int e;
        if ((ax <= 3.4028234663852886e38 && ax >= 1.1754943508222875e-38) || ax == 0.0 || x != x || ax == INFINITY)
            return (double)(float)x;
        x = frexp(x, &e);
        return ldexp((double)(float)x, e);
    }
}

static inline double hle_fild_u(uint32_t v)
{
    double r = (double)(int32_t)v;
    if ((int32_t)v < 0)
        r = hle_pc(r + (double)GMEMF(0x00586644u));
    return r;
}

static inline uint32_t hle_fbits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

void sub_00492330(void)
{
    static int on = -1;
    uint32_t esp, dev, o1, o2, ec, ed, ee, ef;
    double a, b, c, d, e, f;
    float cf, df, ef_, ff;
    if (__builtin_expect(on < 0, 0)) { const char *s = getenv("RESOT_HLE_VIEWPORT"); on = !(s && *s == '0'); }
    if (!on) { sub_00492330_gen(); return; }
    esp = g_esp;
    dev = GMEM32(0x004A0F58u);
    a = hle_fild_u(GMEM32(dev + 0xEE0u));
    a = hle_pc(a * (double)GMEMF(dev + 0x95Cu));
    a = hle_pc(a + (double)GMEMF(dev + 0xEF8u));
    b = hle_fild_u(GMEM32(dev + 0xEE4u));
    b = hle_pc(b * (double)GMEMF(dev + 0x960u));
    b = hle_pc(b + (double)GMEMF(dev + 0xEFCu));
    if ((GMEM32(dev + 8u) & 0x8000u) && GMEM32(0x004A0F20u) != 0) {
        a = hle_pc(a - (double)GMEMF(0x00586658u));
        b = hle_pc(b - (double)GMEMF(0x00586658u));
    }
    ec = GMEM32(dev + 0xEE8u);
    c = hle_fild_u(ec);
    c = hle_pc(c * (double)GMEMF(dev + 0x95Cu));
    ed = GMEM32(dev + 0xEECu);
    c = hle_pc(c * (double)GMEMF(0x00586658u));
    cf = (float)c;
    d = hle_fild_u(ed);
    d = hle_pc(d * (double)GMEMF(dev + 0x960u));
    d = hle_pc(d * (double)GMEMF(0x00586714u));
    df = (float)d;
    e = (double)GMEMF(dev + 0xEF4u);
    e = hle_pc(e - (double)GMEMF(dev + 0xEF0u));
    e = hle_pc(e * (double)GMEMF(dev + 0x948u));
    ef_ = (float)e;
    f = (double)GMEMF(dev + 0xEF0u);
    f = hle_pc(f * (double)GMEMF(dev + 0x948u));
    ff = (float)f;
    /* the temporaries at entry esp - 0x10 .. - 4 */
    GMEM32(esp - 0x10u) = hle_fbits(cf);
    GMEM32(esp - 0x0Cu) = hle_fbits(df);
    GMEM32(esp - 0x04u) = hle_fbits(ef_);
    o1 = GMEM32(esp + 4u);
    GMEM32(o1 + 0xCu) = 0;
    GMEM32(esp - 0x08u) = hle_fbits(ff);
    GMEM32(o1 + 8u) = hle_fbits(ff);
    GMEMF(o1) = (float)hle_pc((double)cf + a);
    GMEMF(o1 + 4u) = (float)hle_pc(-(double)df + b);
    o2 = GMEM32(esp + 8u);
    GMEM32(o2 + 4u) = hle_fbits(df);
    ee = hle_fbits(ef_);
    GMEM32(o2 + 8u) = ee;
    GMEM32(o2 + 0xCu) = 0;
    GMEMF(o2) = cf;
    g_eax = o2;
    g_ecx = 0;
    g_edx = ee;
    g_esp = esp + 12u;
}

/* reWW diag (console run 11: the mast lantern's halo flickers purple/cyan/blue/white).
 * sub_0049AD90 is Direct3D's SetPixelShaderConstant(register, float4 *data, count):
 * it clamps each float to 0..1 and packs it into the combiner constant. The halo's
 * c0 arrives with a random red, green 0.27..1 and blue/alpha at 1 every frame.
 * RESOT_HALO_LOG=1 logs, for such constants, the call site, its caller's return
 * address and the raw floats (300 lines at most). Off: a plain pass-through. */
extern void sub_0049AD90_gen(void);
void sub_0049AD90(void)
{
    static int on = -1;
    static unsigned lines;
    if (__builtin_expect(on < 0, 0)) { const char *e = getenv("RESOT_HALO_LOG"); on = e && *e == '1'; }
    if (on && lines < 300) {
        uint32_t ret = GMEM32(g_esp), reg = GMEM32(g_esp + 4u), p = GMEM32(g_esp + 8u), cnt = GMEM32(g_esp + 12u), i;
        for (i = 0; i < cnt && i < 4; i++) {
            float r = GMEMF(p + 16u * i), g = GMEMF(p + 16u * i + 4u), b = GMEMF(p + 16u * i + 8u), a = GMEMF(p + 16u * i + 12u);
            if (!(b >= 0.999f && a >= 0.999f && r > 0.01f && r < 0.99f)) continue;
            lines++;
            fprintf(stderr, "[HALOC] ret %08X caller-ret %08X reg %u+%u/%u data %08X: %g %g %g %g (%08X %08X %08X %08X)\n",
                    ret, (g_ebp + 4u) - 0x1000u < 0x03FFF000u ? GMEM32(g_ebp + 4u) : 0xDEADDEADu, reg, i, cnt, p, r, g, b, a,
                    GMEM32(p + 16u * i), GMEM32(p + 16u * i + 4u), GMEM32(p + 16u * i + 8u), GMEM32(p + 16u * i + 12u));
        }
    }
    sub_0049AD90_gen();
}

/* reWW: camera Rotation reads the modern way (console report 2026-12-18).
 * WW's Camera options hold Free Look at settings+0xE and Rotation at +0xF
 * (settings object 0x0091F28C, 1 = Normal, 0 = Inverted; defaults all 1 in
 * sub_0001B340). sub_0001B3F0 hands both to the camera (event 0x7D0 Free Look,
 * 0x7D1 Rotation). Measured in Ryujinx (frame shifts): with Rotation Normal a
 * push right swings the third-person camera so the view turns LEFT (the old
 * orbit style, which feels inverted today); with Inverted it turns right.
 * Up/down and Free Look already move the modern way. So the camera is handed
 * the opposite Rotation: Normal (the default) turns the view with the stick.
 * The stored option is put back at once, so the menu and the save keep the
 * game's own value. The game reloads the options from the save at story
 * events (sub_0001B590, bits 2/3 of the packed word), which used to drop a
 * menu change back to the inverted-feeling default; that default is now the
 * modern one. RESOT_CAMERA_CLASSIC=1 keeps the original behaviour. */
extern void sub_0001B3F0_gen(void);
void sub_0001B3F0(void)
{
    static int classic = -1;
    uint8_t rot;
    if (classic < 0) { const char *e = getenv("RESOT_CAMERA_CLASSIC"); classic = e && *e == '1'; }
    rot = GMEM8(0x0091F29Bu);
    if (classic || rot > 1) { sub_0001B3F0_gen(); return; }
    GMEM8(0x0091F29Bu) = (uint8_t)!rot;
    sub_0001B3F0_gen();
    GMEM8(0x0091F29Bu) = rot;
}

/* reWW (speed: movies ~24 fps on the console, console run 4 / profile 1: Bink's
 * YUV->RGB row converter sub_004E4510 was 35-46% of the title thread while a movie
 * plays). The game's routine is MMX: per 4 pixels a movd of 4 Y bytes, two U and
 * two V bytes indexing four tables of word pairs (B from U at 0x96A188, G from U at
 * 0x96A988 plus V at 0x96A588, R from V at 0x96AD88), Y' = pmulhw(psubusw(Y, c0)
 * << 2, c1), each channel + Y' then clamped by paddsw/psubusw c2, packed
 * B | G << 8 | R << 16. It converts two rows that share the U/V rows (pointers and
 * row ends in 0x969160..0x969174; stdcall, one argument = 4-pixel groups). Lifted,
 * every MMX op is a loop over a union: here the same integer steps run on NEON
 * vectors (bit-exact: same saturations and wrap-arounds). RESOT_BINK_CHECK=1 runs
 * the game's routine as well and counts pixels that differ; RESOT_BINK_NATIVE=0
 * keeps the game's routine. */
extern void sub_004E4510_gen(void);
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
static inline uint32_t reww_bink_ld32(const uint8_t *m, uint32_t va)
{
    uint32_t v; memcpy(&v, m + va, 4); return v;
}
static inline uint64_t reww_bink_pair(const uint8_t *m, uint32_t table, uint32_t a, uint32_t b)
{
    return (uint64_t)reww_bink_ld32(m, table + a * 4u) | ((uint64_t)reww_bink_ld32(m, table + b * 4u) << 32);
}
/* One row: n groups as the game loops them (do .. while dst < end, 32-bit). */
static void reww_bink_row(uint8_t *out_host, uint32_t dst, uint32_t end, uint32_t *py, uint32_t *pu, uint32_t *pv,
                          uint64_t c0, uint64_t c1, uint64_t c2)
{
    uint32_t y = *py, u = *pu, v = *pv;
    const uint8_t *m = (const uint8_t *)(uintptr_t)g_xbox_mem_offset;
    do {
        uint32_t yb = reww_bink_ld32(m, y);
        uint32_t u0 = m[u], u1 = m[u + 1u], v0 = m[v], v1 = m[v + 1u];
        uint64_t tb = reww_bink_pair(m, 0x0096A188u, u0, u1);
        uint64_t tg1 = reww_bink_pair(m, 0x0096A988u, u0, u1);
        uint64_t tg2 = reww_bink_pair(m, 0x0096A588u, v0, v1);
        uint64_t tr = reww_bink_pair(m, 0x0096AD88u, v0, v1);
        uint8_t *o = out_host ? out_host : (uint8_t *)(uintptr_t)(m + dst);
#if defined(__aarch64__)
        uint16x4_t yw = vget_low_u16(vmovl_u8(vcreate_u8((uint64_t)yb)));
        yw = vqsub_u16(yw, vcreate_u16(c0));
        yw = vshl_n_u16(yw, 2);
        int16x4_t ys = vshrn_n_s32(vmull_s16(vreinterpret_s16_u16(yw), vcreate_s16(c1)), 16);
        int16x4_t k = vcreate_s16(c2);
        uint16x4_t ku = vcreate_u16(c2);
        int16x4_t b = vadd_s16(vcreate_s16(tb), ys);
        int16x4_t g = vadd_s16(vadd_s16(vcreate_s16(tg1), vcreate_s16(tg2)), ys);
        int16x4_t r = vadd_s16(vcreate_s16(tr), ys);
        uint16x4_t bu = vqsub_u16(vreinterpret_u16_s16(vqadd_s16(b, k)), ku);
        uint16x4_t gu = vqsub_u16(vreinterpret_u16_s16(vqadd_s16(g, k)), ku);
        uint16x4_t ru = vqsub_u16(vreinterpret_u16_s16(vqadd_s16(r, k)), ku);
        uint32x4_t px = vorrq_u32(vorrq_u32(vmovl_u16(bu), vshlq_n_u32(vmovl_u16(gu), 8)), vshlq_n_u32(vmovl_u16(ru), 16));
        vst1q_u8(o, vreinterpretq_u8_u32(px));
#else
        for (int i = 0; i < 4; i++) {
            int32_t yy = (int32_t)((yb >> (8 * i)) & 0xFFu) - (int32_t)((c0 >> (16 * i)) & 0xFFFFu);
            uint16_t yu = (uint16_t)((yy < 0 ? 0 : yy) << 2);
            int16_t ys = (int16_t)(((int32_t)(int16_t)yu * (int16_t)(c1 >> (16 * i))) >> 16);
            int16_t kk = (int16_t)(c2 >> (16 * i));
            int16_t ch[3] = { (int16_t)((uint16_t)(tb >> (16 * i)) + (uint16_t)ys),
                              (int16_t)((uint16_t)(tg1 >> (16 * i)) + (uint16_t)(tg2 >> (16 * i)) + (uint16_t)ys),
                              (int16_t)((uint16_t)(tr >> (16 * i)) + (uint16_t)ys) };
            uint32_t pix = 0;
            for (int c = 0; c < 3; c++) {
                int32_t s = ch[c] + kk; int16_t sat = (int16_t)(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
                int32_t d = (int32_t)(uint16_t)sat - (int32_t)(uint16_t)kk;
                pix |= (uint32_t)(d < 0 ? 0 : d) << (8 * c);
            }
            memcpy(o + 4 * i, &pix, 4);
        }
#endif
        if (out_host) out_host += 16;
        y += 4u; u += 2u; v += 2u; dst += 16u;
    } while (dst < end);
    *py = y; *pu = u; *pv = v;
}
static uint64_t g_reww_bink_calls, g_reww_bink_bad;
static void reww_bink_convert(void);
void sub_004E4510(void)
{   /* reWW diag: RESOT_BINK_TIME=1 logs the routine's time per call (either path) */
    static int timed = -1; static uint64_t ns, calls;
    struct timespec a, b;
    if (timed < 0) { const char *e = getenv("RESOT_BINK_TIME"); timed = e && *e == '1'; }
    if (!timed) { reww_bink_convert(); return; }
    clock_gettime(CLOCK_MONOTONIC, &a);
    reww_bink_convert();
    clock_gettime(CLOCK_MONOTONIC, &b);
    ns += (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec));
    if (++calls % 20000u == 0) {
        fprintf(stderr, "[RE-WW] Bink conversion: %.2f us per call over the last 20000\n", ns / 20000.0 / 1000.0);
        ns = 0;
    }
}
static void reww_bink_convert(void)
{
    static int native = -1, check = -1;
    uint32_t arg, d1, d2, e1, e2, y1, y2, u, v, ua, va;
    uint64_t c0, c1, c2;
    if (native < 0) {
        const char *e = getenv("RESOT_BINK_NATIVE"); native = !(e && *e == '0');
        e = getenv("RESOT_BINK_CHECK"); check = e && *e == '1';
        fprintf(stderr, "[RE-WW] Bink colour conversion: %s%s\n", native ? "native NEON" : "game's routine",
                native && check ? " (checked against the game's routine)" : "");
    }
    if (!native) { sub_004E4510_gen(); return; }
    arg = GMEM32(g_esp + 4u);
    d1 = GMEM32(0x00969160u); d2 = GMEM32(0x00969164u);
    y1 = GMEM32(0x00969168u); y2 = GMEM32(0x0096916Cu);
    u = GMEM32(0x00969170u); v = GMEM32(0x00969174u);
    c0 = (uint64_t)GMEM32(0x00596928u) | ((uint64_t)GMEM32(0x0059692Cu) << 32);
    c1 = (uint64_t)GMEM32(0x00596930u) | ((uint64_t)GMEM32(0x00596934u) << 32);
    c2 = (uint64_t)GMEM32(0x00596938u) | ((uint64_t)GMEM32(0x0059693Cu) << 32);
    e1 = d1 + (arg << 4); e2 = d2 + (arg << 4);
    g_reww_bink_calls++;
    if (check) {
        /* both rows into host memory, then the game's routine for real; compare */
        uint32_t n1 = 0, n2 = 0, bad = 0, i;
        static uint8_t *buf; static uint32_t cap;
        { uint32_t t = d1; do { n1++; t += 16u; } while (t < e1); t = d2; do { n2++; t += 16u; } while (t < e2); }
        if (cap < (n1 + n2) * 16u) { free(buf); cap = (n1 + n2) * 16u; buf = (uint8_t *)malloc(cap); }
        if (!buf) { sub_004E4510_gen(); return; }
        { uint32_t yy1 = y1, yy2 = y2, uu = u, vv = v, uu2 = u, vv2 = v;
          reww_bink_row(buf, d1, e1, &yy1, &uu, &vv, c0, c1, c2);
          reww_bink_row(buf + n1 * 16u, d2, e2, &yy2, &uu2, &vv2, c0, c1, c2);
          sub_004E4510_gen();
          for (i = 0; i < n1 * 16u; i++) bad += buf[i] != GMEM8(d1 + i);
          for (i = 0; i < n2 * 16u; i++) bad += buf[n1 * 16u + i] != GMEM8(d2 + i);
          if (GMEM32(0x00969168u) != yy1 || GMEM32(0x0096916Cu) != yy2 || GMEM32(0x00969170u) != uu2 ||
              GMEM32(0x00969174u) != vv2 || GMEM32(0x00969160u) != e1 || GMEM32(0x00969164u) != e2) bad += 1000000u;
        }
        g_reww_bink_bad += bad;
        if ((bad && g_reww_bink_bad == bad) || (g_reww_bink_calls % 20000u) == 0)
            fprintf(stderr, "[RE-WW] Bink check: %llu calls, %llu bytes differ (this call %u, %u groups)\n",
                    (unsigned long long)g_reww_bink_calls, (unsigned long long)g_reww_bink_bad, bad, arg);
        return;
    }
    ua = u; va = v;
    GMEM32(0x00969160u) = e1;
    reww_bink_row(NULL, d1, e1, &y1, &ua, &va, c0, c1, c2);
    GMEM32(0x00969168u) = y1;
    GMEM32(0x00969164u) = e2;
    reww_bink_row(NULL, d2, e2, &y2, &u, &v, c0, c1, c2);
    GMEM32(0x0096916Cu) = y2; GMEM32(0x00969170u) = u; GMEM32(0x00969174u) = v;
    g_eax = e2; g_edx = y2;           /* as the routine leaves them (ebx/ebp/esi/edi restored) */
    g_esp += 8u;                      /* ret 4 */
}

/* ── Vertex programs the game makes itself (shader preparation) ──
 *
 * Every world effect is named by a 64-bit settings number. The startup code
 * 0x00028980 loads the ready-made programs of D:\\shaders.bin into a map
 * (sub_000BE610, manager 0x009453B8 in edi); drawing asks for one with
 * sub_000BEB10(lo, hi), esi = manager. A number the file lacks is written as
 * shader text and assembled right there, in the middle of the frame
 * (sub_000BE710; its CreateVertexShader returns to 0x000BEACC), and the renderer
 * then has to compile it too: a visible stutter. Two further programs are
 * assembled at startup (return addresses 0x000BF32F and 0x000BF43E).
 *
 * - Each program Direct3D creates outside the file goes to the preparation
 *   thread at once (port/switch/src/prepare_switch.c).
 * - Numbers the file lacked are kept in shadercache/vertexids.txt; the game is
 *   asked for them right after it has loaded the file, before anything is drawn. */
#if defined(__SWITCH__)
extern void resot_nx_vertex_created(const uint32_t *func);
extern void sub_00493F80_gen(void);
extern void sub_000BE610_gen(void);
extern void sub_000BEB10(void);
static const uint32_t s_known_ids[][2] = {
#include "vertex_ids.inc"
};
static uint32_t s_made_ids[256][2];
static unsigned s_made_id_count;
static int s_asking;

static int made_before(uint32_t lo, uint32_t hi)
{
    for (unsigned i = 0; i < s_made_id_count; i++)
        if (s_made_ids[i][0] == lo && s_made_ids[i][1] == hi) return 1;
    if (s_made_id_count < 256) { s_made_ids[s_made_id_count][0] = lo; s_made_ids[s_made_id_count++][1] = hi; }
    return 0;
}

/* CreateVertexShader(declaration, function, handle, usage) */
void sub_00493F80(void)
{
    uint32_t esp = g_esp, ret = GMEM32(esp), func = GMEM32(esp + 8u);
    if (ret != 0x000BE689u && func) {
        resot_nx_vertex_created((const uint32_t *)&GMEM32(func));
        if (ret == 0x000BEACCu) {               /* sub_000BE710's frame: the number is its 2nd and 3rd argument */
            uint32_t lo = GMEM32(esp + 20u + 0x7Cu), hi = GMEM32(esp + 20u + 0x80u);
            if (!made_before(lo, hi) && !s_asking) {
                FILE *f = fopen("shadercache/vertexids.txt", "a");
                if (f) { fprintf(f, "i1 %08x %08x\n", lo, hi); fclose(f); }
                fprintf(stderr, "[PREPARE] vertex program %08x %08x is not in shaders.bin: made while playing\n", lo, hi);
            }
        }
    }
    sub_00493F80_gen();
}

static void ask_for(uint32_t lo, uint32_t hi)
{
    uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx, esi = g_esi, esp = g_esp;
    for (unsigned i = 0; i < s_made_id_count; i++)
        if (s_made_ids[i][0] == lo && s_made_ids[i][1] == hi) return;
    GMEM32(esp - 4u) = hi;
    GMEM32(esp - 8u) = lo;
    GMEM32(esp - 12u) = 0x00028CA1u;
    g_esp = esp - 12u;
    g_esi = 0x009453B8u;
    sub_000BEB10();
    g_eax = eax; g_ecx = ecx; g_edx = edx; g_esi = esi; g_esp = esp;
}

void sub_000BE610(void)
{
    char line[80];
    unsigned asked = 0, lo, hi;
    FILE *f;
    sub_000BE610_gen();
    s_asking = 1;
    for (unsigned i = 0; i < sizeof s_known_ids / sizeof s_known_ids[0]; i++, asked++)
        ask_for(s_known_ids[i][0], s_known_ids[i][1]);
    f = fopen("shadercache/vertexids.txt", "r");
    if (f) {
        while (fgets(line, sizeof line, f))
            if (sscanf(line, "i1 %x %x", &lo, &hi) == 2) { ask_for(lo, hi); asked++; }
        fclose(f);
    }
    s_asking = 0;
    fprintf(stderr, "[PREPARE] asked the game for %u vertex programs its file lacks; it made %u\n", asked, s_made_id_count);
}
#endif

/* RESOT_XMM_TRAP builds (tools/xmmlive.py): a lifted function used an xmm value that the
 * analysis calls dead. Never referenced in normal builds. */
void rl_xmm_trap(const char *fn, uint32_t bits)
{
    static const char *seen[256];
    static unsigned n, total;
    total++;
    for (unsigned i = 0; i < n; i++) if (seen[i] == fn) return;
    if (n < 256) seen[n++] = fn;
    fprintf(stderr, "[XMMTRAP] %s used a dropped value (%08X), %u uses so far\n", fn, bits, total);
}

/* RECOMP_FP_PC's uncommon results (tools/localize_regs.py, rl_round24). */
double rl_round24_slow(double x)
{
    int e;
    double ax = fabs(x);
    if ((ax <= 3.4028234663852886e38 && ax >= 1.1754943508222875e-38) || ax == 0.0 || x != x || ax == INFINITY)
        return (double)(float)x;
    x = frexp(x, &e);
    return ldexp((double)(float)x, e);
}

/* ── sqrt and rand (MSVC CRT, 0x00480280 / 0x0047E911) ── reWW speed, 2026-12-23.
 *
 * Appended at the end of the file so the PGO profile of everything above keeps its
 * line numbers. Ship-fight call tree (calltree-9): sqrt with its four helpers
 * 5.0% of the title thread (152127 calls in 30 s), rand with _getptd 3.4%
 * (308604 calls); both are a handful of x86 instructions run through 3-5 lifted
 * calls each. RESOT_HLE_SQRT=0 / RESOT_HLE_RAND=0: always the lifted originals.
 *
 * sqrt: 0x00480280 loads the argument (0x00482779), falls into 0x00480289:
 * push edx (= entry esp + 4), fnstcw over its low word; when the control word is
 * not 027Fh, 0x00482749 loads (cw & 300h) | 7Fh, also stored in the pushed
 * dword's high word; a negative argument (sign bit, -0 too) goes elsewhere;
 * fsqrt at the caller's precision; then, by the word at 0x5B58D4, 0x004827D2 or
 * (edx = 5, ecx = 0x596C70) 0x004827DF, which compare the saved word with 027Fh,
 * test its bit 5 and the status word's bit 5 (never set here: the lifted status
 * is top << 11 | condition codes), restore the control word, pop edx and ret.
 * Done here for positive, zero and denormal arguments with every result those
 * paths leave: st(0) = sqrt pushed, eax/ecx/edx as they leave them, control word
 * unchanged. NaN, infinity, negatives, and the error call of 0x004827DF take the
 * original. Only dead stack bytes below esp are not written.
 *
 * rand: _getptd (0x004833F7: the IRQL byte at fs:24h below 2, the thread's TLS
 * block when [fs:28h]+28h is set, else 0x95A8C0, an existing per-thread block)
 * then holdrand = holdrand * 214013 + 2531011 at +14h, eax = (holdrand >> 16) &
 * 7FFFh, ecx = holdrand. esi/edi are pushed and popped; edx untouched. A thread
 * without its block yet (allocation) or a raised IRQL takes the original. */
extern RESOT_TLS uint32_t g_fs_base;
extern RESOT_TLS uint16_t g_fp_cc;
extern void sub_00480280_gen(void);
extern void sub_0047E911_gen(void);

void sub_00480280(void)
{
    static int on = -1;
    uint32_t esp = g_esp, lo, hi, cw, saved, eax;
    uint64_t bits;
    double v;
    int top;
    if (__builtin_expect(on < 0, 0)) { const char *e = getenv("RESOT_HLE_SQRT"); on = !(e && *e == '0'); }
    lo = GMEM32(esp + 4u);
    hi = GMEM32(esp + 8u);
    cw = g_fp_control_word;
    top = (int)(((unsigned)g_fp_top + 7u) & 7u);
    if (!on || (hi & 0x80000000u) || (hi & 0x7FF00000u) == 0x7FF00000u ||
        (GMEM32(0x5B58D4u) == 0 && cw != 0x27Fu && (cw & 0x20u) &&
         ((((unsigned)top << 11) | g_fp_cc) & 0x20u))) {
        sub_00480280_gen();
        return;
    }
    bits = (uint64_t)hi << 32 | lo;
    memcpy(&v, &bits, sizeof v);
    v = sqrt(v);
    if (!(cw & 0x300u)) {               /* 24-bit precision: as RECOMP_FP_PC */
        double av = fabs(v);
        v = ((av <= 3.4028234663852886e38 && av >= 1.1754943508222875e-38) || av == 0.0)
            ? (double)(float)v : rl_round24_slow(v);
    }
    saved = cw == 0x27Fu ? (((esp + 4u) & 0xFFFF0000u) | cw) : ((((cw & 0x300u) | 0x7Fu) << 16) | cw);
    if (GMEM32(0x5B58D4u) != 0)
        eax = hi;                                   /* 0x004827D2 */
    else {
        g_ecx = 0x596C70u;                          /* 0x004827DF */
        eax = cw == 0x27Fu ? ((hi & 0xFFFF0000u) | 0x27Fu) : (hi & 0xFFFF0000u);
    }
    g_fp_top = top;
    g_fp_stack[top] = v;
    g_eax = eax;
    g_edx = saved;
    g_esp = esp + 4u;
}

void sub_0047E911(void)
{
    static int on = -1;
    uint32_t fs = g_fs_base, slot, ecx = 0, ptd, seed;
    int tls;
    if (__builtin_expect(on < 0, 0)) { const char *e = getenv("RESOT_HLE_RAND"); on = !(e && *e == '0'); }
    if (!on || GMEM8(fs + 0x24u) >= 2u) { sub_0047E911_gen(); return; }
    tls = GMEM32(GMEM32(fs + 0x28u) + 0x28u) != 0;
    if (tls) { ecx = GMEM32(fs + 4u); slot = GMEM32(ecx + GMEM32(0x5AF09Cu) * 4u) + 0xCu; }
    else slot = 0x95A8C0u;
    ptd = GMEM32(slot);
    if (!ptd) { sub_0047E911_gen(); return; }
    seed = GMEM32(ptd + 0x14u) * 0x343FDu + 0x269EC3u;
    GMEM32(ptd + 0x14u) = seed;
    g_eax = (seed >> 16) & 0x7FFFu;
    g_ecx = seed;
    g_esp += 4u;
}

#if defined(__SWITCH__)
/* RE-WW (Switch): game language. sub_00031510 fills the console description
 * at esi (0x0093F64C): +4 is the game's language (0 English, 1 French,
 * 2 Spanish, 3 Italian, 4 German). On an NTSC console it only accepts French
 * and Spanish, so write the language chosen in resot-options.ini after it.
 * The PAL flag (+0x10) and video settings are left alone. */
extern void sub_00031510_gen(void);
extern int resot_game_language(void);
void sub_00031510(void)
{
    uint32_t info = g_esi, language;
    sub_00031510_gen();
    switch (resot_game_language()) {   /* Xbox language ID -> game's number */
    case 3:  language = 4; break;      /* German */
    case 4:  language = 1; break;      /* French */
    case 5:  language = 2; break;      /* Spanish */
    case 6:  language = 3; break;      /* Italian */
    default: language = 0; break;      /* English */
    }
    GMEM32(info + 4u) = language;
}
#endif
