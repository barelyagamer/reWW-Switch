/*
 * RE-T2T: two parts of DirectSound's effects program, done without the sound DSP it runs on:
 * the echo of the room the listener is in, and the speaker step behind it, which 3D voices
 * go through as well.
 *
 * On the console DirectSound loads that program into the DSP and puts the settings of each
 * effect next to it (mcpx_apu_gp_* in apu_dsp.c keep that memory). DirectSound works all of
 * them out itself from the room the title asks for, so nothing is worked out here: lengths,
 * strengths and filters are read where the DSP would read them. What is done with them was
 * measured by running the program of the user's own copy in a DSP simulator (25 Dec 2026);
 * for the same settings this code gives the same sound to within rounding.
 *
 * The echo, at half the sample rate, in blocks of 16 samples. Fourteen rings of memory:
 *   ring 0       what the voices sent (a quarter of a second)
 *   rings 1-3    more of the same, each fed from the one before, duller each time
 *   rings 4-7    the early repeats of the four outputs
 *   rings 8-11   the tail: four lines that feed each other
 *   rings 12-13  a second: the tail as it was, again
 * and 31 places where they are read. Its four outputs are front left, front right, back
 * left and back right, as the speaker step takes them.
 */
#ifndef APU_EFFECTS_H
#define APU_EFFECTS_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define FX_WORDS    0xC00u      /* the DSP's own memory (X) */
#define FX_STATE    0x080u      /* the effects' settings start there */
#define FX_ECHO     0x103u      /* those of the echo */
#define FX_SPEAKERS 0x32Du      /* those of the speaker step */
#define FX_FLAGS    4           /* in both: bit 0 has started, bit 1 on (speaker step), bit 2 new settings */

enum { FX_N = 16, FX_RINGS = 14, FX_TAPS = 31, FX_MOVERS = 19,
       FX_ASLEEP = 1600 };     /* blocks without a sound: longer than the longest ring */

typedef struct { float *at; int size, write; } FxRing;
typedef struct { int ring, delay, wanted, read; } FxTap;
typedef struct { float back, in, y; } FxLow;        /* y = back * y + in * x */

typedef struct FxEcho {
    bool ready;
    FxRing ring[FX_RINGS];
    FxTap tap[FX_TAPS];
    FxLow highs, chain[3], line[4], again[2];
    float repeat[4], sign[8], cross[7], direct, spread;
    float gain[6], gain_to[6];  /* the four early ones, the tail, the second time */
    int glide;                  /* blocks left until they are there */
    int moving, phase;          /* taps move to their new place one after the other, faded */
    bool move_again;
    int quiet;                  /* blocks since anything was heard in it */
    float *memory;
} FxEcho;

static float fx_part(uint32_t w) { return (float)((int32_t)(w << 8) >> 8) * (1.0f / 8388608.0f); }

static void fx_low(FxLow *f, float *x, int n)
{
    float y = f->y, a = f->back, b = f->in;
    for (int i = 0; i < n; i++) x[i] = y = a * y + b * x[i];
    f->y = y;
}

static void fx_low_set(FxLow *f, const uint32_t *w) { f->back = fx_part(w[1]); f->in = fx_part(w[2]); }

/* lengths are in bytes there, four to a sample; the DSP reads from every fourth sample on */
static int fx_delay(const uint32_t *w, int tap)
{
    uint32_t bytes = tap < 5 ? w[0x46 + tap] : tap < 13 ? w[0x4B] + w[0x93 + tap - 5]
                   : tap < 21 ? w[0x4C + tap - 13] : tap < 25 ? w[0x54 + tap - 21]
                   : tap < 29 ? w[0x9B + tap - 25] : w[0x58];
    return (int)((bytes & 0xFFFFFFu) + 15u) / 16 * 4;
}

static void fx_place(FxEcho *e, FxTap *t)
{
    const FxRing *r = &e->ring[t->ring];
    t->delay = t->wanted;
    t->read = r->write - t->delay % r->size;      /* a delay longer than the ring comes round again, as there */
    if (t->read < 0) t->read += r->size;
}

