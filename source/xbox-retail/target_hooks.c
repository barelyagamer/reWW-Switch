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
#if defined(__SWITCH__)
static void live_frame(void);     /* test aid, end of this file */
#endif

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
#if defined(__SWITCH__)
    live_frame();
#endif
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

/* reWW: camera options, see "Camera direction" at the end of this file. sub_0001B3F0 (this = esi, the settings object
 * 0x0091F28C) hands the options that changed to the camera; only a log line here. */
extern void sub_0001B3F0_gen(void);
void sub_0001B3F0(void)
{
    if (GMEM8(g_esi + 0x14u))
        fprintf(stderr, "[CAMERA] options to the camera: Free Look %s, Rotation %s\n", GMEM8(g_esi + 0xEu) ? "Normal" : "Inverted",
                GMEM8(g_esi + 0xFu) ? "Normal" : "Inverted");
    sub_0001B3F0_gen();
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

/* ── Taken over from The Two Thrones' port (reT2T target_hooks.c, 2026-12-26); addresses are Warrior Within's ── */
/* D3D's Swap (0x004920C0) lets the title run until the GPU has done the flip before the last one: it waits for the fence written behind that flip. Here a
 * picture passes one stage more than on the Xbox (title, executor, graphics chip), and as long as the runtime reported one fence too much (fence_exact in
 * xbox_memory_layout.c) the title had one fence more to run ahead. Swap keeps that: with the exact rule the menu fell from 60 to 56 pictures a second in the
 * emulator (live105). Every other wait protects memory about to be written again and is exact. RESOT_SWAP_SLACK=0: Swap exact too. */
uint32_t resot_swap_slack(void)
{
    static int slack = -1;
    if (slack < 0) { const char *e = getenv("RESOT_SWAP_SLACK"), *x = getenv("RESOT_FENCE_EXACT"); slack = e ? atoi(e) * 2 : x && *x == '0' ? 0 : 2; }
    return (uint32_t)slack;
}
/* reT2T, RESOT_VERTEX_WATCH=1, a test: see nv2a_direct.inc. At the entry of D3D's DrawVertices(prim, start, count): stream 0 is stride, offset, buffer. */
static uint32_t s_sprite_draw_max;       /* corners the next draw of a triangle list may have, 0 = no limit (sprite_big, below) */
void resot_sprite_watch(void)
{
    if (s_sprite_draw_max && GMEM32(g_esp) == 0x000C46CBu) {
        if (GMEM32(g_esp + 12) > s_sprite_draw_max) GMEM32(g_esp + 12) = s_sprite_draw_max;
        s_sprite_draw_max = 0;
    }
#if defined(__SWITCH__)
    extern int g_nv2a_vertex_watch;
    extern void nv2a_vertex_watch_title(uint32_t, uint32_t);
    if (g_nv2a_vertex_watch < 0) { const char *e = getenv("RESOT_VERTEX_WATCH"); g_nv2a_vertex_watch = e && *e == '1'; }
    if (g_nv2a_vertex_watch > 0 && GMEM32(0x004A3400u) == 36u && GMEM32(0x004A3408u))
        nv2a_vertex_watch_title(GMEM32(GMEM32(0x004A3408u) + 4) + GMEM32(0x004A3404u) + 36u * GMEM32(g_esp + 8), GMEM32(g_esp + 12));
#endif
}
/* reT2T: more room for fire, smoke, sparks, cloth and glow. The game writes the corners of all of them anew every picture, into three buffers of 8,000 corners it
 * fills in turn (0x000C67A0: esi = 0x00945620, the size on the stack; it returns where to write); a full buffer sends it on to the next, and D3D's Lock then waits until the
 * graphics chip has drawn what lies there. A fight needs 7,000 to 25,000 corners a picture, and the game may be two pictures ahead: on the console (25 Dec 2026, first
 * run, where that wait did not work) whatever a picture draws first, fire and smoke, was written over before it was drawn and vanished, for a picture or for seconds.
 * With a wait that works the game would stand still instead. So it gets another buffer when all are still in use, up to sixteen (4.4 MB, made once, only when needed).
 * RESOT_SPRITE_ROOM=<buffers>: another limit; 3 = as on the Xbox. */
#define SPRITE_RING 0x00945620u
#define SPRITE_BYTES 0x46500u
#define SPRITE_MAX 32
extern void sub_000C67A0_gen(void);
static uint32_t s_sprite_pool[SPRITE_MAX], s_sprite_pools;
static int sprite_busy(uint32_t vb)   /* as D3D's BlockOnResource (0x00495BB0) and BlockOnTime (0x00495800) decide */
{
    const uint32_t dev = GMEM32(0x004A0F58u), fence = GMEM32(vb + 8), now = GMEM32(dev + 0x2C), done = GMEM32(GMEM32(dev + 0x30));
    if (GMEM32(vb) & 0x780000u) return 1;       /* still set as a stream */
    return fence && now - fence < now - done;
}
/* One effect larger than a whole buffer: the ship that blows up in the opening scene has 12,000 corners. The game writes the first 2,666 triangles (0x000C3E82), which
 * is what a buffer holds, and then draws ALL of them (0x000C46A5): the rest is whatever lies behind the buffer, on the Xbox too. On the Xbox that was mostly the next of the
 * three buffers; here it may be anything. Such an effect gets a buffer of its own that is large enough (made when first needed, 8 MB in all at most) and the loop's end is
 * moved, so that all of it is written and drawn; without memory for that only what was written is drawn. RESOT_SPRITE_BIG=0 or RESOT_SPRITE_ROOM=3: as on the Xbox. */
#define SPRITE_BIGS 16
#define SPRITE_BIG_TOTAL 0x800000u
static struct { uint32_t vb, bytes; } s_sprite_big[SPRITE_BIGS];
static uint32_t s_sprite_bigs, s_sprite_big_total;
static int sprite_is_big(uint32_t vb)
{
    for (uint32_t k = 0; k < s_sprite_bigs; k++) if (s_sprite_big[k].vb == vb) return 1;
    return 0;
}
static uint32_t sprite_new(uint32_t bytes)      /* what D3D's CreateVertexBuffer (0x00496C10) makes: count 1 and type, address, last use */
{
    extern uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t alignment);
    const uint32_t vb = xbox_ContiguousAlloc(bytes + 0x1000u, 4096u);
    if (vb) { GMEM32(vb) = 0x01000001u; GMEM32(vb + 4) = (vb + 0x1000u) & 0x0FFFFFFFu; GMEM32(vb + 8) = 0; }
    return vb;
}
static uint32_t sprite_big(uint32_t bytes)      /* puts a buffer of at least that size into the ring's next place and returns what it holds; 0 = none */
{
    static int on = -1;
    const uint32_t at = GMEM32(SPRITE_RING + 0x70), next = at >= 2u ? 0u : at + 1u, now = GMEM32(GMEM32(0x004A0F58u) + 0x2C);
    const uint32_t cur = at < 3u ? GMEM32(SPRITE_RING + 0x5C + at * 4u) : 0;
    uint32_t best = ~0u, age = 0, k;
    int pass;
    if (on < 0) { const char *e = getenv("RESOT_SPRITE_BIG"), *r = getenv("RESOT_SPRITE_ROOM"); on = !(e && *e == '0') && !(r && atoi(r) <= 3); }
    if (!on) return 0;
    for (pass = 0; pass < 2 && best == ~0u; pass++) {
        for (k = 0; k < s_sprite_bigs; k++) {   /* the one drawn longest ago; first only those the graphics chip has finished with */
            const uint32_t vb = s_sprite_big[k].vb, a = GMEM32(vb + 8) ? now - GMEM32(vb + 8) : ~0u;
            if (vb == cur || s_sprite_big[k].bytes < bytes || (!pass && sprite_busy(vb))) continue;
            if (best == ~0u || a > age) { best = k; age = a; }
        }
        if (best == ~0u && !pass && s_sprite_bigs < SPRITE_BIGS) {
            const uint32_t room = (bytes / SPRITE_BYTES + 1u) * SPRITE_BYTES;
            const uint32_t vb = s_sprite_big_total + room <= SPRITE_BIG_TOTAL ? sprite_new(room) : 0;
            if (vb) {
                best = s_sprite_bigs++; s_sprite_big[best].vb = vb; s_sprite_big[best].bytes = room; s_sprite_big_total += room;
                fprintf(stderr, "[SPRITES] one effect of %u corners: large buffer %u, %u KB\n", bytes / 36u, s_sprite_bigs, room >> 10);
            }
        }
    }
    if (best == ~0u) return 0;
    GMEM32(SPRITE_RING + 0x5C + next * 4u) = s_sprite_big[best].vb;
    return s_sprite_big[best].bytes;
}
static void sprite_next_buffer(void)
{
    static int limit = -1;
    const uint32_t at = GMEM32(SPRITE_RING + 0x70), next = at >= 2u ? 0u : at + 1u, slot = SPRITE_RING + 0x5C + next * 4u, now = GMEM32(GMEM32(0x004A0F58u) + 0x2C);
    const uint32_t cur = at < 3u ? GMEM32(SPRITE_RING + 0x5C + at * 4u) : 0;
    uint32_t best = 0, age = 0, k;
    if (limit < 0) {
        const char *e = getenv("RESOT_SPRITE_ROOM");
        limit = e ? atoi(e) : 16;
        if (limit > SPRITE_MAX) limit = SPRITE_MAX;
    }
    if (limit <= 3) return;
    for (k = 0; k < s_sprite_pools && s_sprite_pool[k] != cur; k++) ;
    if (k == s_sprite_pools && !sprite_is_big(cur)) s_sprite_pools = 0;    /* the first time, or the game has made its three buffers anew: start from those */
    if (!s_sprite_pools)
        for (k = 0; k < 3; k++) {
            if (!GMEM32(SPRITE_RING + 0x5C + k * 4u)) { s_sprite_pools = 0; return; }
            s_sprite_pool[s_sprite_pools++] = GMEM32(SPRITE_RING + 0x5C + k * 4u);
        }
    for (k = 0; k < s_sprite_pools; k++) {      /* the one drawn longest ago */
        const uint32_t vb = s_sprite_pool[k], a = GMEM32(vb + 8) ? now - GMEM32(vb + 8) : ~0u;
        if (vb == cur || sprite_busy(vb)) continue;
        if (!best || a > age) { best = vb; age = a; }
    }
    if (!best && s_sprite_pools < (uint32_t)limit) {
        extern uint32_t xbox_ContiguousAllocatedBytes(void);
        const uint32_t vb = sprite_new(SPRITE_BYTES);
        if (vb) {
            s_sprite_pool[s_sprite_pools++] = best = vb;
            fprintf(stderr, "[SPRITES] buffer %u of at most %d for fire, smoke and glow (%u KB of the 64 MB window in use)\n", s_sprite_pools, limit,
                    xbox_ContiguousAllocatedBytes() >> 10);
        } else limit = (int)s_sprite_pools;
    }
    if (!best)          /* all in use: the oldest one, and D3D waits for it as on the Xbox */
        for (k = 0; k < s_sprite_pools; k++) {
            const uint32_t vb = s_sprite_pool[k], a = now - GMEM32(vb + 8);
            if (vb != cur && (!best || a > age)) { best = vb; age = a; }
        }
    if (best) GMEM32(slot) = best;
}
static int sprite_limit_draws(void)     /* no large buffer to be had: draw only what was written */
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_SPRITE_BIG"), *r = getenv("RESOT_SPRITE_ROOM"); on = !(e && *e == '0') && !(r && atoi(r) <= 3); }
    return on;
}
static void sprite_big_report(uint32_t frame, uint32_t tris)    /* RESOT_VERTEX_WATCH=1: is the part of the list the Xbox never wrote sound? */
{
#if defined(__SWITCH__)
    extern int g_nv2a_vertex_watch;
    static uint32_t told, most;
    uint32_t list, pos, k, hi[2] = {0, 0}, t;
    if (tris > most) { most = tris; fprintf(stderr, "[SPRITES] largest effect so far: %u triangles, %u corners; flags %08X\n", tris, tris * 3u, GMEM32(0x005AAB50u)); }
    if (g_nv2a_vertex_watch <= 0 || told++ >= 12) return;
    list = GMEM32(frame + 0x1C) - 16u * (s_sprite_draw_max || !sprite_limit_draws() ? SPRITE_BYTES / 0x6Cu : tris); pos = GMEM32(frame + 0x3C);
    for (t = 0; t < tris; t++)
        for (k = 0; k < 3; k++) { const uint32_t i = (GMEM32((list + t * 16u + k * 2u) & ~3u) >> ((list + t * 16u + k * 2u) & 2u) * 8u) & 0xFFFFu; if (i > hi[t >= 2666u]) hi[t >= 2666u] = i; }
    fprintf(stderr, "[SPRITES] %u triangles: highest corner number %u in the first 2666, %u behind them", tris, hi[0], hi[1]);
    for (k = 0; k < 4; k++) {
        const uint32_t at = list + 16u * (k == 0 ? 0 : k == 1 ? 2665u : k == 2 ? 2666u : tris - 1u), i = GMEM32(at) & 0xFFFFu;
        float v[3]; uint32_t w[3], j;
        for (j = 0; j < 3; j++) w[j] = GMEM32(pos + i * 12u + j * 4u);
        memcpy(v, w, sizeof v);
        fprintf(stderr, "; %08X %08X %08X %08X at %.2f %.2f %.2f", GMEM32(at), GMEM32(at + 4), GMEM32(at + 8), GMEM32(at + 12), v[0], v[1], v[2]);
    }
    fprintf(stderr, "\n");
#else
    (void)frame; (void)tris;
#endif
}
void sub_000C67A0(void)
{
    const uint32_t bytes = GMEM32(g_esp + 4), from = GMEM32(g_esp), frame = g_esp + 8;      /* frame: the caller's esp */
    const int moves = g_esi == SPRITE_RING && GMEM32(SPRITE_RING + 0x68) + bytes >= SPRITE_BYTES;
    uint32_t room = SPRITE_BYTES;
    s_sprite_draw_max = 0;
    if (moves) {
        const uint32_t big = bytes > SPRITE_BYTES ? sprite_big(bytes) : 0;
        if (big) room = big;
        else sprite_next_buffer();
        if (bytes > SPRITE_BYTES && from == 0x000C3EB9u) {      /* a triangle list, 16 bytes a triangle; its end lies at the caller's esp + 0x1C */
            if (big) GMEM32(frame + 0x1C) += bytes / 0x6Cu * 16u - 0xA6A0u;
            else if (sprite_limit_draws()) s_sprite_draw_max = SPRITE_BYTES / 0x6Cu * 3u;
            sprite_big_report(frame, bytes / 0x6Cu);
        }
    }
    sub_000C67A0_gen();
#if defined(__SWITCH__)
    if (moves) {        /* RESOT_VERTEX_WATCH=1 (a test): is everything drawn that lies where the game writes now? */
        extern int g_nv2a_vertex_watch;
        extern void nv2a_vertex_watch_move(uint32_t, uint32_t);
        const uint32_t at = GMEM32(SPRITE_RING + 0x70);
        if (g_nv2a_vertex_watch > 0 && at < 3u) nv2a_vertex_watch_move(GMEM32(GMEM32(SPRITE_RING + 0x5C + at * 4u) + 4), room);
    }
#endif
}
/* D3D's wait for a fence (loop at 0x00495937) polls without a pause; mmio_rewrite.py puts this call into the loop. The
 * title has a core of its own and goes on polling. Any other thread (the loading film's) shares core 2 with the encoder,
 * the sound and the streaming: after some polls it sleeps until the executor has finished something, at most 1 ms.
 * RESOT_FENCE_NAP=0 turns that off. */
