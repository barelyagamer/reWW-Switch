/*
 * MCPX APU Voice Processor - Standalone extraction from xemu
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2018-2019 Jannik Vogel
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "apu_state.h"
#include "fpconv.h"
#include "apu_ears.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#define VP_NEON 1
#endif
/* reWW: the profile of an older source leaves changed functions without counts,
 * and GCC then treats them as cold; these run 90,000 times a second. */
#if defined(__GNUC__)
#define VP_HOT __attribute__((hot))
#else
#define VP_HOT
#endif

/* #define DEBUG_MCPX */

#ifdef DEBUG_MCPX
#define DPRINTF(fmt, ...) fprintf(stderr, fmt, ## __VA_ARGS__)
#else
#define DPRINTF(fmt, ...) do { } while (0)
#endif

/* ============================================================
 * Voice list register table
 * ============================================================ */

static const struct {
    hwaddr top, current, next;
} voice_list_regs[] = {
    { NV_PAPU_TVL2D, NV_PAPU_CVL2D, NV_PAPU_NVL2D }, /* 2D */
    { NV_PAPU_TVL3D, NV_PAPU_CVL3D, NV_PAPU_NVL3D }, /* 3D */
    { NV_PAPU_TVLMP, NV_PAPU_CVLMP, NV_PAPU_NVLMP }, /* MP */
};

/* ============================================================
 * Notify status helper
 * ============================================================ */

static void set_notify_status(MCPXAPUState *d, uint32_t v, int notifier,
                              int status)
{
    hwaddr notify_offset = d->regs[NV_PAPU_FENADDR];
    notify_offset += 16 * (MCPX_HW_NOTIFIER_BASE_OFFSET +
                           v * MCPX_HW_NOTIFIER_COUNT + notifier);
    notify_offset += 15;

    stb_phys(address_space_memory, notify_offset, (uint8_t)status);
    stb_phys(address_space_memory, notify_offset - 1, 1);

    qatomic_or(&d->regs[NV_PAPU_ISTS],
               NV_PAPU_ISTS_FEVINTSTS | NV_PAPU_ISTS_FENINTSTS);
    d->set_irq = true;
}

/* ============================================================
 * Filter helpers
 * ============================================================ */

/* RE-T2T: 3D voices (apu_ears.h): the directions DirectSound has given to the chip, the ears
 * of each voice, and how loud each send of a voice was in the last block.
 * RESOT_SOUND_SIDES=0: no direction, both ears hear the voice as it is. */
static EarPair s_directions[HRTF_ENTRY_COUNT];
static VoiceEars s_ears[MCPX_HW_MAX_3D_VOICES];
static float s_sent[MCPX_HW_MAX_VOICES][8];

static void voice_reset_filters(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    if (v < MCPX_HW_MAX_3D_VOICES) memset(&s_ears[v], 0, sizeof s_ears[v]);
    memset(s_sent[v], 0, sizeof s_sent[v]);
    /* RE-SoT: a reused voice must not inherit another sound's cached input. */
    resot_audio_resampler_reset(&d->vp.filters[v].sample_rate);
    memset(&d->vp.filters[v].svf, 0, sizeof(d->vp.filters[v].svf));
    hrtf_filter_clear_history(&d->vp.filters[v].hrtf);
    if (d->vp.filters[v].resampler) {
        src_reset(d->vp.filters[v].resampler);
    }
}

static bool voice_should_mute(uint16_t v)
{
    bool m = (g_dbg_voice_monitor >= 0) && (v != g_dbg_voice_monitor);
    return m || mcpx_apu_debug_is_muted(v);
}

/* ============================================================
 * Utility functions
 * ============================================================ */

static float clampf(float v, float mn, float mx)
{
    if (v < mn) return mn;
    if (v > mx) return mx;
    return v;
}

static float attenuate(uint16_t vol)
{
    /* reWW: the 4096 possible results, made once (powf for eight volumes of every
     * voice, 1500 times a second). Only the APU frame thread calls this. */
    static float table[0x1000];
    static bool ready;
    if (!ready) {
        for (unsigned i = 0; i < 0xFFF; i++)
            table[i] = powf(10.0f, (uint16_t)i / (64.0f * -20.0f));
        table[0xFFF] = 0.0f;
        ready = true;
    }
    return table[vol & 0xFFF];
}

/* reWW: per voice, results that only change when their input does. Nothing here is
 * guest state: each entry is checked against its input before it is used. */
typedef struct VoiceMemo {
    float rate_in, rate;                 /* 1 / 2^x */
    int16_t fc[2];
    uint16_t q[2];
    float fc_f[2], q_f[2];               /* filter settings */
    bool rate_ok, filter_ok[2];
    uint8_t channels;                    /* 0: no ADPCM block held */
    uint8_t size;
    uint32_t raw[18];                    /* the block as the guest has it */
    int16_t pcm[65 * 2];                 /* and decoded */
} VoiceMemo;
static VoiceMemo s_memo[MCPX_HW_MAX_VOICES];

/* reWW: the mix goes to bins nothing reads (the reverb and effect sends, for a DSP
 * that is not here) only when a multipass voice may read them back. */
#define VP_BINS_HEARD 0x7F7u             /* 0-2, 4-10: mcpx_apu_dsp_frame */
static bool s_multipass_seen;
static uint32_t s_bins_mixed = 0xFFFFFFFFu;

/* ============================================================
 * Voice register accessors (read/write voice struct in RAM)
 * ============================================================ */

static uint32_t voice_get_mask(MCPXAPUState *d, uint16_t voice_handle,
                               hwaddr offset, uint32_t mask)
{
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    return (ldl_le_phys(address_space_memory, voice + offset) & mask) >>
           ctz32(mask);
}

/* reWW: the same two accesses on a voice structure whose address is resolved once
 * per voice and block. The structure (0x80 bytes, 0x80-aligned) never crosses a page,
 * and mcpx_apu_phys() keeps a page in one piece. Every access resolved it anew:
 * about 50 times per voice and block, with 60 voices in the blade hall
 * (045_GueriteEXT) a large part of the 85% of a core this thread took there. */
static inline uint8_t *voice_ptr(MCPXAPUState *d, uint32_t v)
{
    return mcpx_apu_phys(d->regs[NV_PAPU_VPVADDR] + v * NV_PAVS_SIZE);
}
static inline uint32_t vget(const uint8_t *vp, hwaddr offset, uint32_t mask)
{
    return (*(const uint32_t *)(vp + offset) & mask) >> ctz32(mask);
}
static inline void vset(uint8_t *vp, hwaddr offset, uint32_t mask, uint32_t val)
{
    uint32_t *r = (uint32_t *)(vp + offset);
    *r = (*r & ~mask) | ((val << ctz32(mask)) & mask);
}

static void voice_set_mask(MCPXAPUState *d, uint16_t voice_handle,
                           hwaddr offset, uint32_t mask, uint32_t val)
{
    hwaddr voice = d->regs[NV_PAPU_VPVADDR] + voice_handle * NV_PAVS_SIZE;
    uint32_t v = ldl_le_phys(address_space_memory, voice + offset) & ~mask;
    stl_le_phys(address_space_memory, voice + offset,
                v | ((val << ctz32(mask)) & mask));
}

/* ============================================================
 * Voice off / lock
 * ============================================================ */

static void voice_off(MCPXAPUState *d, uint16_t v)
{
    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 0);

    bool stream = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    int notifier = MCPX_HW_NOTIFIER_SSLA_DONE;
    if (stream) {
        assert(v < MCPX_HW_MAX_VOICES);
        assert(d->vp.ssl[v].ssl_index <= 1);
        notifier += d->vp.ssl[v].ssl_index;
    }
    set_notify_status(d, v, notifier, NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
}

static void voice_lock(MCPXAPUState *d, uint16_t v, bool lock)
{
    assert(v < MCPX_HW_MAX_VOICES);
    qemu_mutex_lock(&d->lock);

    uint64_t mask = 1ULL << (v % 64);
    if (lock) {
        d->vp.voice_locked[v / 64] |= mask;
    } else {
        d->vp.voice_locked[v / 64] &= ~mask;
    }

    qemu_cond_signal(&d->cond);
    qemu_mutex_unlock(&d->lock);
}

static bool is_voice_locked(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    uint64_t mask = 1ULL << (v % 64);
    return (qatomic_read(&d->vp.voice_locked[v / 64]) & mask) != 0;
}

/* ============================================================
 * HRIR coefficient setter
 * ============================================================ */

