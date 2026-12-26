/* SPDX-License-Identifier: LGPL-2.0-or-later
 * RE-SoT: persistent per-voice resampling. The VP pitch ratio is
 * output frames / source frames; ignoring it plays every source at 48 kHz.
 * This small pull-based implementation needs no libsamplerate dependency.
 * Source-end is distinct from a temporary streaming underrun, and the last
 * source frame occupies a full source interval before the voice completes.
 *
 * RE-T2T: a curve through eight source frames (Lagrange), as the voice processor
 * draws it, instead of a straight line between two: the title's effects are 18 kHz,
 * and a line takes 3 dB off them at 6 kHz and leaves a mirrored copy of them above
 * 9 kHz only 15 dB down. That it is this curve, and its weights (256 steps, kept to
 * 1/65536), was measured on a console by raddad772 (xemu pull request 3105). */
#pragma once
#include <math.h>
#include <stdbool.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define RESOT_AUDIO_INPUT_FRAMES 64
#define RESOT_AUDIO_BEFORE 3    /* frames before the current one that the curve goes through */
#define RESOT_AUDIO_AFTER 4     /* and after it */
typedef struct ResotAudioResampler {
    float input[RESOT_AUDIO_BEFORE + RESOT_AUDIO_INPUT_FRAMES + RESOT_AUDIO_AFTER][2];
    unsigned count;
    unsigned head;  /* the current frame is input[RESOT_AUDIO_BEFORE + head]; count frames from there on */
    double phase;
    bool ended;
} ResotAudioResampler;

/* Return source frames read, or <=0 for no data. Set ended only for permanent
 * EOF, never for an empty stream segment that can be supplied later. */
typedef int (*ResotAudioRead)(void *context, float output[][2], int frames,
                             bool *ended);

static inline void resot_audio_resampler_reset(ResotAudioResampler *state)
{
    memset(state, 0, sizeof(*state));
}

static inline bool resot_audio_resampler_finished(const ResotAudioResampler *state)
{
    return state->ended && state->phase >= (double)state->count;
}

/* The weights for each 256th of a frame, and what to add on the way to the next. */
typedef struct ResotAudioCurve { float weight[8], more[8]; } ResotAudioCurve;
static inline const ResotAudioCurve *resot_audio_curves(void)
{
    static ResotAudioCurve curve[256];
    static bool ready;
    if (!ready) {
        for (int r = 0; r <= 256; r++)
            for (int k = -RESOT_AUDIO_BEFORE; k <= RESOT_AUDIO_AFTER; k++) {
                double w = 1.0;
                for (int j = -RESOT_AUDIO_BEFORE; j <= RESOT_AUDIO_AFTER; j++)
                    if (j != k) w *= (r / 256.0 - j) / (k - j);
                float v = (float)(round(w * 65536.0) / 65536.0);
                if (r < 256) curve[r].weight[k + RESOT_AUDIO_BEFORE] = v;
                if (r) curve[r - 1].more[k + RESOT_AUDIO_BEFORE] = v - curve[r - 1].weight[k + RESOT_AUDIO_BEFORE];
            }
        ready = true;
    }
    return curve;
}

/* in: the first of the eight frames */
static inline void resot_audio_curve(const float (*in)[2], const ResotAudioCurve *curves, float fraction, bool mono, float out[2])
{
    float at = fraction * 256.0f;
    int row = (int)at < 255 ? (int)at : 255;    /* a fraction may round up to 1 */
    const ResotAudioCurve *c = curves + row;
    at -= (float)row;
#if defined(__ARM_NEON)
    float32x4_t w0 = vfmaq_n_f32(vld1q_f32(c->weight), vld1q_f32(c->more), at);
    float32x4_t w1 = vfmaq_n_f32(vld1q_f32(c->weight + 4), vld1q_f32(c->more + 4), at);
    float32x4x2_t a = vld2q_f32(in[0]), b = vld2q_f32(in[4]);
    float32x4_t l = vfmaq_f32(vmulq_f32(a.val[0], w0), b.val[0], w1);
    if (mono) {
        out[0] = out[1] = vaddvq_f32(l);
        return;
    }
    float32x4_t r = vfmaq_f32(vmulq_f32(a.val[1], w0), b.val[1], w1);
    float32x4_t both = vpaddq_f32(l, r);
    vst1_f32(out, vget_low_f32(vpaddq_f32(both, both)));
#else
    float l = 0.0f, r = 0.0f;
    for (int k = 0; k < 8; k++) {
        float w = c->weight[k] + c->more[k] * at;
        l += in[k][0] * w;
        r += in[k][1] * w;
    }
    out[0] = l;
    out[1] = r;
#endif
}