void resot_fence_nap(void)
{
#ifdef __SWITCH__
    extern int resot_is_title_thread(void);
    extern void xbox_Nv2aWaitExecutor(void);
    static int on = -1;
    static volatile unsigned polls;   /* of all threads together: only a rough count */
    if (on < 0) { const char *e = getenv("RESOT_FENCE_NAP"); on = !(e && *e == '0'); }
    if (!on || resot_is_title_thread()) return;
    if ((++polls & 63u) == 0) xbox_Nv2aWaitExecutor();
#endif
}
/* Glow settings: 0x000D1B90 (this = ecx, [esp+4] = which, [esp+8] = float) turns "which" 5 (strength, +0xE) and 4 (+0xD)
 * into a byte with no limit, so -1 becomes 255. The fade-in of the rewind glow adds a small random flicker to
 * a value that starts at zero: below zero one frame has the whole scene added at full strength = one white frame, very
 * likely on the original console too. Keep both inside 0..255.
 * RESOT_GLOW_NOCLAMP=1 leaves the values alone (they are still logged). */
extern void sub_000D1B90_gen(void);
void sub_000D1B90(void)
{
    static int raw = -1, told;
    uint32_t which = GMEM32(g_esp + 4u);
    if (raw < 0) { const char *e = getenv("RESOT_GLOW_NOCLAMP"); raw = e && *e == '1'; }
    if (which == 4u || which == 5u) {
        float v = GMEMF(g_esp + 8u);
        if (!(v >= 0.0f && v < 256.0f)) {
            if (told < 40) {
                told++;
                fprintf(stderr, "[GLOWSET] which %u value %g from %08X (was %u, mode %u)%s\n", which, (double)v, GMEM32(g_esp),
                        GMEM8(g_ecx + (which == 5u ? 0xEu : 0xDu)), GMEM8(g_ecx + 8u), raw ? "" : ": limited");
            }
            if (!raw) GMEMF(g_esp + 8u) = v >= 256.0f ? 255.0f : 0.0f;
        }
    }
    sub_000D1B90_gen();
}

