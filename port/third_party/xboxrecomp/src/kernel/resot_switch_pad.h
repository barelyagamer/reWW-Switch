/* RE-T2T: the Controls screen's pad picture as a Switch controller.
 *
 * The Controls page (Options in the main menu, and the pause menu) draws its
 * Xbox pad and the pointer lines from one 256x256 texture. When exactly that
 * texture is uploaded (size and the hash of all its decoded pixels), the
 * drawing of port/game/resot_switch_pad_data.h (tools/switch-pad.py) goes up
 * in its place. The draw keeps its coordinates; the labels and button icons
 * beside it are text and stay the game's own. Any other texture is left as it
 * is, and the game's code is not changed.
 * The lines name the buttons by position (input_switch.c): with
 * RESOT_BUTTONS=letter, and with RESOT_SWITCH_ICONS=0, the original stays. */
#ifndef RESOT_SWITCH_PAD_INCLUDED
#define RESOT_SWITCH_PAD_INCLUDED
#if defined(__SWITCH__) && RESOT_RUNTIME_RETAIL && defined(__has_include)
#if __has_include("../../../../game/resot_switch_pad_data.h")
#include "../../../../game/resot_switch_pad_data.h"
#define RESOT_SWITCH_PAD_AVAILABLE 1

/* 1 and the new picture in *px / *w / *h when px is the pad's texture. */
static int resot_switch_pad_apply(uint32_t **px, uint32_t *w, uint32_t *h)
{
    enum { N = RESOT_SWITCH_PAD_SIZE, B = RESOT_SWITCH_PAD_SIZE * RESOT_SWITCH_PAD_SCALE };
    static int enabled = -1, told;
    const uint32_t *p = *px;
    uint32_t *big;
    size_t i, n = 0;
    if (enabled < 0) {
        const char *e = getenv("RESOT_SWITCH_ICONS"), *b = getenv("RESOT_BUTTONS");
        enabled = !(e && *e == '0') && !(b && !strcmp(b, "letter"));
    }
    if (!enabled || *w != N || *h != N) return 0;
    /* three points of the pointer lines first: the hash of every other
     * 256x256 texture would cost a level's loading time for nothing */
    if (p[(255 - 11) * N + 1] != 0x69FFFFFFu || p[(255 - 50) * N + 1] != 0x69FFFFFFu ||
        p[(255 - 219) * N + 1] != 0x6BFFFFFFu) return 0;
    if (resot_hd_font_hash(p, N, N) != RESOT_SWITCH_PAD_HASH) return 0;
    if (!(big = (uint32_t *)malloc((size_t)B * B * 4))) return 0;
    for (i = 0; i + 1 < sizeof s_resot_switch_pad_runs / sizeof s_resot_switch_pad_runs[0]; i += 2) {
        uint32_t k = s_resot_switch_pad_runs[i], v = s_resot_switch_pad_runs[i + 1];
        uint32_t c = (v >> 8) << 24 | (v & 255u) * 0x010101u;
        for (; k && n < (size_t)B * B; k--, n++)   /* upright drawing, upside-down texture */
            big[(size_t)(B - 1 - n / B) * B + n % B] = c;
    }
    if (n != (size_t)B * B) { free(big); return 0; }
    if (!told++) fprintf(stderr, "[ICONS] Controls screen: the Switch controller (%ux%u)\n", (unsigned)B, (unsigned)B);
    free(*px); *px = big;
    *w = *h = B;
    return 1;
}
#endif
#endif
#endif
