/* reSOT (Switch): the device-register accesses of the rewritten lifted code
 * (compat/mmio_switch.h, tools/mmio_rewrite.py), without page-fault traps.
 *
 *   0xFD000000-0xFDFFFFFF  NV2A registers (the lifted Direct3D code): plain
 *                          memory, plus the hardware behaviour D3D's
 *                          handshakes need, below
 *   0xFE800000-0xFE833FFF  APU registers, voice processor and the effects DSP's
 *                          X memory: the APU model (apu_core.c), as the trap
 *                          path did
 *   0xFEC00000-0xFEC00FFF  AC'97: plain memory, and a write completes a
 *                          channel reset at once, as the write trap did
 *                          (DirectSound reads the control byte once, right
 *                          after writing RR, and spins on that value)
 *   the rest               plain memory (the zeroed apertures)
 *
 * NV2A. On the other hosts D3D's register handshakes are completed by the
 * runtime's ack thread, which polls the aperture every millisecond. Horizon
 * schedules a guest thread that busy-waits on such a bit ahead of that thread
 * for up to a 10 ms quantum per wait. D3D's present (sub_003725F0 in retail)
 * acknowledges the vblank -- writes PCRTC_INTR_0 -- and spins until
 * PMC_INTR_0 says no PCRTC interrupt is pending: on the console it spent 94%
 * of a core there and the game ran at 3-4 fps. Here the registers behave as
 * the hardware's do, so such a wait ends on its first test:
 *   - the block interrupt registers are write-1-to-clear;
 *   - PMC_INTR_0 reads as the summary of the blocks' pending bits;
 *   - the PFB flush kick reads as done, and the PFIFO "empty" bits as set.
 * The ack thread keeps doing what it does for code that is not rewritten. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <switch.h>

#include "apu.h"

extern ptrdiff_t g_xbox_mem_offset;
extern MCPXAPUState *g_apu_state;
extern void xbox_Ac97AfterWrite(void);

#define APU_BASE   0xFE800000u
#define APU_TRAP   0x00034000u      /* registers, VP, the GP DSP's X memory (apu_dsp.c); the rest of GP/EP is RAM */
#define AC97_BASE  0xFEC00000u
#define AC97_BYTES 0x00001000u
#define NV2A_BASE  0xFD000000u
#define NV2A_BYTES 0x01000000u

static volatile unsigned long s_apu_accesses;
unsigned long resot_mmio_apu_accesses(void) { return s_apu_accesses; }

static void *host(uint32_t va) { return (void *)((uintptr_t)va + (uintptr_t)g_xbox_mem_offset); }
static volatile uint32_t *reg(uint32_t off) { return (volatile uint32_t *)host(NV2A_BASE + off); }

/* ── NV2A ─────────────────────────────────────────────────────── */

#define PMC_INTR_0     0x000100u
#define PBUS_INTR_0    0x001100u
#define PFIFO_INTR_0   0x002100u
#define PGRAPH_INTR    0x400100u
#define PCRTC_INTR_0   0x600100u
#define PFB_FLUSH      0x100410u
#define PFB_FLUSH_BUSY 0x00010000u
/* Not the video overlay's BUFFER/STOP handshake (0x008700): fb_present.c's
 * overlay_tick must see the STOP write to turn its overlay off; answering
 * BUFFER here let D3D move on first and the movie stayed over the game. The
 * spin it costs at a movie's end yields every 64 reads (note_repeat). */

/* Each block's interrupt register and its PMC_INTR_0 summary bit. */
static const struct { uint32_t off, pmc_bit; } s_blocks[] = {
    { PBUS_INTR_0,  1u << 28 },
    { PFIFO_INTR_0, 1u << 8 },
    { PGRAPH_INTR,  1u << 12 },
    { PCRTC_INTR_0, 1u << 24 },
};

static uint32_t pmc_summary(void)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < sizeof s_blocks / sizeof s_blocks[0]; i++)
        if (*reg(s_blocks[i].off)) v |= s_blocks[i].pmc_bit;
    return v;
}

/* Polls per register, for the [MMIO] line (resot_mmio_report): a register read
 * thousands of times a second is a handshake that is still waiting. */
#define POLL_SLOTS 64
static struct { uint32_t off; uint32_t reads; } s_polls[POLL_SLOTS];
static void count_poll(uint32_t off)
{
    unsigned i = (off >> 2) * 2654435761u >> 26;
    if (s_polls[i].off != off) { s_polls[i].off = off; s_polls[i].reads = 0; }
    s_polls[i].reads++;
}