/* ── Test aid (from reT2T): lines "!..." in the pad file (usb_gamepad.c) and Minus + L (input_switch.c) ── */
#if defined(__SWITCH__)
extern int guest_vmem_accessible(uint32_t va, uint32_t size);
static struct { uint32_t va, v; } live_hold[16];
static int live_holds;
static int live_ok(uint32_t va)
{
    return !(va & 3u) && va >= 0x10000u && (va < 0x04000000u || guest_vmem_accessible(va, 4));
}
void ret2t_live_command(const char *line)
{
    char name[64] = "";
    unsigned a = 0, n = 0, v = 0;
    int used = 0, i;
    if (sscanf(line, "trace %u", &a) == 1) {
        extern volatile int g_ret2t_trace;
        g_ret2t_trace = a > 200u ? 200 : (int)a;
        return;
    }
    if (sscanf(line, "shots %u %u", &a, &n) == 2) {   /* decimal */
        extern unsigned g_resot_dump_count, g_resot_dump_step;
        extern volatile int g_resot_dump_request;
        g_resot_dump_count = a < 1u ? 1u : a > 60u ? 60u : a; g_resot_dump_step = n;
        g_resot_dump_request = 1;
        return;
    }
    if (!strncmp(line, "draws", 5)) { extern volatile int g_ret2t_draws; extern volatile unsigned g_ret2t_draws_id; g_ret2t_draws_id = 0; g_ret2t_draws = 1; return; }
    if (sscanf(line, "mark %u", &a) == 1) {   /* Minus + L (input_switch.c) */
        extern volatile int g_ret2t_draws;
        extern volatile unsigned g_ret2t_draws_id;
        fprintf(stderr, "[MARK] %02u:%02u:%02u glitch report\n", a / 10000u, a / 100u % 100u, a % 100u);
        g_ret2t_draws_id = a; g_ret2t_draws = 2;
        return;
    }
    if (sscanf(line, "geo %u", &a) == 1) {   /* as "!mark", with every vertex (nv2a_hw_native.inc ng_diag_draw) */
        extern volatile int g_ret2t_draws, g_ret2t_geo;
        extern volatile unsigned g_ret2t_draws_id;
        g_ret2t_geo = 1; g_ret2t_draws_id = a; g_ret2t_draws = 2;
        return;
    }
    if (!strncmp(line, "skip", 4)) {   /* "!skip A B", "!skip" = nothing */
        extern volatile uint32_t g_ret2t_skip[2];
        a = n = 0; sscanf(line + 4, "%u %u", &a, &n);
        g_ret2t_skip[0] = a; g_ret2t_skip[1] = n;
        return;
    }
    if (sscanf(line, "dump %63[0-9A-Za-z_-]", name) == 1) {
        char path[128];
        uint32_t va, pages = 0;
        FILE *f;
        snprintf(path, sizeof path, "sdmc:/switch/reWW/logs/%s.mem", name);
        if (!(f = fopen(path, "wb"))) { fprintf(stderr, "[LIVE] cannot write %s\n", path); return; }
        setvbuf(f, NULL, _IOFBF, 1 << 20);
        for (va = 0x10000u; va < 0x80000000u; va += 4096u) {
            if (va >= 0x00A00000u && va < 0x04000000u) { va = 0x04000000u - 4096u; continue; }
            if (va >= 0x04000000u && !guest_vmem_accessible(va, 4096u)) continue;
            fwrite(&va, 4, 1, f); fwrite((const void *)&GMEM8(va), 1, 4096, f); pages++;
        }
        fclose(f);
        fprintf(stderr, "[LIVE] %u pages written to %s\n", pages, path);
    } else if (sscanf(line, "bytes %63[0-9A-Za-z_-] %x %x", name, &a, &n) == 3) {
        /* !bytes NAME ADDRESS COUNT (hex): that part of the memory as a file; also what the sound and graphics chips share (0x80000000 up) */
        extern uint32_t xbox_ContiguousAllocatedBytes(void);
        char path[128];
        FILE *f;
        snprintf(path, sizeof path, "sdmc:/switch/reWW/logs/%s.bin", name);
        if (n > 0x1000000u || !(f = fopen(path, "wb"))) { fprintf(stderr, "[LIVE] cannot write %s\n", path); return; }
        for (v = 0; v < n; v += 4u) {
            uint32_t at = (a & ~3u) + v, w = 0;
            if ((at >= 0x80000000u && at - 0x80000000u < xbox_ContiguousAllocatedBytes()) || live_ok(at)) w = GMEM32(at);
            fwrite(&w, 4, 1, f);
        }
        fclose(f);
        fprintf(stderr, "[LIVE] %u bytes from %08X written to %s\n", n, a, path);
    } else if (sscanf(line, "peek %x %u", &a, &n) >= 1) {
        if (!n) n = 4;
        for (; n--; a += 4u) if (live_ok(a)) {
            uint32_t w = GMEM32(a); float x; memcpy(&x, &w, 4);
            fprintf(stderr, "[LIVE] %08X: %08X %g\n", a, w, x);
        }
    } else if (sscanf(line, "poke %x%n", &a, &used) >= 1) {
        for (line += used; sscanf(line, "%x%n", &v, &used) == 1; line += used, a += 4u)
            if (live_ok(a)) GMEM32(a) = v;
        fprintf(stderr, "[LIVE] poked up to %08X\n", a);
    } else if (sscanf(line, "hold %x %x", &a, &v) == 2) {
        for (i = 0; i < live_holds && live_hold[i].va != a; i++) {}
        if (i < 16) { live_hold[i].va = a; live_hold[i].v = v; if (i == live_holds) live_holds = i + 1; }
        fprintf(stderr, "[LIVE] holding %d words\n", live_holds);
    } else if (!strncmp(line, "hold", 4)) {
        live_holds = 0; fprintf(stderr, "[LIVE] holding nothing\n");
    } else fprintf(stderr, "[LIVE] unknown: %s\n", line);
    fflush(stderr);
}
static void live_frame(void)
{
    int i;
    for (i = 0; i < live_holds; i++) if (live_ok(live_hold[i].va)) GMEM32(live_hold[i].va) = live_hold[i].v;
}
#endif

