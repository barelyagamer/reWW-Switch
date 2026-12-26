/*
 * MCPX APU DSP (GP/EP) - Stub implementation
 *
 * The DSP Global Processor (GP) and Encode Processor (EP) handle effects
 * processing (reverb, chorus, etc.) and final output encoding. The full
 * DSP is ~3000 lines of DSP56300 emulation code.
 *
 * For initial audio, we bypass the DSP entirely:
 * - VP mixbins are passed directly to the EP output
 * - GP effects processing is skipped, but for the echo of the room and the speaker
 *   step behind it: apu_effects.h
 * - The EP just copies mixbin 0/1 (front L/R) to the monitor buffer
 *
 * This gives us basic voice playback without effects. The DSP can be
 * connected later for reverb, EQ, and other processing.
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "apu_state.h"
#include "fpconv.h"
#include "apu_effects.h"

#include <stdlib.h>
#include <string.h>

/* ── DSP command doorbell acknowledgement ────────────────────────────────
 *
 * DirectSound does not stop at creating the device. It hands the audio DSP a
 * command block in guest RAM, writes a command word, and spins until the DSP
 * writes zero back. On real hardware the GP runs a DSP56300 program that does
 * that. Here the DSP is a passthrough stub, so the word never changes and the
 * title hangs inside DirectSound initialisation -- which on Wreckless gates the
 * entire engine, not just audio.
 *
 * RECOMP_APU_DSP_ACK=<addr>[,<addr>...] clears those guest dwords once per APU
 * frame, which is what "the command completed" looks like to the title.
 *
 * ponytail: this is a handshake acknowledgement, not a DSP. It says every
 * command succeeded instantly and computes nothing, so anything whose *result*
 * the title reads back will still be wrong. The real fix is DSP56300 emulation
 * in the GP/EP; this exists so audio init stops blocking everything behind it.
 *
 * The address is not derivable from the APU registers: GPSADDR/GPFADDR/
 * EPSADDR/EPFADDR point at the DSP's own scratch and frame memory, while the
 * command block is a DirectSound heap allocation. On Wreckless the registers
 * read 0x01504000 / 0x014EC000 / 0x0151C000 / 0x014F0000 and the doorbell is at
 * 0x014F8810 -- inside none of them. So it has to be observed: run with
 * RECOMP_WATCHDOG_SECS and the spin shows up as ebx plus the poll offset.
 */
#define APU_DSP_ACK_MAX 8
static uint32_t s_dsp_ack[APU_DSP_ACK_MAX];
static int s_dsp_ack_count = -1;
/* RE-SoT: "gp+<offset>" names the doorbell relative to the GP DSP's scratch
 * memory instead of by absolute address. GPSADDR is not the scratch buffer
 * but the scatter-gather table that lists its pages; the first entry is page
 * 0, and DirectSound's command word sits at a fixed offset in it (0x810 in
 * the PoP demo: sub_002ED590 loads the scratch base into ebx and polls
 * [ebx+0x810]). The heap address then no longer has to be observed per run. */
static uint32_t s_dsp_ack_gp[APU_DSP_ACK_MAX];
static int s_dsp_ack_gp_count;
extern uint8_t *mcpx_apu_phys(uint64_t addr);

/* RE-T2T: the sound DSP's own memory (X), as far as DirectSound uses it: the settings of
 * the effects (XDK 5849). The library puts them into the GP's scratch memory and gives a
 * command there: at 0x800 where they go (counted from word 0x80), the size of the program,
 * where they lie, how many words, and at 0x810 the command (bit 0 a program, bit 1
 * settings). It also reads and writes them straight through the window at 0xFE830000:
 * it works the echo out from the sizes it finds there. */
static uint32_t s_gp_x[FX_WORDS];

uint32_t mcpx_apu_gp_read(uint32_t offset, unsigned size)
{
    uint32_t w = offset / 4u < FX_WORDS ? s_gp_x[offset / 4u] >> (offset & 3u) * 8u : 0;
    return size == 1 ? w & 0xFFu : size == 2 ? w & 0xFFFFu : w;
}

void mcpx_apu_gp_write(uint32_t offset, uint32_t value, unsigned size)
{
    if (offset / 4u < FX_WORDS && size == 4) s_gp_x[offset / 4u] = value;
}

static uint32_t gp_scratch_word(uint32_t table, uint32_t offset)
{
    uint32_t page = *(uint32_t *)mcpx_apu_phys(table + (offset >> 12) * 8u);
    if (!page || page >= 0x04000000u) return 0;
    return *(volatile uint32_t *)mcpx_apu_phys(page + (offset & 0xFFCu));
}