/* The same register read over and over by one thread: a wait. Give the other
 * threads the core now and then instead of the whole quantum. */
static __thread uint32_t t_last_off = ~0u, t_repeats;
static void note_repeat(uint32_t off)
{
    if (off != t_last_off) { t_last_off = off; t_repeats = 0; return; }
    if (++t_repeats % 64 == 0) svcSleepThread(-2);   /* yield to any thread, any core */
}

static uint32_t nv2a_read32(uint32_t off)
{
    uint32_t v;
    count_poll(off);
    note_repeat(off);
    switch (off) {
    case PMC_INTR_0:
        return pmc_summary();
    case PFB_FLUSH:
        v = *reg(off);
        if (v & PFB_FLUSH_BUSY) __atomic_fetch_and(reg(off), ~PFB_FLUSH_BUSY, __ATOMIC_SEQ_CST);
        return v & ~PFB_FLUSH_BUSY;          /* the flush is done */
    case 0x002400u: case 0x003214u:          /* PFIFO RUNOUT / CACHE1 status: empty */
        return *reg(off) | 0x10u;
    default:
        return *reg(off);
    }
}

static int nv2a_write32(uint32_t off, uint32_t value)
{
    for (unsigned i = 0; i < sizeof s_blocks / sizeof s_blocks[0]; i++)
        if (off == s_blocks[i].off) {        /* write 1 to clear */
            __atomic_fetch_and(reg(off), ~value, __ATOMIC_SEQ_CST);
            return 1;
        }
    if (off == PMC_INTR_0) return 1;         /* a summary: nothing to store */
    return 0;
}

void resot_mmio_report(void)
{
    char line[400];
    int len = snprintf(line, sizeof line, "[MMIO] NV2A polls/5s:");
    int shown = 0;
    for (int pass = 0; pass < 4; pass++) {   /* the four most-read registers */
        unsigned best = POLL_SLOTS;
        for (unsigned i = 0; i < POLL_SLOTS; i++)
            if (s_polls[i].reads > 1000 && (best == POLL_SLOTS || s_polls[i].reads > s_polls[best].reads))
                best = i;
        if (best == POLL_SLOTS) break;
        len += snprintf(line + len, sizeof line - (size_t)len, " 0x%06X=%u", (unsigned)s_polls[best].off,
                        (unsigned)s_polls[best].reads);
        s_polls[best].reads = 0;
        shown++;
    }
    for (unsigned i = 0; i < POLL_SLOTS; i++) s_polls[i].reads = 0;
    if (shown) fprintf(stderr, "%s\n", line);
}

/* ── entry points ─────────────────────────────────────────────── */

uint32_t resot_mmio_read(uint32_t va, int size)
{
    uint32_t v = 0;
    if (va - NV2A_BASE < NV2A_BYTES) {
        uint32_t off = va - NV2A_BASE, word = nv2a_read32(off & ~3u);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* acquire: e.g. GET before reusing the ring */
        return size == 4 ? word : (word >> ((off & 3u) * 8)) & (size == 2 ? 0xFFFFu : 0xFFu);
    }
    if (va - APU_BASE < APU_TRAP && g_apu_state) {
        s_apu_accesses++;
        return (uint32_t)mcpx_apu_mmio_read(g_apu_state, va - APU_BASE, (unsigned)size);
    }
    memcpy(&v, host(va), (size_t)size);
    return v;
}

void resot_mmio_write(uint32_t va, uint32_t value, int size)
{
    if (va - NV2A_BASE < NV2A_BYTES) {
        uint32_t off = va - NV2A_BASE;
        /* Release: ARM makes stores visible out of order. The pushbuffer
         * words must be visible to the executor before DMA_PUT says so. */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (size == 4 && !(off & 3u) && nv2a_write32(off, value)) return;
        memcpy(host(va), &value, (size_t)size);
        return;
    }
    if (va - APU_BASE < APU_TRAP && g_apu_state) {
        s_apu_accesses++;
        mcpx_apu_mmio_write(g_apu_state, va - APU_BASE, value, (unsigned)size);
        return;
    }
    memcpy(host(va), &value, (size_t)size);
    if (va - AC97_BASE < AC97_BYTES) xbox_Ac97AfterWrite();
}
