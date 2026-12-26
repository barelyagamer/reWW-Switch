/* RE-SoT: shared host UI texture policy for D3D11, D3D12 and Vulkan.
 * Preserve the game's UVs and combiners: the E3 logo's yellow is supplied
 * by its draw, not by the white pixels of its source sheet. */
#ifndef RESOT_UI_TEXTURES_H
#define RESOT_UI_TEXTURES_H
#include "resot_hd_font.h"
#include "resot_hd_logo.h"
#include "resot_switch_icons.h" /* RE-SoT (Switch): Switch button icons */
#include "resot_switch_pad.h" /* RE-T2T: the Controls screen's pad */

static uint32_t resot_ui_texture_variant(uint32_t w, uint32_t h)
{
#if RESOT_RUNTIME_DEMO
    extern int resot_menu_scene(void);
    /* Texture caches must notice menu/game transitions even if the guest
     * image bytes stay unchanged. Only the logo's dimensions need this. */
    if (w == 256 && h == 64) return resot_menu_scene() == 1;
#else
    (void)w; (void)h;
#endif
    return 0;
}

#if defined(__SWITCH__)
#include <sys/stat.h>
/* RE-SoT (Switch button icons): RESOT_TEX_DUMP=1 writes each distinct decoded
 * texture (not cube, at most 512x512) once as texdump/<w>x<h>-<hash>.bmp in
 * the working folder, to find the images the game draws its button icons
 * from. Off by default; development only. */
static void resot_tex_dump(const uint32_t *px, uint32_t w, uint32_t h)
{
    static int enabled = -1, count;
    static uint32_t seen[4096];
    uint32_t hash;
    int i;
    if (enabled < 0) {
        const char *e = getenv("RESOT_TEX_DUMP");
        enabled = e && *e == '1';
        if (enabled) mkdir("texdump", 0755);
    }
    if (!enabled || w > 512 || h > 512 || count >= 4096) return;
    hash = resot_hd_font_hash(px, w, h);
    for (i = 0; i < count; i++) if (seen[i] == hash) return;
    seen[count++] = hash;
    {
        char path[64];
        FILE *f;
        uint8_t hdr[54] = {'B', 'M'};
        uint32_t size = 54u + w * h * 4u, v;
        snprintf(path, sizeof path, "texdump/%ux%u-%08X.bmp", w, h, hash);
        if (!(f = fopen(path, "wb"))) return;
        memcpy(hdr + 2, &size, 4);
        v = 54; memcpy(hdr + 10, &v, 4);
        v = 40; memcpy(hdr + 14, &v, 4);
        memcpy(hdr + 18, &w, 4);
        v = (uint32_t)-(int32_t)h; memcpy(hdr + 22, &v, 4); /* top-down */
        hdr[26] = 1; hdr[28] = 32;
        fwrite(hdr, 1, 54, f);
        fwrite(px, 4, (size_t)w * h, f); /* 0xAARRGGBB little-endian = BGRA */
        fclose(f);
    }
}
#endif

static uint32_t *resot_ui_texture_pixels(uint32_t *px, uint32_t *w, uint32_t *h, int cube, int *hd)
{
#if defined(__SWITCH__)
    if (!cube) resot_tex_dump(px, *w, *h);
#endif
#ifdef RESOT_SWITCH_ICONS_AVAILABLE
    if (!cube && resot_switch_icons_apply(&px, w, h)) { *hd = 1; return px; }
#endif
#ifdef RESOT_SWITCH_PAD_AVAILABLE
    if (!cube && resot_switch_pad_apply(&px, w, h)) { *hd = 1; return px; } /* RE-T2T */
#endif
    *hd = !cube && resot_hd_font_match(px, *w, *h);
    if (*hd) {
        /* RE-SoT: made once. The match is on the sheet's exact hash, so the
         * result is always the same; fitting it again at every upload of the
         * font took about a second each time (console run 18: two 1.1 s
         * frames in play, both at "[HDFONT] fitted font"). */
        static uint32_t *font_made;
        const size_t font_bytes = (size_t)RESOT_HD_FONT_W * RESOT_HD_FONT_H * 4;
        uint32_t *big = NULL;
        if (!font_made) font_made = resot_hd_font_pixels(px);
        if (font_made && (big = (uint32_t *)malloc(font_bytes)) != NULL)
            memcpy(big, font_made, font_bytes);
        if (big) {
            free(px); px = big;
            *w = RESOT_HD_FONT_W; *h = RESOT_HD_FONT_H;
        } else *hd = 0;
    }
#ifdef RESOT_HD_LOGO_DATA_W
    /* The demo draws its logo only in menus; in play the block below hides it. */
    if (!cube && *w == RESOT_HD_LOGO_GUEST_W && *h == RESOT_HD_LOGO_GUEST_H
#if RESOT_RUNTIME_DEMO
        && resot_ui_texture_variant(*w, *h)
#endif
        ) {
#if RESOT_RUNTIME_DEMO || !defined(RESOT_HD_LOGO_HASH)
        uint32_t *big = resot_hd_logo_pixels(px);
#else
        /* RE-SoT: the logo's exact hash gives the same result each time: made
         * once, as the font. Other 256x64 textures never match the hash. */
        static uint32_t *logo_made;
        const size_t logo_bytes = (size_t)RESOT_HD_LOGO_DATA_W * RESOT_HD_LOGO_DATA_H * 4;
        uint32_t *big = NULL;
        if (resot_hd_font_hash(px, RESOT_HD_LOGO_GUEST_W, RESOT_HD_LOGO_GUEST_H) == RESOT_HD_LOGO_HASH) {
            if (!logo_made) logo_made = resot_hd_logo_pixels(px);
            if (logo_made && (big = (uint32_t *)malloc(logo_bytes)) != NULL)
                memcpy(big, logo_made, logo_bytes);
        }
#endif
        if (big) {
            free(px); px = big;
            *w = RESOT_HD_LOGO_DATA_W; *h = RESOT_HD_LOGO_DATA_H;
            *hd = 1;
        }
    }
#endif
#if RESOT_RUNTIME_DEMO
    /* BF texture 0x0B0044F9, alongside GAO E3_WorkInProgress 0x0B0044F7.
     * Match all decoded bytes; never hide unrelated 256x64 textures. Keep
     * the original menu draw and suppress the misplaced gameplay watermark. */
    if (!cube && *w == 256 && *h == 64 && !resot_ui_texture_variant(*w, *h)) {
        uint32_t hash = 2166136261u;
        const uint8_t *bytes = (const uint8_t *)px;
        size_t i;
        for (i = 0; i < 256u*64u*4u; ++i) hash = (hash ^ bytes[i])*16777619u;
        if (hash == 0x72C687A6u) memset(px, 0, 256u*64u*4u);
    }
#endif
    return px;
}
#endif