static void gp_command(uint32_t table, uint32_t command)
{
    uint32_t to = gp_scratch_word(table, 0x800u) + FX_STATE, from = gp_scratch_word(table, 0x808u);
    uint32_t words = gp_scratch_word(table, 0x80Cu);
    if (!(command & 2u)) return;
    if (to >= FX_WORDS || words > FX_WORDS - to || from > 0x40000u) {
        static int shown;
        if (shown++ < 3) fprintf(stderr, "[APU] settings for the DSP out of place: %u words to 0x%X\n", words, to);
        return;
    }
    for (uint32_t i = 0; i < words; i++) s_gp_x[to + i] = gp_scratch_word(table, from + 4u * i);
}

static void dsp_ack_init(void)
{
    const char *spec = getenv("RECOMP_APU_DSP_ACK");
    char buf[256], *p, *end;

    s_dsp_ack_count = 0;
    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (p = buf; *p && s_dsp_ack_count < APU_DSP_ACK_MAX; ) {
        unsigned long v;
        if (p[0] == 'g' && p[1] == 'p' && p[2] == '+') {      /* RE-SoT */
            v = strtoul(p + 3, &end, 0);
            if (end == p + 3)
                break;
            if (s_dsp_ack_gp_count < APU_DSP_ACK_MAX)
                s_dsp_ack_gp[s_dsp_ack_gp_count++] = (uint32_t)v;
            p = (*end == ',') ? end + 1 : end;
            continue;
        }
        v = strtoul(p, &end, 0);
        if (end == p)
            break;
        if (v)
            s_dsp_ack[s_dsp_ack_count++] = (uint32_t)v;
        p = (*end == ',') ? end + 1 : end;
    }
    if (s_dsp_ack_count)
        fprintf(stderr, "[APU] DSP doorbell ack: %d address(es), first 0x%08X\n",
                s_dsp_ack_count, s_dsp_ack[0]);
}

/* SUM EVERY MIXBIN THE GUEST ROUTED TO, NOT JUST THE FIRST TWO.
 *
 * Default ON. RECOMP_APU_MIXDOWN_ALL=0 restores the previous two-bin read,
 * because this changes audible output for every title and an escape hatch
 * costs one branch. */
static int mcpx_apu_mixdown_all(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_APU_MIXDOWN_ALL");
        on = (e && *e) ? (atoi(e) != 0) : 1;
    }
    return on;
}

void mcpx_apu_dsp_ack_poll(MCPXAPUState *d)
{
    int i;

    if (s_dsp_ack_count < 0)
        dsp_ack_init();
    if (!d->ram_ptr)
        return;
    for (i = 0; i < s_dsp_ack_count; i++) {
        uint32_t *slot = (uint32_t *)(d->ram_ptr + s_dsp_ack[i]);
        if (*slot) {
            static int shown[APU_DSP_ACK_MAX];
            if (shown[i]++ < 3)
                fprintf(stderr, "[APU] DSP doorbell 0x%08X: command 0x%08X"
                                " acknowledged\n", s_dsp_ack[i], *slot);
            *slot = 0;
        }
    }
    /* RE-SoT: doorbells named relative to GP scratch page 0. */
    if (s_dsp_ack_gp_count) {
        uint32_t table = d->regs[NV_PAPU_GPSADDR];
        uint32_t page0 = table ? *(uint32_t *)mcpx_apu_phys(table) : 0;
        if (page0 && page0 < 0x04000000u && !(page0 & 0xFFFu)) {
            for (i = 0; i < s_dsp_ack_gp_count; i++) {
                uint32_t *slot = (uint32_t *)mcpx_apu_phys(page0 + s_dsp_ack_gp[i]);
                if (*slot) {
                    static int shown;
                    static bool seen;
                    if (s_dsp_ack_gp[i] == 0x810u) {
                        /* RE-T2T: done a block later, as the DSP would: what belongs to the
                         * command, written by another core, has arrived by then. */
                        if ((seen = !seen)) continue;
                        gp_command(table, *slot);
                    }
                    if (shown++ < 3)
                        fprintf(stderr, "[APU] DSP doorbell gp+0x%X (table 0x%08X,"
                                        " page 0x%08X): command 0x%08X acknowledged\n",
                                s_dsp_ack_gp[i], table, page0, *slot);
                    *slot = 0;
                }
            }
        }
    }
}