/* ── Camera direction ──────────────────────────────────────────────────────────────────────────────────────────────────
 * With the game's own "Rotation Normal" a push right swings the camera so the view turns LEFT (measured, 2026-12-18), which
 * feels inverted today. Where the option lives:
 *   settings object 0x0091F28C: Free Look +0xE, Rotation +0xF (1 = Normal, 0 = Inverted), what the menu shows;
 *   the camera's own variable (options object +0x28, 1 = Inverted), set by event 0x7D1 or from the options word;
 *   the options word (options object +0xBC, copy at 0x005E3120): bit 2 Free Look, bit 3 Rotation (1 = Inverted). It is what
 *   options.cfg keeps, packed by sub_003225B0 and unpacked by sub_00321F20, sub_001F8190 and sub_0001B590.
 * FINAL3 handed the camera the opposite option in sub_0001B3F0. The packer then stored the opposite too: after a reload the
 * menu showed "Inverted" to a player who never touched it, a save made on an Xbox (bit 3 clear) turned the wrong way, and
 * choosing the other option sent the value the camera already had, so nothing changed (console report 2026-12-26).
 * Now option, variable and word keep the game's own meaning, and only the camera's question "is Rotation inverted?"
 * (sub_001FBB00, its one reader) is answered the other way round: Normal always turns the view with the stick, whatever
 * the save, and a change counts at once.
 * Bit 3 of a word written before this is worth nothing (FINAL3 stored the opposite, an Xbox save means the other
 * direction), so such a word starts as Normal. Bit 30, which the game neither uses nor clears, marks the words written
 * since. sub_001F8190 stored the bits as 4 and 8 where the camera compares with 1, which lost an "Inverted" at a load.
 * RESOT_CAMERA_CLASSIC=1 = the original game's direction and its own handling of the word. */