static void fx_read(const FxRing *r, int *from, float *to)
{
    int first = r->size - *from;
    if (first >= FX_N) memcpy(to, r->at + *from, FX_N * sizeof *to);
    else {
        memcpy(to, r->at + *from, (size_t)first * sizeof *to);
        memcpy(to + first, r->at, (size_t)(FX_N - first) * sizeof *to);
    }
    if ((*from += FX_N) >= r->size) *from -= r->size;
}

static void fx_write(FxRing *r, const float *x)
{
    int first = r->size - r->write;
    if (first >= FX_N) memcpy(r->at + r->write, x, FX_N * sizeof *x);
    else {
        memcpy(r->at + r->write, x, (size_t)first * sizeof *x);
        memcpy(r->at, x + first, (size_t)(FX_N - first) * sizeof *x);
    }
    if ((r->write += FX_N) >= r->size) r->write -= r->size;
}

/* Is the echo there, laid out as this code knows it? It listens to bin 10 and plays into bins 6 to 9. */
static bool fx_echo_there(const uint32_t *w)
{
    if (w[5] != 0x1540u || w[7] != 0xCC0u || w[8] != 0xCE0u || w[9] != 0xD00u || w[10] != 0xD20u) return false;
    for (int k = 0; k < FX_RINGS; k++) {
        uint32_t bytes = w[0x2B + 2 * k] + 1u;
        if (bytes < 256u || bytes > 0x100000u || (bytes & 15u)) return false;
    }
    return true;
}

/* w: the echo's settings, a copy. False: no memory. */
static bool fx_echo_settings(FxEcho *e, const uint32_t *w)
{
    bool first = !e->ready;

    for (int k = 0; k < FX_RINGS; k++)
        if ((int)((w[0x2B + 2 * k] + 1u) / 4u) != e->ring[k].size) first = true;
    if (first) {
        size_t all = 0;
        for (int k = 0; k < FX_RINGS; k++) all += (w[0x2B + 2 * k] + 1u) / 4u;
        free(e->memory);
        memset(e, 0, sizeof *e);
        e->moving = -1;
        if (!(e->memory = (float *)calloc(all, sizeof(float)))) return false;
        float *at = e->memory;
        for (int k = 0; k < FX_RINGS; k++) {
            e->ring[k].at = at;
            e->ring[k].size = (int)((w[0x2B + 2 * k] + 1u) / 4u);
            at += e->ring[k].size;
        }
        for (int k = 0; k < FX_TAPS; k++) e->tap[k].ring = k < 13 ? 0 : k < 21 ? (k - 13) / 2 : k - 17;
        e->ready = true;
    }

    fx_low_set(&e->highs, w + 0x6A);
    for (int k = 0; k < 3; k++) fx_low_set(&e->chain[k], w + 0x6D + 3 * k);
    for (int k = 0; k < 4; k++) fx_low_set(&e->line[k], w + 0x76 + 3 * k);
    for (int k = 0; k < 2; k++) fx_low_set(&e->again[k], w + 0x82 + 3 * k);
    for (int k = 0; k < 8; k++) e->sign[k] = fx_part(w[0x59 + k]);
    for (int k = 0; k < 7; k++) e->cross[k] = fx_part(w[0x88 + k]);
    for (int k = 0; k < 4; k++) e->repeat[k] = fx_part(w[0x8F + k]);
    e->direct = fx_part(w[0x61]);
    e->spread = fx_part(w[0x62]);

    for (int k = 0; k < 6; k++) e->gain_to[k] = fx_part(w[0x63 + k]) * (k == 5 ? 64.0f : 128.0f);
    first = first || e->quiet > FX_ASLEEP;      /* nothing to hear: no need to go there slowly */
    if (first) memcpy(e->gain, e->gain_to, sizeof e->gain);
    e->glide = first ? 0 : 336;

    for (int k = 0; k < FX_TAPS; k++) {
        FxTap *t = &e->tap[k];
        t->wanted = fx_delay(w, k);
        if (first || (((k >= 13 && k < 21) || (k >= 25 && k < 29)) && t->wanted != t->delay))
            fx_place(e, t);                     /* those of the tail are moved at once */
    }
    if (first) {
        e->moving = -1;
        e->move_again = false;
    } else if (e->moving < 0) e->moving = e->phase = 0;
    else e->move_again = true;
    return true;
}