static void set_hrir_coeff_tar(MCPXAPUState *d, int channel, int coeff_idx,
                               uint8_t value)
{
    int entry = d->vp.hrtf.current_entry;
    s_directions[entry].tap[channel][coeff_idx] = ear_tap(value);
}

/* ============================================================
 * Front-End method dispatch
 * ============================================================ */

static void fe_method(MCPXAPUState *d, uint32_t method, uint32_t argument)
{
    unsigned int slot;

    /* RE-SoT: the trap is a latched method/argument pair, consumed by demo
     * ISR 0x002EE257 / retail ISR 0x003E96EE in separate reads. A PIO write
     * between those reads used to replace its handle (including with zero),
     * sending demo 0x002EDD12 into 0x002EF6CD with a null voice object.
     * Execute guest PIO commands without replacing an outstanding trap. */
    if ((d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE) !=
            NV_PAPU_FECTL_FEMETHMODE_TRAPPED) {
        d->regs[NV_PAPU_FEDECMETH] = method;
        d->regs[NV_PAPU_FEDECPARAM] = argument;
    }
    unsigned int selected_handle, list;

    switch (method) {
    case NV1BA0_PIO_VOICE_LOCK:
        voice_lock(d, (uint16_t)d->regs[NV_PAPU_FECV], argument & 1);
        break;

    case NV1BA0_PIO_SET_ANTECEDENT_VOICE:
        d->regs[NV_PAPU_FEAV] = argument;
        break;

    case NV1BA0_PIO_VOICE_ON: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;

        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);

        list = GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_LST);
        if (list != NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_INHERIT) {
            unsigned int top_reg = voice_list_regs[list - 1].top;
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           d->regs[top_reg]);
            d->regs[top_reg] = selected_handle;
        } else {
            unsigned int antecedent_voice =
                GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_VALUE);
            assert(antecedent_voice != 0xFFFF);

            uint32_t next_handle = voice_get_mask(
                d, (uint16_t)antecedent_voice, NV_PAVS_VOICE_TAR_PITCH_LINK,
                NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            voice_set_mask(d, (uint16_t)selected_handle,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           next_handle);
            voice_set_mask(d, (uint16_t)antecedent_voice,
                           NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           selected_handle);
        }

        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
        d->vp.ssl[selected_handle].ssl_seg = 0;
        d->vp.ssl[selected_handle].ssl_index = 0;

        unsigned int ea_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVA);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR, ea_start);
        if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, delay_time * 16);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, 0);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVA, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, hold_time * 16);
        }

        unsigned int ef_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVF);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR, ef_start);
        if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, delay_time * 16);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, 0);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
                    NV_PAVS_VOICE_CFG_ENVF, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, hold_time * 16);
        }

        voice_reset_filters(d, (uint16_t)selected_handle);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 1);

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_VOICE_RELEASE: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;

        bool locked = is_voice_locked(d, (uint16_t)selected_handle);
        if (!locked) voice_lock(d, (uint16_t)selected_handle, true);

        uint16_t rr;
        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EACOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        rr = (uint16_t)voice_get_mask(d, (uint16_t)selected_handle,
            NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, rr * 16);
        voice_set_mask(d, (uint16_t)selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        if (!locked) voice_lock(d, (uint16_t)selected_handle, false);
        break;
    }

    case NV1BA0_PIO_VOICE_OFF:
        voice_off(d, (uint16_t)(argument & NV1BA0_PIO_VOICE_OFF_HANDLE));
        break;

    case NV1BA0_PIO_VOICE_PAUSE:
        voice_set_mask(d, (uint16_t)(argument & NV1BA0_PIO_VOICE_PAUSE_HANDLE),
                       NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_PAUSED,
                       (argument & NV1BA0_PIO_VOICE_PAUSE_ACTION) != 0);
        break;

    case NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY:
        d->vp.hrtf.current_entry =
            GET_MASK(argument, NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY_HANDLE);
        break;

    case NV1BA0_PIO_SET_CURRENT_VOICE:
        d->regs[NV_PAPU_FECV] = argument;
        break;

    case NV1BA0_PIO_SET_VOICE_CFG_VBIN:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_VBIN, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_FMT:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV0:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV0, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV1:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENV1, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVF:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_ENVF, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_MISC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CFG_MISC, 0xFFFFFFFF, argument);
        break;

    case NV1BA0_PIO_SET_VOICE_TAR_HRTF: {
        int handle = GET_MASK(argument, NV1BA0_PIO_SET_VOICE_TAR_HRTF_HANDLE);
        int current_voice = d->regs[NV_PAPU_FECV];
        voice_set_mask(d, (uint16_t)current_voice,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE, handle);
        break;
    }

    case NV1BA0_PIO_SET_VOICE_TAR_VOLA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLC:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_LFO_ENV:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_LFO_ENV, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCA:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCA, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCB:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_PITCH:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_TAR_PITCH_LINK,
                       NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH,
                       (argument & NV1BA0_PIO_SET_VOICE_TAR_PITCH_STEP) >> 16);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSL_START,
                       NV_PAVS_VOICE_CUR_PSL_START_BA, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_BUF_CBO:
        /* RE-SoT: seeking invalidates prefetched samples and fractional phase. */
        resot_audio_resampler_reset(&d->vp.filters[d->regs[NV_PAPU_FECV]].sample_rate);
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO:
        voice_set_mask(d, (uint16_t)d->regs[NV_PAPU_FECV],
                       NV_PAVS_VOICE_PAR_NEXT,
                       NV_PAVS_VOICE_PAR_NEXT_EBO, argument);
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE:
        d->vp.inbuf_sge_handle = argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.inbuf_sge_handle * 8;
        stl_le_phys(address_space_memory, sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE:
        d->vp.outbuf_sge_handle =
            argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_HANDLE;
        break;

    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET: {
        hwaddr sge_address =
            d->regs[NV_PAPU_VPSGEADDR] + d->vp.outbuf_sge_handle * 8;
        stl_le_phys(address_space_memory, sge_address,
                    argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET_PARAMETER);
        break;
    }

    case NV1BA0_PIO_SET_VOICE_SSL_A: {
        int ssl = 0;
        int current_voice = d->regs[NV_PAPU_FECV];
        assert(current_voice < MCPX_HW_MAX_VOICES);
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        break;
    }
    case NV1BA0_PIO_SET_VOICE_SSL_B: {
        int ssl = 1;
        int current_voice = d->regs[NV_PAPU_FECV];
        assert(current_voice < MCPX_HW_MAX_VOICES);
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        break;
    }

    case NV1BA0_PIO_SET_CURRENT_SSL: {
        assert((argument & 0x3f) == 0);
        assert(argument < (MCPX_HW_MAX_SSL_PRDS * NV_PSGE_SIZE));
        d->vp.ssl_base_page = argument;
        break;
    }

    case NV1BA0_PIO_SET_HRTF_SUBMIXES:
        d->vp.hrtf_submix[0] = (uint8_t)((argument >> 0) & 0x1f);
        d->vp.hrtf_submix[1] = (uint8_t)((argument >> 8) & 0x1f);
        d->vp.hrtf_submix[2] = (uint8_t)((argument >> 16) & 0x1f);
        d->vp.hrtf_submix[3] = (uint8_t)((argument >> 24) & 0x1f);
        break;

    case NV1BA0_PIO_SET_HRTF_HEADROOM:
        d->vp.hrtf_headroom = (uint8_t)(argument & NV1BA0_PIO_SET_HRTF_HEADROOM_AMOUNT);
        break;

    case SE2FE_IDLE_VOICE:
        if (d->regs[NV_PAPU_FETFORCE1] & NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE) {
            d->regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
            d->regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
            d->regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FETRAPREASON;
            d->regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FETRAPREASON_REQUESTED;
            d->set_irq = true;
        }
        break;

    default:
        /* Handle range-based cases that can't use case ranges in MSVC */
        if (method >= NV1BA0_PIO_SET_HRIR && method < NV1BA0_PIO_SET_HRIR_X) {
            if (d->vp.hrtf.current_entry >= HRTF_ENTRY_COUNT) break;
            slot = (method - NV1BA0_PIO_SET_HRIR) / 4;
            uint8_t left0 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT0);
            uint8_t right0 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT0);
            uint8_t left1 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT1);
            uint8_t right1 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT1);
            int coeff_idx = slot * 2;
            set_hrir_coeff_tar(d, 0, coeff_idx, left0);
            set_hrir_coeff_tar(d, 1, coeff_idx, right0);
            set_hrir_coeff_tar(d, 0, coeff_idx + 1, left1);
            set_hrir_coeff_tar(d, 1, coeff_idx + 1, right1);
        } else if (method == NV1BA0_PIO_SET_HRIR_X) {
            if (d->vp.hrtf.current_entry >= HRTF_ENTRY_COUNT) break;
            uint8_t left30 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_LEFT30);
            uint8_t right30 = (uint8_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_RIGHT30);
            int16_t itd = (int16_t)GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_ITD);
            set_hrir_coeff_tar(d, 0, 30, left30);
            set_hrir_coeff_tar(d, 1, 30, right30);
            d->vp.hrtf.entries[d->vp.hrtf.current_entry].itd = s6p9_to_float(itd);
            ear_delay(&s_directions[d->vp.hrtf.current_entry], s6p9_to_float(itd));
            s_directions[d->vp.hrtf.current_entry].serial++;    /* the last one DirectSound writes */
        } else if (method >= NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET &&
                   method < NV1BA0_PIO_SET_SSL_SEGMENT_LENGTH + 8 * 64) {
            assert((method & 0x3) == 0);
            hwaddr addr = d->regs[NV_PAPU_VPSSLADDR]
                          + (d->vp.ssl_base_page * 8)
                          + (method - NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET);
            stl_le_phys(address_space_memory, addr, argument);
        } else if (method >= NV1BA0_PIO_SET_SUBMIX_HEADROOM &&
                   method <= NV1BA0_PIO_SET_SUBMIX_HEADROOM + 4 * (NUM_MIXBINS - 1)) {
            assert((method & 3) == 0);
            slot = (method - NV1BA0_PIO_SET_SUBMIX_HEADROOM) / 4;
            d->vp.submix_headroom[slot] =
                (uint8_t)(argument & NV1BA0_PIO_SET_SUBMIX_HEADROOM_AMOUNT);
        } else if ((method >= NV1BA0_PIO_SET_OUTBUF_BA &&
                    method < NV1BA0_PIO_SET_OUTBUF_BA + 32) ||
                   (method >= NV1BA0_PIO_SET_OUTBUF_LEN &&
                    method < NV1BA0_PIO_SET_OUTBUF_LEN + 32)) {
            /* Outbuf base/length - ignore for now */
        } else {
            /* Unknown method - silently ignore */
            DPRINTF("Unknown FE method: 0x%08X arg=0x%08X\n", method, argument);
        }
        break;
    }
}