void mcpx_apu_dsp_init(MCPXAPUState *d)
{
    /* Allocate minimal DSP state for GP and EP.
     * We need these to exist so reset doesn't crash,
     * but they won't actually run DSP programs. */
    d->gp.dsp = (DSPState *)calloc(1, sizeof(DSPState));
    d->ep.dsp = (DSPState *)calloc(1, sizeof(DSPState));

    if (d->gp.dsp) d->gp.dsp->is_gp = true;
    if (d->ep.dsp) d->ep.dsp->is_gp = false;

    d->gp.realtime = false;
    d->ep.realtime = false;

    fprintf(stderr, "[APU] DSP GP/EP initialized (STUBBED - passthrough mode)\n");
}

void mcpx_apu_update_dsp_preference(MCPXAPUState *d)
{
    /* In the real xemu, this reads settings to decide whether
     * GP/EP should run in realtime or cached mode. We ignore it. */
    (void)d;
}

/* RE-T2T: the echo of the room the listener is in, for what the voices send to bin 10; it is
 * added to the ears of the 3D voices (bins 6 to 9), and the speaker step follows (apu_effects.h).
 * RECOMP_APU_ROOM=0: no echo. */
int mcpx_apu_sound_log(void);
static FxEcho s_echo;
static FxSpeakers s_pair[2];

static bool echo_follow(void)
{
    static int state = -1, told, since;         /* since: blocks */
    uint32_t *w = s_gp_x + FX_ECHO, now[0x9F];

    if (state < 0) {
        const char *e = getenv("RECOMP_APU_ROOM");
        state = !(e && *e == '0');
    }
    since++;
    if (!state || !(w[FX_FLAGS] & 4u)) return s_echo.ready;
    memcpy(now, w, sizeof now);
    w[FX_FLAGS] = (w[FX_FLAGS] & ~4u) | 1u;
    if (!fx_echo_there(now)) {
        if (told < 4) fprintf(stderr, "[ROOM] the DSP image is not the one this code knows: no echo\n");
        told = 4;
        s_echo.ready = false;
        return false;
    }
    if (!fx_echo_settings(&s_echo, now)) return false;
    if (told < 4 || (mcpx_apu_sound_log() && since >= 1500)) {
        told++;
        since = 0;
        fprintf(stderr, "[ROOM] first repeats after %.0f ms, tail after %.0f ms; strength early %.1f %.1f %.1f %.1f, tail %.1f, again %.1f dB\n",
                now[0x46] / 96.0f, now[0x4B] / 96.0f, 20.0f * log10f(fabsf(s_echo.gain_to[0]) + 1e-6f), 20.0f * log10f(fabsf(s_echo.gain_to[1]) + 1e-6f),
                20.0f * log10f(fabsf(s_echo.gain_to[2]) + 1e-6f), 20.0f * log10f(fabsf(s_echo.gain_to[3]) + 1e-6f),
                20.0f * log10f(fabsf(s_echo.gain_to[4]) + 1e-6f), 20.0f * log10f(fabsf(s_echo.gain_to[5]) + 1e-6f));
    }
    return true;
}

/* RESOT_SOUND_LOG=1: the level of each bin and of the echo, once a second. */
static void sound_log_bins(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME], float (*echo)[FX_N])
{
    static double sum[NUM_MIXBINS + 4];
    static int blocks;
    char line[400];
    int n = 0;

    for (int b = 0; b < NUM_MIXBINS; b++)
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) sum[b] += (double)mixbins[b][i] * mixbins[b][i];
    for (int k = 0; echo && k < 4; k++)
        for (int i = 0; i < FX_N; i++) sum[NUM_MIXBINS + k] += 2.0 * echo[k][i] * echo[k][i];
    if (++blocks < 1500) return;
    for (int b = 0; b < NUM_MIXBINS; b++)
        if (sum[b] > 1e-6)
            n += snprintf(line + n, sizeof line - (size_t)n, " %d:%.1f/%d", b,
                          10.0 * log10(sum[b] / (blocks * NUM_SAMPLES_PER_FRAME)), d->vp.submix_headroom[b]);
    fprintf(stderr, "[BINS] dB/headroom%s; echo", n ? line : " silent");
    for (int k = 0; k < 4; k++) fprintf(stderr, " %.1f", 10.0 * log10(sum[NUM_MIXBINS + k] / (blocks * NUM_SAMPLES_PER_FRAME) + 1e-12));
    fprintf(stderr, "; tail strength %.3f after %d ms\n", s_echo.gain[4], s_echo.tap[5].delay / 24);
    memset(sum, 0, sizeof sum);
    blocks = 0;
}