/* mono: the source has the same on both sides */
static inline int resot_audio_resample(ResotAudioResampler *state,
                                     float output[][2], int frames,
                                     double ratio, bool mono, ResotAudioRead read,
                                     void *context)
{
    const ResotAudioCurve *curves = resot_audio_curves();
    int produced = 0;
    bool stalled = false;
    double step;
    if (!(ratio > 0.0) || !isfinite(ratio)) return -1;
    step = 1.0 / ratio;
    if (!isfinite(step)) return -1;
    while (produced < frames) {
        /* Keep the fraction across 32-sample VP blocks and pitch changes.
         * Consume skipped input in batches even for high pitch values. */
        if (state->phase >= 1.0 && state->count) {
            unsigned skip = state->phase >= state->count ? state->count : (unsigned)state->phase;
            state->count -= skip;
            state->phase -= skip;
            state->head += skip;
        }
        /* Behind the end, and behind what a stream has so far, lie frames of padding (below). */
        unsigned there = state->count + (state->ended || stalled ? RESOT_AUDIO_AFTER : 0);
        if (state->phase < 1.0 && state->count && there > RESOT_AUDIO_AFTER) {
            const float (*in)[2] = (const float (*)[2])state->input + state->head;
            const double spare = there - RESOT_AUDIO_AFTER;     /* frames that can be the current one */
            const double phase = state->phase;
            double done = 0.0;
            if (phase == 0.0 && step == 1.0) {      /* a 48 kHz source */
                int n = frames - produced < (int)spare ? frames - produced : (int)spare;
                memcpy(output[produced], in[RESOT_AUDIO_BEFORE], (size_t)n * sizeof(output[0]));
                produced += n;
                done = n;
            } else for (; produced < frames; done += 1.0) {
                /* Each place from the first one: no output waits for the one before it. */
                double at = phase + done * step;
                if (at >= spare) break;
                int frame = (int)at;
                resot_audio_curve(in + frame, curves, (float)(at - frame), mono, output[produced++]);
            }
            state->phase = phase + done * step;
            continue;
        }
        if (state->ended || stalled)
            return produced ? produced : (state->ended ? 0 : -1);
        {
            /* Read only this output block's source demand plus the frames the
             * curve needs, so guest cursors/stream notifications do not run
             * arbitrarily far ahead of audible playback. */
            double demand = ceil(state->phase + (frames - produced - 1) * step) + 1 + RESOT_AUDIO_AFTER;
            int room = RESOT_AUDIO_INPUT_FRAMES - (int)state->count;
            int wanted = demand >= RESOT_AUDIO_INPUT_FRAMES ? room
                       : (int)demand - (int)state->count;
            bool ended = false;
            int count;
            float (*end)[2];
            if (wanted > room) wanted = room;
            if (wanted < 1) wanted = 1;
            if (state->head) {
                memmove(state->input, state->input + state->head,
                        (RESOT_AUDIO_BEFORE + state->count) * sizeof(state->input[0]));
                state->head = 0;
            }
            end = state->input + RESOT_AUDIO_BEFORE + state->count;
            count = read(context, end, wanted, &ended);
            state->ended = ended;
            if (count > 0) {
                state->count += (unsigned)count;
                end += count;
            } else stalled = true;
            if (ended) memset(end, 0, RESOT_AUDIO_AFTER * sizeof(*end));
            else if (stalled)
                for (int k = 0; k < RESOT_AUDIO_AFTER; k++) memcpy(end[k], end[-1], sizeof(*end));
        }
    }
    return produced;
}