/* ============================================================
 * VP MMIO read/write (exposed to apu_core.c)
 * ============================================================ */

uint64_t mcpx_apu_vp_read(void *opaque, hwaddr addr, unsigned int size)
{
    (void)opaque; (void)size;

    switch (addr) {
    case NV1BA0_PIO_FREE:
        return 0x80; /* Always pretend queue is empty */
    default:
        break;
    }
    return 0;
}

void mcpx_apu_vp_write(void *opaque, hwaddr addr, uint64_t val,
                        unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;
    (void)size;

    /* Dispatch known methods through fe_method */
    fe_method(d, (uint32_t)addr, (uint32_t)val);
}

/* ============================================================
 * SGE data pointer resolution
 * ============================================================ */

static hwaddr get_data_ptr(hwaddr sge_base, unsigned int max_sge, uint32_t addr)
{
    unsigned int entry = addr / TARGET_PAGE_SIZE;
    assert(entry <= max_sge);
    uint32_t prd_address =
        ldl_le_phys(address_space_memory, sge_base + entry * 4 * 2);
    return prd_address + addr % TARGET_PAGE_SIZE;
}

/* ============================================================
 * Envelope processing
 * ============================================================ */

static VP_HOT float voice_step_envelope(MCPXAPUState *d, uint8_t *vp, uint16_t v, uint32_t reg_0,
                           uint32_t reg_a, uint32_t rr_reg, uint32_t rr_mask,
                           uint32_t lvl_reg, uint32_t lvl_mask,
                           uint32_t count_mask, uint32_t cur_mask)
{
    uint8_t cur = (uint8_t)vget(vp, NV_PAVS_VOICE_PAR_STATE, cur_mask);
    switch (cur) {
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_OFF:
        vset(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0);
        vset(vp, lvl_reg, lvl_mask, 0xFF);
        return 1.0f;

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY: {
        uint16_t count =
            (uint16_t)vget(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        vset(vp, lvl_reg, lvl_mask, 0x00);
        if (count == 0) {
            cur++;
            vset(vp, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
        } else {
            count--;
        }
        vset(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 0.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK: {
        uint16_t count =
            (uint16_t)vget(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t attack_rate =
            (uint16_t)vget(vp, reg_0, NV_PAVS_VOICE_CFG_ENV0_EA_ATTACKRATE);
        float value;
        if (attack_rate == 0) {
            value = 255.0f;
        } else {
            if (count <= (uint32_t)(attack_rate * 16)) {
                value = (count * 0xFF) / (float)(attack_rate * 16);
            } else {
                value = 255.0f;
            }
        }
        vset(vp, lvl_reg, lvl_mask, (uint32_t)value);
        if (count == (uint32_t)(attack_rate * 16)) {
            cur++;
            vset(vp, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t hold_time =
                (uint16_t)vget(vp, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            count = hold_time * 16;
        } else {
            count++;
        }
        vset(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD: {
        uint16_t count =
            (uint16_t)vget(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        vset(vp, lvl_reg, lvl_mask, 0xFF);
        if (count == 0) {
            cur++;
            vset(vp, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t decay_rate =
                (uint16_t)vget(vp, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
            count = decay_rate * 16;
        } else {
            count--;
        }
        vset(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 1.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY: {
        uint16_t count =
            (uint16_t)vget(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t decay_rate =
            (uint16_t)vget(vp, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
        uint8_t sustain_level =
            (uint8_t)vget(vp, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        float value;
        if (decay_rate == 0) {
            value = 0.0f;
        } else {
            value = 255.0f * powf(0.99988799f, (decay_rate * 16 - count) *
                                                   4096.0f / decay_rate);
        }
        if (value <= (sustain_level + 0.2f) || (value > 255.0f)) {
            cur++;
            vset(vp, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
        } else {
            count--;
            vset(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
            vset(vp, lvl_reg, lvl_mask, (uint32_t)value);
        }
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN: {
        uint8_t sustain_level =
            (uint8_t)vget(vp, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        vset(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0x00);
        vset(vp, lvl_reg, lvl_mask, sustain_level);
        return sustain_level / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE: {
        uint16_t count =
            (uint16_t)vget(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t release_rate = (uint16_t)vget(vp, rr_reg, rr_mask);
        if (release_rate == 0) count = 0;
        float value = 0;
        if (count == 0) {
            vset(vp, NV_PAVS_VOICE_PAR_STATE, cur_mask, ++cur);
        } else {
            float pos = clampf(1 - count / (release_rate * 16.0f), 0, 1);
            uint8_t lvl = (uint8_t)vget(vp, lvl_reg, lvl_mask);
            value = powf((float)M_E, -6.91f * pos) * lvl;
            count--;
            vset(vp, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        }
        return value / 255.0f;
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_FORCE_RELEASE:
        if (count_mask == NV_PAVS_VOICE_CUR_ECNT_EACOUNT) {
            voice_off(d, v);
        }
        return 0.0f;

    default:
        fprintf(stderr, "[APU] Unknown envelope state 0x%x\n", cur);
        return 0.0f;
    }
}

/* ============================================================
 * Sample fetching from voice buffers
 * ============================================================ */

/* reWW: signed 16-bit samples to [-1, 1); mono goes to both sides. */
static inline void pcm16_to_float(float out[][2], const int16_t *in, unsigned int n,
                                  unsigned int channels)
{
    unsigned int i = 0;
#ifdef VP_NEON
    for (; i + 4 <= n; i += 4) {
        if (channels == 2) {
            int16x8_t s = vld1q_s16(in + 2 * i);
            vst1q_f32(out[i], vcvtq_n_f32_s32(vmovl_s16(vget_low_s16(s)), 15));
            vst1q_f32(out[i + 2], vcvtq_n_f32_s32(vmovl_high_s16(s), 15));
        } else {
            float32x4_t f = vcvtq_n_f32_s32(vmovl_s16(vld1_s16(in + i)), 15);
            vst1q_f32(out[i], vzip1q_f32(f, f));
            vst1q_f32(out[i + 2], vzip2q_f32(f, f));
        }
    }
#endif
    for (; i < n; i++) {
        out[i][0] = int16_to_float(in[i * channels]);
        out[i][1] = int16_to_float(in[i * channels + channels - 1]);
    }
}

/* reWW: adpcm_decode_block() (apu_state.h) with its step for each of the 89 * 16
 * cases looked up: one load leads from a nibble to the next, not a chain of sums and
 * two limits. The tables are made by the same arithmetic. */
static VP_HOT void adpcm_decode_fast(int16_t *out, const uint8_t *in, unsigned int size, unsigned int channels)
{
    static const uint16_t step_table[89] = {
        7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,
        34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,
        157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,
        724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,
        3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,
        15289,16818,18500,20350,22385,24623,27086,29794,32767
    };
    static const int8_t index_table[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
    static uint16_t next[89 * 8];       /* the next row (its step index * 8) */
    static uint16_t delta[89 * 8];
    static bool ready;
    if (!ready) {
        for (int i = 0; i < 89; i++)
            for (int n = 0; n < 8; n++) {
                int step = step_table[i], to = i + index_table[n];
                delta[i * 8 + n] = (uint16_t)((step >> 3) + (n & 1 ? step >> 2 : 0)
                                              + (n & 2 ? step >> 1 : 0) + (n & 4 ? step : 0));
                next[i * 8 + n] = (uint16_t)((to < 0 ? 0 : to > 88 ? 88 : to) * 8);
            }
        ready = true;
    }
    if (size < channels * 4) return;
    unsigned int chunks = (size - channels * 4) / (channels * 4);
    for (unsigned int ch = 0; ch < channels; ch++) {
        const uint8_t *head = in + ch * 4, *data = in + channels * 4 + ch * 4;
        int16_t *o = out + ch;
        int32_t pcm = (int16_t)(head[0] | (head[1] << 8));
        int first = (int8_t)head[2];
        unsigned int row = (unsigned int)(first < 0 ? 0 : first > 88 ? 88 : first) * 8;
        *o = (int16_t)pcm;
        o += channels;
        for (unsigned int c = 0; c < chunks; c++, data += channels * 4) {
            uint32_t bits = *(const uint32_t *)data;
            for (int i = 0; i < 8; i++, bits >>= 4, o += channels) {
                unsigned int at = row + (bits & 7);
                int32_t by = delta[at], sign = -(int32_t)(bits >> 3 & 1);
                row = next[at];
                pcm += (by ^ sign) - sign;
                pcm = pcm > 32767 ? 32767 : pcm < -32768 ? -32768 : pcm;
                *o = (int16_t)pcm;
            }
        }
    }
}

/* reWW: one ADPCM block of a voice, decoded. The voice keeps its last block with the
 * bytes it came from, and those are compared with the guest's every time: a buffer
 * the game rewrites is decoded again, as before. */
static inline const int16_t *voice_adpcm_block(MCPXAPUState *d, uint32_t v, bool stream,
                                               hwaddr start, uint32_t offset,
                                               unsigned int size, unsigned int channels)
{
    VoiceMemo *m = &s_memo[v];
    uint32_t gathered[18];
    const void *raw;
    if (size > sizeof gathered) size = sizeof gathered;
    if (stream) {
        raw = mcpx_apu_phys(start + offset);
    } else {
        uint32_t linear = (uint32_t)start + offset;
        hwaddr sge = d->regs[NV_PAPU_VPSGEADDR];
        if ((linear & (TARGET_PAGE_SIZE - 1)) + size <= TARGET_PAGE_SIZE) {
            raw = mcpx_apu_phys(get_data_ptr(sge, 0xFFFFFFFF, linear));
        } else {
            for (unsigned int i = 0; i < size / 4; i++)
                gathered[i] = ldl_le_phys(address_space_memory,
                                          get_data_ptr(sge, 0xFFFFFFFF, linear + i * 4));
            raw = gathered;
        }
    }
    if (m->channels != channels || m->size != size || memcmp(m->raw, raw, size)) {
        memcpy(m->raw, raw, size);
        m->channels = (uint8_t)channels;
        m->size = (uint8_t)size;
        adpcm_decode_fast(m->pcm, (const uint8_t *)m->raw, size, channels);
    }
    return m->pcm;
}

static VP_HOT int voice_get_samples(MCPXAPUState *d, uint8_t *vp, uint32_t v, float samples[][2],
                       int num_samples_requested)
{
    assert(v < MCPX_HW_MAX_VOICES);
    bool stereo = vget(vp, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    unsigned int sample_size = vget(vp, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE);
    unsigned int container_sizes[4] = { 1, 2, 0, 4 };
    unsigned int container_size_index = vget(vp, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE);
    unsigned int container_size = container_sizes[container_size_index];
    bool stream = vget(vp, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    bool paused = vget(vp, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;
    bool loop = vget(vp, NV_PAVS_VOICE_CFG_FMT,
                               NV_PAVS_VOICE_CFG_FMT_LOOP) != 0;
    uint32_t ebo = vget(vp, NV_PAVS_VOICE_PAR_NEXT,
                                  NV_PAVS_VOICE_PAR_NEXT_EBO);
    uint32_t cbo = vget(vp, NV_PAVS_VOICE_PAR_OFFSET,
                                  NV_PAVS_VOICE_PAR_OFFSET_CBO);
    uint32_t lbo = vget(vp, NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                                  NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO);
    uint32_t ba = vget(vp, NV_PAVS_VOICE_CUR_PSL_START,
                                 NV_PAVS_VOICE_CUR_PSL_START_BA);
    unsigned int samples_per_block =
        1 + vget(vp, NV_PAVS_VOICE_CFG_FMT,
                           NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK);
    bool persist = vget(vp, NV_PAVS_VOICE_CFG_FMT,
                                  NV_PAVS_VOICE_CFG_FMT_PERSIST) != 0;

    int ssl_index = 0, ssl_seg = 0, page = 0, count = 0;
    int seg_len = 0, seg_cs = 0, seg_spb = 0, seg_s = 0;
    hwaddr segment_offset = 0;
    uint32_t segment_length = 0;
    size_t block_size;


    vset(vp, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_NEW_VOICE, 0);

    if (paused) return -1;

    if (stream) {
        if (!persist) {
            int eacur = vget(vp, NV_PAVS_VOICE_PAR_STATE,
                                       NV_PAVS_VOICE_PAR_STATE_EACUR);
            if (eacur < NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE) {
                voice_off(d, (uint16_t)v);
                return -1;
            }
        }

        assert(!loop);
        ssl_index = d->vp.ssl[v].ssl_index;
        ssl_seg = d->vp.ssl[v].ssl_seg;
        page = d->vp.ssl[v].base[ssl_index] + ssl_seg;
        count = d->vp.ssl[v].count[ssl_index];

        if (count == 0) {
            /* RE-SoT: an empty SSL ends a non-persistent stream for good;
             * say so, since missing music/speech is otherwise silent. */
            if (!persist) {
                static int told;
                if (told++ < 40)
                    fprintf(stderr, "[APU] stream voice %u ran out of segments"
                            " (SSL %d, counts %u/%u) and ends\n", v, ssl_index,
                            d->vp.ssl[v].count[0], d->vp.ssl[v].count[1]);
            }
            vset(vp, NV_PAVS_VOICE_PAR_OFFSET,
                           NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
            d->vp.ssl[v].ssl_seg = 0;
            if (!persist) {
                d->vp.ssl[v].ssl_index = 0;
                /* RE-SoT: drain the resampled tail before completing a stream. */
                d->vp.filters[v].sample_rate.ended = true;
            } else {
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE +
                                  d->vp.ssl[v].ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
            return -1;
        }

        hwaddr addr = d->regs[NV_PAPU_VPSSLADDR] + page * 8;
        segment_offset = ldl_le_phys(address_space_memory, addr);
        segment_length = ldl_le_phys(address_space_memory, addr + 4);
        assert(segment_offset != 0);
        assert(segment_length != 0);
        seg_len = (segment_length >> 0) & 0xffff;
        seg_cs = (segment_length >> 16) & 3;
        seg_spb = (segment_length >> 18) & 0x1f;
        seg_s = (segment_length >> 23) & 1;
        container_size_index = seg_cs;
        if (seg_cs == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM) {
            sample_size = NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24;
        }
        assert(seg_len > 0);
        ebo = seg_len - 1;
    }

    bool adpcm =
        (container_size_index == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM);

    /* RE-WW: bounded source diagnostics, before decoding/mixing. */
    {
        static int trace = -1;
        static unsigned shown;
        static uint32_t previous[MCPX_HW_MAX_VOICES];
        static bool seen[MCPX_HW_MAX_VOICES];
        uint32_t fmt = ldl_le_phys(address_space_memory,
            d->regs[NV_PAPU_VPVADDR] + v * NV_PAVS_SIZE + NV_PAVS_VOICE_CFG_FMT);
        if (trace < 0) trace = getenv("RECOMP_APU_TRACE") != NULL;
        if (trace && shown < 160 && (!seen[v] || previous[v] != fmt)) {
            previous[v] = fmt;
            seen[v] = true;
            shown++;
            fprintf(stderr, "[APU-SOURCE] v=%u fmt=%08X stream=%d stereo=%d"
                    " cs=%u ss=%u spb=%u ba=%08X cbo=%u ebo=%u"
                    " segment=%08X desc=%08X\n", v, fmt, stream, stereo,
                    container_size_index, sample_size, samples_per_block,
                    ba, cbo, ebo, (uint32_t)segment_offset, segment_length);
        }
    }

    if (adpcm) {
        block_size = 36;
    } else {
        block_size = container_size;
    }
    block_size *= samples_per_block;

    int sample_count = 0;
    if (adpcm) {
        /* reWW: run by run, from the voice's decoded block. A block was decoded
         * again for every read from it, two or three times in a row. */
        while (sample_count < num_samples_requested && cbo <= ebo) {
            unsigned int position = cbo % ADPCM_SAMPLES_PER_BLOCK;
            const int16_t *pcm = voice_adpcm_block(d, v, stream,
                stream ? segment_offset : ba,
                cbo / ADPCM_SAMPLES_PER_BLOCK * (uint32_t)block_size,
                (unsigned int)block_size, channels) + position * channels;
            unsigned int run = ADPCM_SAMPLES_PER_BLOCK - position;
            if (run > (unsigned int)(num_samples_requested - sample_count))
                run = (unsigned int)(num_samples_requested - sample_count);
            if (run - 1 > ebo - cbo) run = ebo - cbo + 1;
            pcm16_to_float(samples + sample_count, pcm, run, channels);
            sample_count += (int)run;
            cbo += run;
        }
    } else if (sample_size == NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 && container_size == 2) {
        /* reWW: 16-bit samples, as far as the page goes (an address was resolved
         * twice for every sample). */
        while (sample_count < num_samples_requested && cbo <= ebo) {
            uint32_t linear_addr = cbo * (uint32_t)block_size;
            hwaddr addr = stream ? segment_offset + linear_addr
                                 : get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF, ba + linear_addr);
            unsigned int frame = 2 * channels;
            unsigned int run = block_size == frame
                ? (unsigned int)(TARGET_PAGE_SIZE - (addr & (TARGET_PAGE_SIZE - 1))) / frame : 1;
            if (run < 1) run = 1;
            if (run > (unsigned int)(num_samples_requested - sample_count))
                run = (unsigned int)(num_samples_requested - sample_count);
            if (run - 1 > ebo - cbo) run = ebo - cbo + 1;
            if (run == 1) {
                for (unsigned int channel = 0; channel < channels; channel++)
                    samples[sample_count][channel] = int16_to_float((int16_t)
                        lduw_le_phys(address_space_memory, addr + channel * 2));
                if (!stereo) samples[sample_count][1] = samples[sample_count][0];
            } else {
                pcm16_to_float(samples + sample_count, (const int16_t *)mcpx_apu_phys(addr),
                               run, channels);
            }
            sample_count += (int)run;
            cbo += run;
        }
    } else
    for (; (sample_count < num_samples_requested) && (cbo <= ebo);
         sample_count++, cbo++) {
        hwaddr addr;
        if (stream) {
            addr = segment_offset + cbo * block_size;
        } else {
            uint32_t linear_addr = ba + cbo * (uint32_t)block_size;
            addr = get_data_ptr(d->regs[NV_PAPU_VPSGEADDR], 0xFFFFFFFF,
                                linear_addr);
        }

        for (unsigned int channel = 0; channel < channels; channel++) {
            uint32_t ival;
            float fval;
            switch (sample_size) {
            case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8:
                ival = ldub_phys(address_space_memory, addr);
                fval = uint8_to_float((uint8_t)(ival & 0xff));
                break;
            case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16:
                ival = lduw_le_phys(address_space_memory, addr);
                fval = int16_to_float((int16_t)(ival & 0xffff));
                break;
            case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24:
                ival = ldl_le_phys(address_space_memory, addr);
                fval = int24_to_float(ival);
                break;
            case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S32:
                ival = ldl_le_phys(address_space_memory, addr);
                fval = int32_to_float(ival);
                break;
            default:
                fval = 0.0f;
                break;
            }
            samples[sample_count][channel] = fval;
            addr += container_size;
        }

        if (!stereo) {
            samples[sample_count][1] = samples[sample_count][0];
        }
    }

    /* RE-SoT: EBO is inclusive (the fetch loop uses cbo <= ebo). A block
     * ending exactly one sample before EBO must not drop that final sample. */
    if (cbo > ebo) {
        if (stream) {
            d->vp.ssl[v].ssl_seg += 1;
            cbo = 0;
            if (d->vp.ssl[v].ssl_seg < d->vp.ssl[v].count[ssl_index]) {
                /* Move to next segment */
            } else {
                int next_index = (ssl_index + 1) % 2;
                d->vp.ssl[v].ssl_index = next_index;
                d->vp.ssl[v].ssl_seg = 0;
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE + ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
        } else {
            if (loop) {
                cbo = lbo;
            } else {
                cbo = ebo;
                /* RE-SoT: source EOF is not output EOF at fractional pitch. */
                d->vp.filters[v].sample_rate.ended = true;
            }
        }
    }

    vset(vp, NV_PAVS_VOICE_PAR_OFFSET,
                   NV_PAVS_VOICE_PAR_OFFSET_CBO, cbo);
    return sample_count;
}

/* ============================================================
 * reWW: the low-pass filter and the mix, for up to sixteen voices at once
 *
 * Each step of the filter needs the one before it (about 40 cycles a sample on the
 * console, for one voice), so voices run side by side, one lane each. Every lane does
 * run_svf()'s operations in its order, and the voices are added to the bins in the
 * order of the lists: the output is the same to the bit. The batch is finished before
 * the lock is let go (a voice started meanwhile clears its filter).
 * ============================================================ */

#define VOICE_MIX_MAX 16
typedef struct VoiceMix {
    float samples[NUM_SAMPLES_PER_FRAME][2];
    float gain[8];
    float ea;
    uint16_t vol[8];
    uint8_t bin[8];
    uint16_t v;
    uint8_t channels;
    uint8_t sends;      /* bit b: gain[b] goes to bin[b] */
    bool lpf;
    float sent[8];      /* the gains of the last block */
    bool ears;          /* a 3D voice: sends 0 and 1 are the left ear, 2 and 3 the right one, */
    uint8_t direction;  /* heard from there (s_directions), */
    float low[2];       /* after these low-passes: all sends but the echo's, the echo's */
} VoiceMix;
static VoiceMix s_mix[VOICE_MIX_MAX + 1];
static int s_mix_count;

#ifdef VP_NEON
typedef struct FilterLanes {
    float f[16], q[16], b[16], l[16], h[16];
    float io[NUM_SAMPLES_PER_FRAME][16];
    sv_filter *sv[16];
    VoiceMix *mix[16];
    uint8_t side[16];   /* 0 left, 1 right, 2 both (they are equal) */
    int count;
} FilterLanes;

static inline __attribute__((always_inline)) void filter_run(FilterLanes *x, const int groups)
{
    const float32x4_t one = vdupq_n_f32(1.0f), minus = vdupq_n_f32(-1.0f);
    float32x4_t b[4], l[4], h[4], f[4], q[4];
    for (int g = 0; g < groups; g++) {
        b[g] = vld1q_f32(x->b + 4 * g); l[g] = vld1q_f32(x->l + 4 * g); h[g] = vdupq_n_f32(0.0f);
        f[g] = vld1q_f32(x->f + 4 * g); q[g] = vld1q_f32(x->q + 4 * g);
    }
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        for (int g = 0; g < groups; g++) {
            float32x4_t in = vld1q_f32(x->io[i] + 4 * g);
            h[g] = vsubq_f32(vsubq_f32(in, l[g]), vmulq_f32(q[g], b[g]));
            b[g] = vaddq_f32(b[g], vmulq_f32(f[g], h[g]));
            l[g] = vaddq_f32(l[g], vmulq_f32(f[g], b[g]));
            vst1q_f32(x->io[i] + 4 * g, vminnmq_f32(vmaxnmq_f32(l[g], minus), one));
        }
    for (int g = 0; g < groups; g++) {
        vst1q_f32(x->b + 4 * g, b[g]); vst1q_f32(x->l + 4 * g, l[g]); vst1q_f32(x->h + 4 * g, h[g]);
    }
}

static VP_HOT void filter_lanes(FilterLanes *x)
{
    for (int i = x->count; i & 3; i++) {    /* lanes nobody uses */
        x->f[i] = x->q[i] = x->b[i] = x->l[i] = 0.0f;
        for (int s = 0; s < NUM_SAMPLES_PER_FRAME; s++) x->io[s][i] = 0.0f;
    }
    switch ((x->count + 3) / 4) {
    case 0: return;
    case 1: filter_run(x, 1); break;
    case 2: filter_run(x, 2); break;
    case 3: filter_run(x, 3); break;
    default: filter_run(x, 4); break;
    }
    for (int i = 0; i < x->count; i++) {
        float (*out)[2] = x->mix[i]->samples;
        int first = x->side[i] == 1, last = x->side[i] != 0;
        for (int ch = first; ch <= last; ch++) {
            sv_filter *sv = &x->sv[i][ch];
            sv->b = x->b[i]; sv->l = x->l[i]; sv->h = x->h[i];
            sv->n = sv->l + sv->h; sv->p = sv->l - sv->h;
        }
        if (x->side[i] == 2)
            for (int s = 0; s < NUM_SAMPLES_PER_FRAME; s++) out[s][0] = out[s][1] = x->io[s][i];
        else
            for (int s = 0; s < NUM_SAMPLES_PER_FRAME; s++) out[s][first] = x->io[s][i];
    }
    x->count = 0;
}

static VP_HOT void filter_add(FilterLanes *x, MCPXAPUState *d, VoiceMix *m)
{
    sv_filter *sv = d->vp.filters[m->v].svf;
    /* A mono voice has the same on both sides, unless it has just been a stereo one. */
    uint32x4_t differ = vdupq_n_u32(0);
    for (int s = 0; s < NUM_SAMPLES_PER_FRAME; s += 4) {
        uint32x4x2_t p = vld2q_u32((const uint32_t *)m->samples[s]);
        differ = vorrq_u32(differ, veorq_u32(p.val[0], p.val[1]));
    }
    bool same = !vmaxvq_u32(differ) && !memcmp(&sv[0].b, &sv[1].b, sizeof(float))
                && !memcmp(&sv[0].l, &sv[1].l, sizeof(float)) && sv[0].f == sv[1].f && sv[0].q == sv[1].q;
    int lanes = same ? 1 : 2;
    if (x->count + lanes > 16) filter_lanes(x);
    for (int ch = 0; ch < lanes; ch++) {
        int i = x->count++;
        x->f[i] = sv[ch].f; x->q[i] = sv[ch].q;
        x->b[i] = sv[ch].b; x->l[i] = sv[ch].l;
        x->sv[i] = sv; x->mix[i] = m; x->side[i] = same ? 2 : (uint8_t)ch;
        for (int s = 0; s < NUM_SAMPLES_PER_FRAME; s++) x->io[s][i] = m->samples[s][ch];
    }
}
#endif

/* RESOT_SOUND_LOG=1: once a second, for each 3D voice heard: how much later the left ear hears it,
 * what it asked for and what reached the ears and the echo ("[SOUND]" lines; the bins are told
 * by apu_dsp.c). */
int mcpx_apu_sound_log(void)
{
    static int on = -1;
    if (on < 0) {
        const char *s = getenv("RESOT_SOUND_LOG");
        on = s && *s == '1';
    }
    return on;
}
static struct { float ear[2], echo, vol[3], low[2]; int late, blocks; } s_told[MCPX_HW_MAX_3D_VOICES];

static float sound_log_sum(const float *x, float gain)
{
    float sum = 0.0f;
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) sum += x[i] * x[i];
    return sum * gain * gain;
}

static void sound_log_voice(const VoiceMix *x, const float *const in[8])
{
    const EarPair *p = &s_ears[x->v].now;
    for (int n = 0; n < 8; n++) {
        if (!(x->sends >> n & 1)) continue;
        if (n < 4) s_told[x->v].ear[n >> 1] += sound_log_sum(in[n], x->gain[n]);
        if (x->bin[n] == 10) s_told[x->v].echo += sound_log_sum(in[n], x->gain[n]);
    }
    s_told[x->v].late = p->late[0] - p->late[1];
    for (int k = 0; k < 2; k++) s_told[x->v].low[k] = x->low[k];
    for (int n = 0; n < 8; n++)
        for (int k = 0; k < 3; k++)
            if (x->bin[n] == (k == 0 ? 6 : k == 1 ? 8 : 10)) s_told[x->v].vol[k] = -x->vol[n] / 64.0f;
    s_told[x->v].blocks++;
}

static void sound_log_second(MCPXAPUState *d)
{
    static int blocks;
    if (++blocks < 1500) return;
    blocks = 0;
    for (int v = 0; v < MCPX_HW_MAX_3D_VOICES; v++) {
        if (!s_told[v].blocks) continue;
        float n = (float)(s_told[v].blocks * NUM_SAMPLES_PER_FRAME);
        fprintf(stderr, "[SOUND] v%02d side %+.2f (delay %+d) asked front %.1f back %.1f echo %.1f dB,"
                        " heard left %.1f right %.1f echo %.1f dB, %d ms, low %.2f %.2f, sample %08X\n",
                v, s_told[v].late / 30.0f, s_told[v].late, s_told[v].vol[0], s_told[v].vol[1], s_told[v].vol[2],
                10.0f * log10f(s_told[v].ear[0] / n + 1e-12f), 10.0f * log10f(s_told[v].ear[1] / n + 1e-12f),
                10.0f * log10f(s_told[v].echo / n + 1e-12f), s_told[v].blocks * 2 / 3, s_told[v].low[0], s_told[v].low[1],
                vget(voice_ptr(d, (uint32_t)v), NV_PAVS_VOICE_CUR_PSL_START, NV_PAVS_VOICE_CUR_PSL_START_BA));
    }
    memset(s_told, 0, sizeof s_told);
}

static VP_HOT void voice_mix_flush(MCPXAPUState *d,
                                   float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                                   float sample_buf[NUM_SAMPLES_PER_FRAME][2])
{
    static int sides = -1;
    int count = s_mix_count;
    s_mix_count = 0;
    if (!count) return;
    if (sides < 0) {
        const char *s = getenv("RESOT_SOUND_SIDES");
        sides = !(s && *s == '0');
    }
#ifdef VP_NEON
    {
        static FilterLanes lanes;
        for (int i = 0; i < count; i++)
            if (s_mix[i].lpf) filter_add(&lanes, d, &s_mix[i]);
        filter_lanes(&lanes);
    }
#else
    for (int i = 0; i < count; i++)
        if (s_mix[i].lpf)
            for (int ch = 0; ch < 2; ch++)
                for (int s = 0; s < NUM_SAMPLES_PER_FRAME; s++) {
                    float y = run_svf(&d->vp.filters[s_mix[i].v].svf[ch], s_mix[i].samples[s][ch]);
                    s_mix[i].samples[s][ch] = fminf(fmaxf(y, -1.0f), 1.0f);
                }
#endif
    for (int m = 0; m < count; m++) {
        const VoiceMix *x = &s_mix[m];
        float side[2][NUM_SAMPLES_PER_FRAME], ear[2][NUM_SAMPLES_PER_FRAME];
        const float *in[8];
#ifdef VP_NEON
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i += 4) {
            float32x4x2_t p = vld2q_f32(x->samples[i]);
            vst1q_f32(side[0] + i, p.val[0]);
            vst1q_f32(side[1] + i, p.val[1]);
        }
#else
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            side[0][i] = x->samples[i][0];
            side[1][i] = x->samples[i][1];
        }
#endif
        for (int b = 0; b < 8; b++) in[b] = side[b % x->channels];
        if (x->ears) {
            VoiceEars *e = &s_ears[x->v];
            ear_low(&e->low[1], x->low[1], side[0], side[1]);       /* what the echo hears of it */
            ear_low(&e->low[0], x->low[0], side[0], side[0]);
            in[5] = in[7] = side[1];
            if (sides) {
                ears_block(e, side[0], &s_directions[x->direction], x->direction, (x->sends & 3 ? 1 : 0) | (x->sends & 12 ? 2 : 0), ear);
                in[0] = in[1] = ear[0];
                in[2] = in[3] = ear[1];
            }
            if (mcpx_apu_sound_log()) sound_log_voice(x, in);
        }
        for (int b = 0; b < 8; b++)
            if (x->sends >> b & 1) ear_send(mixbins[x->bin[b]], in[b], x->sent[b], x->gain[b]);

        /* VP monitor mix */
        if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
            float g = 0.0f;
            for (int b = 0; b < 8; b++) {
                float hr = (float)(1 << d->vp.submix_headroom[x->bin[b]]);
                float bg = attenuate(x->vol[b]) / hr;
                if (bg > g) g = bg;
            }
            g *= x->ea;
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                sample_buf[i][0] += g * x->samples[i][0];
                sample_buf[i][1] += g * x->samples[i][1];
            }
        }
    }
}

/* ============================================================
 * RE-SoT: voice resampling without the stubbed libsamplerate API.
 * Honor output/source ratio, retain phase and distinguish underrun from EOF.
 * ============================================================ */

typedef struct VoiceResampleSource {
    MCPXAPUState *apu;
    uint8_t *vp;
    uint16_t voice;
} VoiceResampleSource;

static int voice_resample_read(void *context, float samples[][2], int requested,
                               bool *ended)
{
    VoiceResampleSource *source = context;
    MCPXAPUState *d = source->apu;
    uint16_t v = source->voice;
    int count = voice_get_samples(d, source->vp, v, samples, requested);
    *ended = d->vp.filters[v].sample_rate.ended ||
             !vget(source->vp, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    return count;
}

static int voice_resample(MCPXAPUState *d, uint8_t *vp, uint16_t v, float samples[][2],
                          int requested_num, float rate)
{
    VoiceResampleSource source = { d, vp, v };
    return resot_audio_resample(&d->vp.filters[v].sample_rate, samples,
                               requested_num, rate, !vget(vp, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_STEREO),
                               voice_resample_read, &source);
}

/* ============================================================
 * Voice processing (main per-voice function)
 * ============================================================ */

static VP_HOT void voice_process(MCPXAPUState *d,
                          float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                          float sample_buf[NUM_SAMPLES_PER_FRAME][2],
                          uint16_t v, int voice_list)
{
    assert(v < MCPX_HW_MAX_VOICES);
    uint8_t *vp = voice_ptr(d, v);
    VoiceMemo *memo = &s_memo[v];
    bool stereo = vget(vp, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    unsigned int channels = stereo ? 2 : 1;
    bool paused = vget(vp, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;

    struct McpxApuDebugVoice *dbg = &g_dbg.vp.v[v];
    dbg->active = true;
    dbg->stereo = stereo;
    dbg->paused = paused;

    if (paused) return;

    /* Step filter envelope */
    float ef_value = voice_step_envelope(
        d, vp, v, NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENVF,
        NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE,
        NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EFLVL,
        NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, NV_PAVS_VOICE_PAR_STATE_EFCUR);
    if (ef_value < 0.0f) ef_value = 0.0f;
    if (ef_value > 1.0f) ef_value = 1.0f;

    int16_t p = (int16_t)vget(vp, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                         NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH);
    int8_t ps = (int8_t)vget(vp, NV_PAVS_VOICE_CFG_ENV0,
                                        NV_PAVS_VOICE_CFG_ENV0_EF_PITCHSCALE);
    float octaves = (p + ps * 32 * ef_value) / 4096.0f;
    if (!memo->rate_ok || memo->rate_in != octaves) {
        memo->rate = 1.0f / powf(2.0f, octaves);
        memo->rate_in = octaves;
        memo->rate_ok = true;
    }
    float rate = memo->rate;
    dbg->rate = rate;

    /* Step amplitude envelope */
    float ea_value = voice_step_envelope(
        d, vp, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
        NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
        NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
        NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
    if (ea_value < 0.0f) ea_value = 0.0f;
    if (ea_value > 1.0f) ea_value = 1.0f;

    for (int i = 0; i < s_mix_count; i++)     /* in two lists: its filter state first */
        if (s_mix[i].v == v) { voice_mix_flush(d, mixbins, sample_buf); break; }
    VoiceMix *mix = &s_mix[s_mix_count];
    float (*samples)[2] = mix->samples;
    memset(samples, 0, sizeof(mix->samples));

    bool multipass = vget(vp, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS) != 0;
    dbg->multipass = multipass;

    if (multipass) {
        /* what earlier voices sent to the bin, before it is read */
        if (s_mix_count) {
            voice_mix_flush(d, mixbins, sample_buf);
            mix = &s_mix[0];
            samples = mix->samples;
            memset(samples, 0, sizeof(mix->samples));
        }
        /* Read from multipass bin */
        s_multipass_seen = true;
        int mp_bin = vget(vp, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
        dbg->multipass_bin = (uint8_t)mp_bin;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            samples[i][0] = mixbins[mp_bin][i];
            samples[i][1] = mixbins[mp_bin][i];
        }
        bool clear_mix = vget(vp, NV_PAVS_VOICE_CFG_FMT,
                                        NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX) != 0;
        if (clear_mix) {
            memset(&mixbins[mp_bin][0], 0, sizeof(mixbins[0]));
        }
    } else {
        /* RE-SoT: one bounded pull; any underrun leaves the remaining output
         * zeroed instead of spinning while holding the APU lock. */
        voice_resample(d, vp, v, samples, NUM_SAMPLES_PER_FRAME, rate);
    }

    int active = vget(vp, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    if (!active) return;

    /* RE-SoT: preserve the final output block, including its resampled tail.
     * Complete the voice only after sampling; continue mixing this block even
     * though the next VP frame will now see an inactive voice. */
    if (!multipass && resot_audio_resampler_finished(&d->vp.filters[v].sample_rate))
        voice_off(d, v);

    /* Get volume bins */
    int bin[8];
    bin[0] = vget(vp, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V0BIN);
    bin[1] = vget(vp, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V1BIN);
    bin[2] = vget(vp, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V2BIN);
    bin[3] = vget(vp, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V3BIN);
    bin[4] = vget(vp, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V4BIN);
    bin[5] = vget(vp, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V5BIN);
    bin[6] = vget(vp, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V6BIN);
    bin[7] = vget(vp, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_V7BIN);

    if (v < MCPX_HW_MAX_3D_VOICES) {
        bin[0] = d->vp.hrtf_submix[0];
        bin[1] = d->vp.hrtf_submix[1];
        bin[2] = d->vp.hrtf_submix[2];
        bin[3] = d->vp.hrtf_submix[3];
    }

    uint16_t vol[8];
    vol[0] = (uint16_t)vget(vp, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME0);
    vol[1] = (uint16_t)vget(vp, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME1);
    vol[2] = (uint16_t)vget(vp, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME2);
    vol[3] = (uint16_t)vget(vp, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME3);
    vol[4] = (uint16_t)vget(vp, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME4);
    vol[5] = (uint16_t)vget(vp, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME5);
    vol[6] = (uint16_t)(vget(vp, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME6_B11_8) << 8);
    vol[6] |= (uint16_t)(vget(vp, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME6_B7_4) << 4);
    vol[6] |= (uint16_t)vget(vp, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME6_B3_0);
    vol[7] = (uint16_t)(vget(vp, NV_PAVS_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC_VOLUME7_B11_8) << 8);
    vol[7] |= (uint16_t)(vget(vp, NV_PAVS_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB_VOLUME7_B7_4) << 4);
    vol[7] |= (uint16_t)vget(vp, NV_PAVS_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA_VOLUME7_B3_0);

    for (int i = 0; i < 8; i++) {
        dbg->bin[i] = (uint8_t)bin[i];
        dbg->vol[i] = vol[i];
    }

    if (voice_should_mute(v)) return;

    /* Low-pass filter */
    int fmode = vget(vp, NV_PAVS_VOICE_CFG_MISC,
                               NV_PAVS_VOICE_CFG_MISC_FMODE);
    bool lpf = false;
    if (v < MCPX_HW_MAX_3D_VOICES) {
        lpf = (fmode == 1);
    } else {
        lpf = stereo ? (fmode == 1) : (fmode & 1) != 0;
    }
    if (lpf) {
        sv_filter *sv = d->vp.filters[v].svf;
        for (int ch = 0; ch < 2; ch++) {
            uint32_t fcq = *(const uint32_t *)(vp + NV_PAVS_VOICE_TAR_FCA + (ch % channels) * 4);
            int16_t fc = (int16_t)((fcq & NV_PAVS_VOICE_TAR_FCA_FC0) >> ctz32(NV_PAVS_VOICE_TAR_FCA_FC0));
            uint16_t q = (uint16_t)((fcq & NV_PAVS_VOICE_TAR_FCA_FC1) >> ctz32(NV_PAVS_VOICE_TAR_FCA_FC1));
            if (!memo->filter_ok[ch] || memo->fc[ch] != fc || memo->q[ch] != q) {
                memo->fc_f[ch] = clampf(powf(2, fc / 4096.0f), 0.003906f, 1.0f);
                memo->q_f[ch] = clampf(q / (1.0f * 0x8000), 0.079407f, 1.0f);
                setup_svf(&sv[ch], memo->fc_f[ch], memo->q_f[ch], F_LP);
                memo->fc[ch] = fc;
                memo->q[ch] = q;
                memo->filter_ok[ch] = true;
            }
            sv[ch].f = memo->fc_f[ch];
            sv[ch].q = memo->q_f[ch];
            sv[ch].op = &sv[ch].l;
        }
    }

    /* Mix into bins: the gains now, the sums with the batch (voice_mix_flush). */
    mix->v = v;
    mix->lpf = lpf;
    mix->channels = (uint8_t)channels;
    mix->ea = ea_value;
    mix->sends = 0;
    mix->ears = false;
    if (v < MCPX_HW_MAX_3D_VOICES) {
        uint32_t direction = vget(vp, NV_PAVS_VOICE_CFG_HRTF_TARGET, NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE);
        mix->channels = 1;              /* its first channel alone */
        if (direction < HRTF_ENTRY_COUNT) {
            uint32_t low = fmode ? vget(vp, NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFFu) : 0;
            mix->ears = true;
            mix->direction = (uint8_t)direction;
            mix->low[0] = (float)(low & 0xFFFFu) / 65536.0f;
            mix->low[1] = (float)(low >> 16) / 65536.0f;
        }
    }
    for (int b = 0; b < 8; b++) {
        float g = ea_value * attenuate(vol[b]) / (float)(1 << d->vp.submix_headroom[bin[b]]);
        mix->vol[b] = vol[b];
        mix->bin[b] = (uint8_t)bin[b];
        if (!(s_bins_mixed >> bin[b] & 1) || (v < MCPX_HW_MAX_3D_VOICES && b < 4 && !mix->ears)) g = 0.0f;
        mix->sent[b] = s_sent[v][b];
        mix->gain[b] = s_sent[v][b] = g;
        if (g != 0.0f || mix->sent[b] != 0.0f) mix->sends |= 1u << b;
    }
    if (++s_mix_count == VOICE_MIX_MAX)
        voice_mix_flush(d, mixbins, sample_buf);

    (void)voice_list;
}

/* ============================================================
 * VP Frame - Process all voice lists
 *
 * Simplified single-threaded version (no worker threads initially)
 * ============================================================ */

/* RE-SoT: F6 diagnostics. Voices the last VP frame found active, per list
 * (2D, 3D, multipass), how many of them stream (SSL data type), how many a
 * DirectSound lock kept out of the mix, and how many VP frames have run.
 * Written by the APU thread once a frame, read by the window thread. */
static volatile int s_vp_diag[6];   /* one writer: the APU thread */
int xbox_DiagAudio(int *out, int n)
{
    int i;
    for (i = 0; i < n && i < 6; i++) out[i] = (int)s_vp_diag[i];
    return i;
}

extern volatile LONG g_apu_writers; /* reWW: apu_core.c */
void apu_let_writers_in(MCPXAPUState *d);
VP_HOT void mcpx_apu_vp_frame(MCPXAPUState *d,
                        float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    int active[3] = {0, 0, 0}, streams = 0, locked = 0;
    memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));

    /* RE-SoT: do not generate another idle request until DirectSound has
     * serviced the current one and released FECTL (both XBE ISRs above). */
    if ((d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE) !=
            NV_PAPU_FECTL_FEMETHMODE_FREE_RUNNING)
        return;

    s_bins_mixed = (s_multipass_seen || d->regs[NV_PAPU_TVLMP] != 0xFFFF || mcpx_apu_sound_log())
                 ? 0xFFFFFFFFu : VP_BINS_HEARD;   /* reWW */
    if (mcpx_apu_sound_log()) sound_log_second(d);

    for (int list = 0; list < 3; list++) {
        hwaddr top, current, next;
        top = voice_list_regs[list].top;
        current = voice_list_regs[list].current;
        next = voice_list_regs[list].next;

        d->regs[current] = d->regs[top];

        for (int i = 0; d->regs[current] != 0xFFFF; i++) {
            if (i >= MCPX_HW_MAX_VOICES) {
                DPRINTF("Voice list contains invalid entry!\n");
                break;
            }

            uint16_t v = (uint16_t)d->regs[current];
            d->regs[next] = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);

            if (!voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE)) {
                fe_method(d, SE2FE_IDLE_VOICE, v);
                /* RE-SoT: preserve the first trap, its current/next cursors
                 * and handle. Continuing the scan overwrote the request. */
                if ((d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE) ==
                        NV_PAPU_FECTL_FEMETHMODE_TRAPPED)
                    goto vp_done;
            } else {
                /* RE-SoT: xemu's voice_work_dispatch waits while DirectSound
                 * holds a voice locked (NV1BA0_PIO_VOICE_LOCK) to rewrite its
                 * SSL/buffer state; this port mixed it anyway, mid-update.
                 * Wait briefly (the wait releases d->lock, which voice_lock
                 * needs), then leave a still-locked voice for the next frame. */
                int waits = 0;
                while (is_voice_locked(d, v) && waits++ < 2) {
                    voice_mix_flush(d, mixbins, d->vp.sample_buf);
                    qemu_cond_timedwait(&d->cond, &d->lock, 1);
                }
                active[list]++;
                if (voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                   NV_PAVS_VOICE_CFG_FMT_DATA_TYPE))
                    streams++;
                if (!is_voice_locked(d, v))
                    voice_process(d, mixbins, d->vp.sample_buf, v, list);
                else
                    locked++;
            }
            /* reWW: a register write waiting (the title thread, in DirectSound)
             * goes in now, between voices, as during the locked-voice wait
             * above, instead of after the whole scan: the frame thread runs
             * eight sub-frames back to back, so a burst of writes each waited
             * out one full scan (Ryujinx LOCKSUM diag: ~1 s of every 10 s in
             * the deck fight). It then stays out for the rest of the burst. */
            if (g_apu_writers) {
                voice_mix_flush(d, mixbins, d->vp.sample_buf);
                apu_let_writers_in(d);
            }
            d->regs[current] = d->regs[next];
        }
    }

vp_done: /* RE-SoT: a trapped scan still finishes this sub-frame's mix. */
    voice_mix_flush(d, mixbins, d->vp.sample_buf);
    s_vp_diag[0] = active[0]; s_vp_diag[1] = active[1]; s_vp_diag[2] = active[2];
    s_vp_diag[3] = streams; s_vp_diag[4] = locked;
    s_vp_diag[5]++;

    /* VP monitor output */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        int16_t isamp[NUM_SAMPLES_PER_FRAME * 2];
        src_float_to_short_array((float *)d->vp.sample_buf, isamp,
                                 NUM_SAMPLES_PER_FRAME * 2);
        int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            d->monitor.frame_buf[off + i][0] += isamp[2 * i];
            d->monitor.frame_buf[off + i][1] += isamp[2 * i + 1];
        }
        memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
        memset(mixbins, 0, sizeof(float) * NUM_MIXBINS * NUM_SAMPLES_PER_FRAME);
    }
}

/* ============================================================
 * VP Init / Finalize / Reset
 * ============================================================ */

void mcpx_apu_vp_init(MCPXAPUState *d)
{
    /* Single-threaded - no worker dispatch needed */
    (void)d;
}

void mcpx_apu_vp_finalize(MCPXAPUState *d)
{
    (void)d;
}

void mcpx_apu_vp_reset(MCPXAPUState *d)
{
    d->vp.ssl_base_page = 0;
    d->vp.hrtf_headroom = 0;
    memset(d->vp.ssl, 0, sizeof(d->vp.ssl));
    memset(d->vp.hrtf_submix, 0, sizeof(d->vp.hrtf_submix));
    memset(d->vp.submix_headroom, 0, sizeof(d->vp.submix_headroom));
    memset(d->vp.voice_locked, 0, sizeof(d->vp.voice_locked));
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        /* RE-SoT: reset rates/cached audio when the entire APU is reset too. */
        resot_audio_resampler_reset(&d->vp.filters[v].sample_rate);
        hrtf_filter_init(&d->vp.filters[v].hrtf);
    }
}
