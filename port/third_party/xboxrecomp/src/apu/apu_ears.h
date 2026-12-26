/* SPDX-License-Identifier: LGPL-2.0-or-later
 *
 * RE-T2T: what the two ears hear of a 3D voice, as the voice processor makes it.
 *
 * For the direction a sound comes from DirectSound takes a pair of filters out of its tables,
 * 31 taps for each ear, and the time by which the far ear is late, and gives them to the chip.
 * Its tables are made for the speaker step behind them (apu_effects.h). How the chip reads a
 * tap, that it takes them as they are, that a change is spread over one block, that a 3D voice
 * is mono and that two low-passes come first, one for the echo send alone: measured on a
 * console by raddad772 (xemu pull request 3105, October 2026).
 */
#ifndef APU_EARS_H
#define APU_EARS_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

enum { EAR_N = 32, EAR_TAPS = 31, EAR_LATE = 42, EAR_PAST = EAR_TAPS - 1 + EAR_LATE };

typedef struct EarPair {        /* one direction */
    float tap[2][EAR_TAPS];     /* left, right */
    int late[2];                /* samples */
    uint32_t serial;            /* another number after each change */
} EarPair;

typedef struct VoiceEars {
    float past[EAR_PAST];       /* the voice until now */
    EarPair now;                /* as heard in the last block */
    int entry;
    float low[2];               /* the low-passes: for all sends but the echo's, for the echo's */
    bool set;                   /* false: starts now, takes its place at once */
} VoiceEars;

/* A tap: sign, three bits of exponent, four of mantissa; 1/2048 to 31/32. */
static float ear_tap(uint8_t b)
{
    int e = b >> 4 & 7, m = b & 15;
    float v = (float)(e ? (16 + m) << (e - 1) : m) / 2048.0f;
    return b & 0x80 ? -v : v;
}

/* above zero the left ear is late (the sound comes from the right), below the right one */
static void ear_delay(EarPair *p, float samples)
{
    int late = (int)(samples < 0.0f ? samples - 0.5f : samples + 0.5f);
    late = late > EAR_LATE ? EAR_LATE : late < -EAR_LATE ? -EAR_LATE : late;
    p->late[0] = late > 0 ? late : 0;
    p->late[1] = late < 0 ? -late : 0;
}

/* x: the newest sample the first of the 32 hears */
static void ear_filter(const float *x, const float *tap, float *out)
{
#if defined(__ARM_NEON)
    float32x4_t y[EAR_N / 4];
    for (int g = 0; g < EAR_N / 4; g++) y[g] = vdupq_n_f32(0.0f);
    for (int k = 0; k < EAR_TAPS; k++) {
        float32x4_t c = vdupq_n_f32(tap[k]);
        for (int g = 0; g < EAR_N / 4; g++) y[g] = vfmaq_f32(y[g], vld1q_f32(x - k + 4 * g), c);
    }
    for (int g = 0; g < EAR_N / 4; g++) vst1q_f32(out + 4 * g, y[g]);
#else
    for (int i = 0; i < EAR_N; i++) {
        float y = 0.0f;
        for (int k = 0; k < EAR_TAPS; k++) y += tap[k] * x[i - k];
        out[i] = y;
    }
#endif
}

/* in: a block of the voice; to: its direction; heard: bit 0 the left ear is wanted, bit 1 the right one */
static void ears_block(VoiceEars *e, const float in[EAR_N], const EarPair *to, int entry, int heard, float out[2][EAR_N])
{
    float line[EAR_PAST + EAR_N];
    EarPair was;
    bool moved = e->set && (e->entry != entry || e->now.serial != to->serial)
                 && (memcmp(e->now.tap, to->tap, sizeof to->tap) || memcmp(e->now.late, to->late, sizeof to->late));

    if (moved) was = e->now;
    if (!e->set || moved) e->now = *to;     /* a copy: half of a new one may be there already */
    e->now.serial = to->serial;
    e->entry = entry;
    e->set = true;

    memcpy(line, e->past, sizeof e->past);
    memcpy(line + EAR_PAST, in, EAR_N * sizeof *in);
    memcpy(e->past, line + EAR_N, sizeof e->past);
    for (int ear = 0; ear < 2; ear++) {
        if (!(heard >> ear & 1)) continue;
        ear_filter(line + EAR_PAST - e->now.late[ear], e->now.tap[ear], out[ear]);
        if (moved) {
            float before[EAR_N];
            ear_filter(line + EAR_PAST - was.late[ear], was.tap[ear], before);
            for (int i = 0; i < EAR_N; i++) out[ear][i] = before[i] + (out[ear][i] - before[i]) * ((float)i / EAR_N);
        }
    }
}

/* y = (1 - a) x + a y; a = 0 leaves it as it is */
static void ear_low(float *state, float a, const float *in, float *out)
{
    float y = *state;
    if (a == 0.0f) {
        if (out != in) memcpy(out, in, EAR_N * sizeof *in);
        *state = in[EAR_N - 1];
        return;
    }
    for (int i = 0; i < EAR_N; i++) out[i] = y = in[i] + (y - in[i]) * a;
    *state = y;
}

/* A send moves from its last loudness to the new one within the block; a new voice starts from nothing. */
static void ear_send(float *out, const float *in, float from, float to)
{
#if defined(__ARM_NEON)
    if (from == to) {
        for (int i = 0; i < EAR_N; i += 4) vst1q_f32(out + i, vfmaq_n_f32(vld1q_f32(out + i), vld1q_f32(in + i), to));
        return;
    }
    float step = (to - from) * (1.0f / EAR_N);
    float32x4_t g = { from, from + step, from + 2.0f * step, from + 3.0f * step }, more = vdupq_n_f32(4.0f * step);
    for (int i = 0; i < EAR_N; i += 4) {
        vst1q_f32(out + i, vfmaq_f32(vld1q_f32(out + i), g, vld1q_f32(in + i)));
        g = vaddq_f32(g, more);
    }
#else
    for (int i = 0; i < EAR_N; i++) out[i] += in[i] * (from + (to - from) * ((float)i / EAR_N));
#endif
}

#endif /* APU_EARS_H */