#define CAMERA_WORD_MARK 0x40000000u
extern void sub_0001B590_gen(void);
extern void sub_00321F20_gen(void);
extern void sub_003225B0_gen(void);
extern void sub_001F8190_gen(void);
extern void sub_001FBB00_gen(void);
static int camera_classic(void)
{
    static int classic = -1;
    if (classic < 0) { const char *e = getenv("RESOT_CAMERA_CLASSIC"); classic = e && *e == '1'; }
    return classic;
}
/* the options object lies in the game's heap, above the first 64 MB (0x04000000) here */
extern int guest_vmem_accessible(uint32_t va, uint32_t size);
static int camera_va(uint32_t va) { return !(va & 3u) && va >= 0x10000u && (va < 0x04000000u || guest_vmem_accessible(va, 4)); }
static uint32_t camera_word(uint32_t w, const char *from)
{
    if (camera_classic() || (w & CAMERA_WORD_MARK)) return w;
    if (w & 8u) fprintf(stderr, "[CAMERA] options word %08X (%s) is from before the fix: Rotation starts as Normal\n", w, from);
    return (w & ~8u) | CAMERA_WORD_MARK;
}
/* the word at the pointer the game keeps for it, just before the game unpacks it */
static void camera_word_at(uint32_t keeper, const char *from)
{
    uint32_t at = GMEM32(keeper);
    if (camera_va(at)) GMEM32(at) = camera_word(GMEM32(at), from);
}
static void camera_say(const char *from, uint32_t word, uint32_t look, uint32_t rot)
{
    uint32_t w = GMEM32(word), l = GMEM32(look), r = GMEM32(rot);
    if (camera_va(w) && camera_va(l) && camera_va(r))
        fprintf(stderr, "[CAMERA] %s: options word %08X -> Free Look inverted %u, Rotation inverted %u\n", from, GMEM32(w), GMEM32(l), GMEM32(r));
}
void sub_0001B590(void)   /* the word (eax) -> what the menu shows, 0x005E3120 and options.cfg */
{
    g_eax = camera_word(g_eax, "menu");
    sub_0001B590_gen();
}
void sub_00321F20(void)   /* the word -> the camera's variables */
{
    camera_word_at(0x00880294u, "level");
    sub_00321F20_gen();
    camera_say("level", 0x00880294u, 0x0088027Cu, 0x00880284u);
}
void sub_001F8190(void)   /* the same at a load */
{
    uint32_t look, rot;
    camera_word_at(0x00880208u, "load");
    sub_001F8190_gen();
    camera_say("load", 0x00880208u, 0x00956794u, 0x00956790u);
    if (camera_classic()) return;
    look = GMEM32(0x00956794u); rot = GMEM32(0x00956790u);
    if (camera_va(look)) GMEM32(look) = GMEM32(look) != 0;
    if (camera_va(rot)) GMEM32(rot) = GMEM32(rot) != 0;
}
void sub_003225B0(void)   /* the camera's variables -> the word */
{
    uint32_t at;
    sub_003225B0_gen();
    at = GMEM32(0x00880294u);
    if (!camera_classic() && camera_va(at)) GMEM32(at) |= CAMERA_WORD_MARK;
}
void sub_001FBB00(void)   /* the camera asks: *[esp + 4] = Rotation is Inverted */
{
    static uint32_t told = 2;
    uint32_t out = GMEM32(g_esp + 4u), var, inverted;
    sub_001FBB00_gen();
    var = GMEM32(0x0095677Cu);
    if (camera_classic() || !camera_va(var) || !camera_va(var + 0x94u)) return;
    if (!(GMEM32(var + 0x94u) & CAMERA_WORD_MARK)) {   /* a level state from before the fix that never went through the word */
        GMEM32(var + 0x94u) = camera_word(GMEM32(var + 0x94u), "camera");
        GMEM32(var) = 0;
    }
    inverted = GMEM32(var) != 0;
    if (inverted != told) {
        told = inverted;
        fprintf(stderr, "[CAMERA] Rotation is %s: a push right turns the view %s\n", inverted ? "Inverted" : "Normal", inverted ? "left" : "right");
    }
    GMEM32(out) = !inverted;
}