void mcpx_apu_dsp_frame(MCPXAPUState *d,
                         float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    /* Bypass DSP: take mixbin 0 (front-left) and mixbin 1 (front-right)
     * and write them directly to the monitor frame buffer as the final
     * EP output.
     *
     * The Xbox DirectSound typically routes:
     *   Mixbin 0 = Front Left
     *   Mixbin 1 = Front Right
     *   Mixbin 2 = Center (often unused in stereo)
     *   Mixbin 3 = LFE
     *   Mixbin 4-5 = Rear L/R
     *
     * For stereo output, bins 0 and 1 are what we want.
     */

    int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
    float echo[4][FX_N];

    bool echoes = echo_follow() && fx_echo_block(&s_echo, mixbins[10], echo);
    if (mcpx_apu_sound_log()) sound_log_bins(d, mixbins, echoes ? echo : NULL);
    if (echoes)
        for (int k = 0; k < 4; k++)
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) mixbins[6 + k][i] += echo[k][i >> 1];
    if (s_gp_x[FX_SPEAKERS + FX_FLAGS] & 2u) {
        fx_speakers(&s_pair[0], mixbins[6], mixbins[7]);
        fx_speakers(&s_pair[1], mixbins[8], mixbins[9]);
    }

    if (d->monitor.point != MCPX_APU_DEBUG_MON_VP) {
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            /* Bins 2..31 used to be computed and then dropped on the floor.
             * On hardware the GP and EP mix the submixes down; here they are
             * stubs, so thirty of thirty-two bins were discarded every frame
             * with no counter anywhere to say so.
             *
             * Measured on Jet Set Radio Future, one 200 s gameplay run, with
             * a positive control moving beside it:
             *
             *     [APU-BIN] 2D heard=557466 lost=0
             *               3D heard=0      lost=377768
             *               lost by bin: 6,7,8,9,10
             *
             * 557,466 music voice-frames heard and none lost; 377,768 effect
             * voice-frames produced correctly and thrown away. The title's 3D
             * positional voices -- its sound effects -- are routed to bins 6
             * to 10 by the guest's own V0BIN..V3BIN, and music on 2D voices
             * lands in bins 0 and 1, which is why the music was always
             * audible and no effect ever was. Every instrument upstream of
             * this line read healthy.
             *
             * Gating the HRTF submix override was tried first and did not fix
             * it, so the defect is the width of this mixdown and nothing else.
             *
             * RE-T2T: by what the bins are (DSMIXBIN_*, read in the lists and the
             * volume routine of the title's own library, XDK 5849): 0-5 the speakers
             * (FL FR FC LFE BL BR), 6-9 the two ears of 3D voices (front left, front
             * right, back left, back right; the voice processor writes 0x09070806
             * into the HRTF submixes: 6 8 7 9), 10 what goes to the echo of the room,
             * 11-31 the effect sends, copies for a DSP that is not here. Until
             * 2026-12-25 the ears were taken to be 7-10: a sound in front was heard
             * on the left only, and the echo's share of it, dry, on the right.
             * Added up as the title's own EP program does it (measured in a DSP
             * simulator, 25 Dec 2026): centre and back 3 dB down, LFE left out, no
             * headroom kept, cut off at full scale. It used to be halved here. */
            float left, right;
            if (mcpx_apu_mixdown_all()) {
                left  = mixbins[0][i] + mixbins[6][i]
                      + 0.7071f * (mixbins[2][i] + mixbins[4][i] + mixbins[8][i]);
                right = mixbins[1][i] + mixbins[7][i]
                      + 0.7071f * (mixbins[2][i] + mixbins[5][i] + mixbins[9][i]);
            } else {
                left = mixbins[0][i];
                right = mixbins[1][i];
            }
            /* Clamp to [-1, 1] range */
            if (left > 1.0f) left = 1.0f;
            if (left < -1.0f) left = -1.0f;
            if (right > 1.0f) right = 1.0f;
            if (right < -1.0f) right = -1.0f;

            /* Convert to 16-bit and write (not accumulate) into frame buffer.
             * Each of the 8 sub-frames writes its own 32-sample slice. */
            d->monitor.frame_buf[off + i][0] = (int16_t)(left * 32767.0f);
            d->monitor.frame_buf[off + i][1] = (int16_t)(right * 32767.0f);
        }
    }

    g_dbg.gp.cycles = 0;
    g_dbg.ep.cycles = 0;
}