/* One tap after the other: 8 blocks to fade out where it was, 8 to fade in where it goes, one more until the next. */
static void fx_move(FxEcho *e, float tap[FX_TAPS][FX_N])
{
    static const uint8_t movers[FX_MOVERS] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 21, 22, 23, 24, 29, 30 };
    FxTap *t;

    if (e->phase == 0) {
        while (e->moving < FX_MOVERS && e->tap[movers[e->moving]].delay == e->tap[movers[e->moving]].wanted) e->moving++;
        if (e->moving == FX_MOVERS) {
            e->moving = e->move_again ? 0 : -1;
            e->move_again = false;
            return;
        }
    }
    t = &e->tap[movers[e->moving]];
    float *x = tap[movers[e->moving]];
    if (e->phase == 8) {
        fx_place(e, t);
        fx_read(&e->ring[t->ring], &t->read, x);
    }
    if (e->phase < 16) {
        float step = e->phase < 8 ? -1.0f / 128.0f : 1.0f / 128.0f;
        float g = e->phase < 8 ? 1.0f - (float)e->phase / 8.0f : (float)(e->phase - 8) / 8.0f;
        for (int i = 0; i < FX_N; i++) x[i] *= g + step * (float)i;
    }
    if (++e->phase == 17) {
        e->phase = 0;
        e->moving++;
    }
}

static bool fx_silent(const float *x, int n)
{
#if defined(__ARM_NEON)
    uint32x4_t any = vdupq_n_u32(0);
    for (int i = 0; i < n; i += 4) any = vorrq_u32(any, vreinterpretq_u32_f32(vabsq_f32(vld1q_f32(x + i))));
    return vmaxvq_u32(any) == 0;
#else
    for (int i = 0; i < n; i++) if (x[i] != 0.0f) return false;
    return true;
#endif
}

static bool fx_under(const float *x, int n, float limit)
{
#if defined(__ARM_NEON)
    float32x4_t most = vdupq_n_f32(0.0f);
    for (int i = 0; i < n; i += 4) most = vmaxq_f32(most, vabsq_f32(vld1q_f32(x + i)));
    return vmaxvq_f32(most) < limit;
#else
    for (int i = 0; i < n; i++) if (fabsf(x[i]) >= limit) return false;
    return true;
#endif
}