/* ── Load Game: a save's eighth place played the ending film ───────────────────────────────────────────────────────────
 * sub_00015B90 (a save chosen in Load Game) first asks whether the save is one of the two endings: the number of its place
 * in the story, low six bits 0x34 / 0x35 = film 4 / 5 instead of a level. The slots are 0x214 bytes each from 0x005B5B28:
 * +0 = index of the save's place in the table [0x005E314C] (the number is at entry + 0x94), +4 = the first number of the file
 * name. The game's own code looks up the SECOND one in the table, so the save files whose first number happens to point at an
 * ending's entry (07_xxxx.sav, see PROGRESS 2026-12-26) play the film and go back to the menu: they cannot be loaded.
 * The entry that is looked at by mistake hides its ending bits while the game decides; the save's own entry is not touched.
 * RESOT_SAVE_FILM=1 = the game's own way. */
extern void sub_00015B90_gen(void);
void sub_00015B90(void)
{
    static int original = -1;
    uint32_t menu = GMEM32(0x0091EB2Cu), table = GMEM32(0x005E314Cu), slot, own, asked, kind, number = 0, hidden = 0;
    if (original < 0) { const char *e = getenv("RESOT_SAVE_FILM"); original = e && *e == '1'; }
    if (!original && camera_va(menu) && camera_va(table) && camera_va(menu + 0x3Cu) && GMEM32(menu + 0x3Cu) < 53u) {
        slot = 0x005B5B28u + GMEM32(menu + 0x3Cu) * 0x214u;
        if (GMEM32(slot) < 4096u && GMEM32(slot + 4u) < 4096u && camera_va(table + 4u * GMEM32(slot)) && camera_va(table + 4u * GMEM32(slot + 4u))) {
            own = GMEM32(table + 4u * GMEM32(slot)); asked = GMEM32(table + 4u * GMEM32(slot + 4u));
            if (own != asked && camera_va(own + 0x94u) && camera_va(asked + 0x94u)) {
                number = GMEM32(asked + 0x94u); kind = number & 0x3Fu;
                if ((kind == 0x34u || kind == 0x35u) && (GMEM32(own + 0x94u) & 0x3Fu) != kind) {
                    fprintf(stderr, "[SAVES] slot %u is place %u, not the ending %u at entry %u: loading it\n", GMEM32(slot + 4u),
                            GMEM32(own + 0x94u), number, GMEM32(slot + 4u));
                    hidden = asked; GMEM32(hidden + 0x94u) = number | 0x3Fu;
                }
            }
        }
    }
    sub_00015B90_gen();
    if (hidden) GMEM32(hidden + 0x94u) = number;
}

/* ── RESOT_TEST_CLOCK=<us a picture>,<unevenness in us>, a test ──
 * The frame clock 0x000DA5F0 reads the time (0x00028DE0) at 0x000DA60F; prefetch_rules.txt hands what it read through here. Pictures then follow each other for
 * the game as on the console at that rate, however slow this machine is. The unevenness moves each picture's moment, it does not add up. */
uint64_t resot_test_clock(uint64_t now)
{
    static int64_t test = -1, wide, base, n;
    static uint32_t seed = 1;
    int64_t off;
    if (test < 0) { const char *e = getenv("RESOT_TEST_CLOCK"), *c = e ? strchr(e, ',') : NULL; test = e ? atoi(e) : 0; wide = c ? atoi(c + 1) : 0; base = (int64_t)now; }
    if (test <= 0) return now;
    seed = seed * 1103515245u + 12345u;
    off = wide ? (int64_t)((seed >> 16) % (uint32_t)(2 * wide + 1)) : 0;
    return (uint64_t)(base + n++ * test + off);
}