/* 32 samples of what the voices send to the echo in, 4 x 16 out (each stands for two). False: nothing to hear. */
static bool fx_echo_block(FxEcho *e, const float *sent, float out[4][FX_N])
{
    float in[2 * FX_N], tap[FX_TAPS][FX_N], early[4][FX_N], late[4][FX_N], line[4][FX_N];
    float left[FX_N], right[FX_N], both[FX_N];
    bool silent = fx_silent(sent, 2 * FX_N);

    if (silent && e->quiet > FX_ASLEEP) return false;

    for (int i = 0; i < 2 * FX_N; i++) in[i] = 0.5f * sent[i];
    fx_low(&e->highs, in, 2 * FX_N);
    for (int i = 0; i < FX_N; i++) in[i] = in[2 * i];

    for (int k = 0; k < FX_TAPS; k++) fx_read(&e->ring[e->tap[k].ring], &e->tap[k].read, tap[k]);
    if (e->moving >= 0) fx_move(e, tap);
    if (e->glide > 0) {
        bool there = --e->glide == 0;
        for (int k = 0; k < 6; k++) e->gain[k] = there ? e->gain_to[k] : e->gain_to[k] + 0.971f * (e->gain[k] - e->gain_to[k]);
    }

    for (int j = 0; j < 4; j++) {
        const float *restrict own = tap[1 + j], *restrict all = tap[0], *restrict round = tap[21 + j];
        const float *restrict a = tap[5 + 2 * j], *restrict b = tap[6 + 2 * j], *restrict was = tap[25 + j];
        float g = e->repeat[j], sa = e->sign[2 * j], sb = e->sign[2 * j + 1];
        for (int i = 0; i < FX_N; i++) early[j][i] = own[i] + all[i] + g * round[i];
        for (int i = 0; i < FX_N; i++) late[j][i] = was[i] + sa * a[i] + sb * b[i];
    }
    for (int i = 0; i < FX_N; i++) {
        float l = tap[14][i] + tap[15][i] + tap[17][i] + tap[20][i];
        float r = tap[13][i] + tap[16][i] + tap[18][i] + tap[19][i];
        both[i] = e->spread * (l + r);
        left[i] = e->direct * l + tap[29][i];
        right[i] = e->direct * r + tap[30][i];
    }
    for (int j = 0; j < 4; j++) {
        float a = e->cross[3 - j], b = e->cross[4 - j], c = e->cross[5 - j], d = e->cross[6 - j];
        for (int i = 0; i < FX_N; i++)
            line[j][i] = both[i] + a * late[0][i] + b * late[1][i] + c * late[2][i] + d * late[3][i];
        fx_low(&e->line[j], line[j], FX_N);
    }
    for (int j = 0; j < 4; j++) {
        const float *second = j < 2 ? left : right;
        float g = e->gain[j], tail = e->gain[4], again = e->gain[5];
        for (int i = 0; i < FX_N; i++) out[j][i] = g * early[j][i] + tail * late[j][i] + again * second[i];
    }
    for (int k = 0; k < 3; k++) fx_low(&e->chain[k], tap[14 + 2 * k], FX_N);
    fx_low(&e->again[0], left, FX_N);
    fx_low(&e->again[1], right, FX_N);

    fx_write(&e->ring[0], in);
    for (int k = 0; k < 3; k++) fx_write(&e->ring[1 + k], tap[14 + 2 * k]);
    for (int k = 0; k < 4; k++) fx_write(&e->ring[4 + k], early[k]);
    for (int k = 0; k < 4; k++) fx_write(&e->ring[8 + k], line[k]);
    fx_write(&e->ring[12], left);
    fx_write(&e->ring[13], right);

    /* asleep once nothing above -100 dB has gone into any ring for as long as the longest one lasts */
    if (silent && fx_under(in, FX_N, 1e-5f) && fx_under(early[0], 4 * FX_N, 1e-5f) && fx_under(line[0], 4 * FX_N, 1e-5f)
        && fx_under(left, FX_N, 1e-5f) && fx_under(right, FX_N, 1e-5f)
        && fx_under(tap[14], FX_N, 1e-5f) && fx_under(tap[16], FX_N, 1e-5f) && fx_under(tap[18], FX_N, 1e-5f)) e->quiet++;
    else e->quiet = 0;
    return true;
}

/* The speaker step: each speaker is also heard by the other ear, 11 samples later and dull; that
 * much is taken away from the other speaker. 32 samples, in place. */
typedef struct { float was[2][11], low[2]; int at, quiet; } FxSpeakers;

static void fx_speakers(FxSpeakers *s, float *left, float *right)
{
    if (!fx_silent(left, 2 * FX_N) || !fx_silent(right, 2 * FX_N)) s->quiet = 0;
    else if (s->quiet > 64) return;
    else s->quiet++;

    float to_right = s->low[0], to_left = s->low[1];
    int at = s->at;
    for (int i = 0; i < 2 * FX_N; i++) {
        to_right = 0.923999f * to_right - 0.0584999f * s->was[0][at];
        to_left = 0.923999f * to_left - 0.0584999f * s->was[1][at];
        s->was[0][at] = left[i] += to_left;
        s->was[1][at] = right[i] += to_right;
        if (++at == 11) at = 0;
    }
    s->low[0] = to_right;
    s->low[1] = to_left;
    s->at = at;
}

#endif /* APU_EFFECTS_H */
