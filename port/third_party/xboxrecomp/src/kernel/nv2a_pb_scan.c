/*
 * Read-only survey of the pushbuffer a title submits.
 *
 * The title builds NV2A commands in guest RAM and advances DMA_PUT; nothing
 * here executes them, so the framebuffer stays black however far the game
 * gets. Before any of that can be made to draw, the question is what it
 * actually asks for -- which methods, on which object classes, how many of
 * them -- because that is the difference between "the existing PGRAPH
 * translator nearly covers this" and "this needs a real one".
 *
 * Purely a reader: it walks the buffer and counts, and never writes to guest
 * memory or to the GPU state. Enabled with RECOMP_PB_SCAN.
 *
 * Pushbuffer encoding (NV20/NV2A), one dword per command header:
 *   (w & 0xE0030003) == 0x00000000  increasing methods
 *   (w & 0xE0030003) == 0x40000000  non-increasing (same method, count params)
 *   (w & 0x00000003) == 0x00000001  jump
 *   (w & 0x00000003) == 0x00000002  call
 *   (w & 0xFFFF0003) == 0x00020000  return
 * For a method header: count = (w >> 18) & 0x7FF, subchannel = (w >> 13) & 7,
 * method = w & 0x1FFC.
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t */
#include <stdlib.h>
#include <string.h>

#ifndef XBOX_CONTIG_BASE
#define XBOX_CONTIG_BASE 0x80000000u   /* physical P is at this + P */
#endif

extern ptrdiff_t xbox_GetMemoryOffset(void);

/* reWW: inline. xbox_memory_layout.c is built without LTO (RESOT_PIN_REGS), so
 * the getter stayed a call -- 72 call sites, several per vertex or per texture
 * lookup; console run 13: ~4% of the executor's samples inside it. Same
 * value, set once in xbox_MemoryLayoutInit before any guest code runs. */
extern ptrdiff_t g_xbox_mem_offset;
#define xbox_GetMemoryOffset() (g_xbox_mem_offset)

#define PB_MAX_METHODS 4096

static struct { uint32_t method, subch, count; } s_seen[PB_MAX_METHODS];
static int s_seen_count;

/* Parse health. An inventory is only worth reading if the walk stayed in step
 * with the command stream: a decoder that desynchronises produces plausible
 * looking method numbers out of parameter data, and the counts then describe
 * nothing. Unrecognised words are the tell. */
static uint32_t s_tot_words, s_tot_unknown, s_tot_jumps, s_tot_segments;
static uint32_t s_tot_calls;

/* Executing is opt-in separately from surveying: a survey is read-only, while
 * the executor writes to guest memory. */
extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
/* RE-SoT: decoder supplies only a bounded, contiguous packet prefix. */
extern uint32_t nv2a_pb_exec_payload(uint32_t subch, uint32_t method,
                                   const uint32_t *data, uint32_t count, int noninc);
extern void nv2a_pb_exec_report(void);
static int s_exec_enabled = -1;

/* RE-SoT: the inventory is a linear search per method word -- tens of
 * millions of compares a frame once a title draws. Only kept when the
 * survey itself was asked for. */
static int s_survey = -1;

/* RE-SoT: retain the scalar inventory/trace path. Batch only pure data and
 * cap it at the same exclusive physical/end boundaries as the scalar walker. */
static uint32_t pb_payload(uint32_t subch, uint32_t method, const uint8_t *mem,
                           uint32_t va, uint32_t end, uint32_t count, int noninc)
{
    uint32_t limit = XBOX_CONTIG_BASE + 0x04000000u - 4;
    if (s_survey < 0) s_survey = getenv("RECOMP_PB_SCAN") != NULL;
    if (!s_exec_enabled || s_survey || subch ||
        !((method >= 0x0B00 && method < 0x0C00) || method == 0x1800 || method == 0x1808 || method == 0x1818)) return 0;
    if (va < XBOX_CONTIG_BASE || va >= limit || end <= va) return 0;
    if (end > va && end < limit) limit = end;
    if (count > (limit-va)/4) count = (limit-va)/4;
    return nv2a_pb_exec_payload(subch,method,(const uint32_t *)(mem+va),count,noninc);
}

static void note(uint32_t subch, uint32_t method)
{
    if (s_survey < 0)
        s_survey = getenv("RECOMP_PB_SCAN") != NULL;
    if (!s_survey)
        return;
    for (int i = 0; i < s_seen_count; i++) {
        if (s_seen[i].method == method && s_seen[i].subch == subch) {
            s_seen[i].count++;
            return;
        }
    }
    if (s_seen_count >= PB_MAX_METHODS) {
        /* Silently dropping past the cap is how a truncated inventory reads as
         * "the title never does that" -- exactly the wrong conclusion when the
         * inventory is being used to decide what to implement. */
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "[PB] method table full at %d -- inventory is"
                            " truncated\n", PB_MAX_METHODS);
        }
    }
    if (s_seen_count < PB_MAX_METHODS) {
        s_seen[s_seen_count].method = method;
        s_seen[s_seen_count].subch  = subch;
        s_seen[s_seen_count].count  = 1;
        s_seen_count++;
    }
}

/* NV097 (Kelvin 3D class) methods worth naming. The point of the survey is to
 * decide what a translator has to implement, and a bare method number does not
 * answer that -- "0x1808 x412" only means something once it reads
 * INLINE_ARRAY. Unnamed ones still get counted. */
static const struct { uint32_t m; const char *name; } NV097_NAMES[] = {
    { 0x0000, "SET_OBJECT" },
    { 0x0100, "NO_OPERATION" },
    { 0x0104, "SET_WARNING_ENABLE" },
    { 0x0130, "SET_FLIP_READ" },
    { 0x0200, "SET_SURFACE_CLIP_HORIZONTAL" },
    { 0x0204, "SET_SURFACE_CLIP_VERTICAL" },
    { 0x0208, "SET_SURFACE_FORMAT" },
    { 0x020C, "SET_SURFACE_PITCH" },
    { 0x0210, "SET_SURFACE_COLOR_OFFSET" },
    { 0x0214, "SET_SURFACE_ZETA_OFFSET" },
    { 0x0300, "SET_ALPHA_TEST_ENABLE" },
    { 0x0304, "SET_BLEND_ENABLE" },
    { 0x030C, "SET_DEPTH_TEST_ENABLE" },
    { 0x0310, "SET_DITHER_ENABLE" },
    { 0x0314, "SET_LIGHTING_ENABLE" },
    { 0x033C, "SET_CULL_FACE_ENABLE" },
    { 0x0340, "SET_DEPTH_MASK" },
    { 0x0350, "SET_CLEAR_DEPTH_VALUE" },
    { 0x1D8C, "SET_CLEAR_DEPTH" },
    { 0x1D90, "SET_COLOR_CLEAR_VALUE" },
    { 0x1D94, "CLEAR_SURFACE" },
    { 0x1D6C, "SET_ZSTENCIL_CLEAR" },
    { 0x0B80, "SET_TRANSFORM_PROGRAM" },
    { 0x0B00, "SET_TRANSFORM_CONSTANT" },
    { 0x1720, "SET_VERTEX_DATA_ARRAY_OFFSET" },
    { 0x1760, "SET_VERTEX_DATA_ARRAY_FORMAT" },
    { 0x17FC, "SET_BEGIN_END" },
    { 0x1800, "ARRAY_ELEMENT16" },
    { 0x1808, "INLINE_ARRAY" },
    { 0x1810, "DRAW_ARRAYS" },
    { 0x1B00, "SET_TEXTURE_OFFSET" },
    { 0x1B04, "SET_TEXTURE_FORMAT" },
    { 0x1B08, "SET_TEXTURE_ADDRESS" },
    { 0x1B0C, "SET_TEXTURE_CONTROL0" },
    { 0x1B14, "SET_TEXTURE_IMAGE_RECT" },
    { 0x0FD8, "SET_COMBINER_*" },
    { 0x0000, NULL },
};

static const char *nv097_name(uint32_t m)
{
    int i;
    for (i = 0; NV097_NAMES[i].name; i++)
        if (NV097_NAMES[i].m == m)
            return NV097_NAMES[i].name;
    return "";
}

void nv2a_pb_scan_report(void)
{
    int i;

#if defined(__SWITCH__)
    /* RE-SoT: on the executor thread this developer report (texture use,
     * coverage, a surface dump) stalls rendering ~100 ms every report;
     * the console asks for it only with RESOT_PB_REPORT=1. */
    if (s_exec_enabled > 0 && getenv("RESOT_PB_REPORT")) {
#else
    if (s_exec_enabled > 0) {
#endif
        nv2a_pb_exec_report();
        fprintf(stderr, "[PB] %u pushbuffer calls followed\n", s_tot_calls);
    }
    if (!s_seen_count || !getenv("RECOMP_PB_SCAN"))
        return;
    fprintf(stderr, "[PB] %u segments, %u words, %u jumps, %u calls,"
                    " %u unrecognised -- %d distinct (subchannel, method)"
                    " pairs\n",
            s_tot_segments, s_tot_words, s_tot_jumps, s_tot_calls,
            s_tot_unknown, s_seen_count);
    for (i = 0; i < s_seen_count; i++)
        fprintf(stderr, "  [PB]   subch %u  method 0x%04X  x%-6u %s\n",
                s_seen[i].subch, s_seen[i].method, s_seen[i].count,
                nv097_name(s_seen[i].method));
    fflush(stderr);
}

/* Walk commands from va to end_va. Returns the words consumed.
 *
 * A CALL runs a subroutine -- a pushbuffer somewhere else in memory -- up to
 * its RETURN, then carries on after the CALL. This used to skip CALLs, which
 * was invisible until a title used them for real: RenderWare on the Xbox
 * compiles static geometry into pushbuffers and draws it with a CALL, so the
 * whole race track went missing from Burnout 3's main view while the
 * geometry it submits inline (environment maps, the HUD) drew fine.
 * The NV2A has one level of subroutine, so a CALL inside a call is not
 * followed. Addresses are physical, like PUT's, and reach guest memory the
 * same way: through the contiguous window. */
/* RE-SoT: where a walk left physical memory, and the command word that sent
 * it there, the first few times: a stream that leads off the end of RAM has
 * been misread or overwritten, and this is where to start looking. */
static uint32_t s_last_word, s_last_word_va;

/* RE-SoT: the walk's recent past, printed once at the first sign that it has lost
 * the stream, to show where a packet stopped matching what the title wrote. */
#define PB_RECENT_WORDS 32768u
static struct { uint32_t va, word; } s_recent_words[PB_RECENT_WORDS];
static struct { uint32_t start, put; } s_recent_segments[16];
static uint32_t s_recent_word, s_recent_segment, s_recent_segment_word;

/* RE-SoT: set by every "stream lost" signal (this function's callers); the walk
 * then abandons the rest of its segment and resumes at the next PUT, a command
 * boundary the title wrote. Executing on past the point of loss ran the payload
 * as commands: console 2026-12-03, a new area after 50,547 flips, while the
 * executor was stalled 0.5 s building pipelines: green screen, bad GET_REPORT
 * and surface addresses, then a fault in put_pixel. */
extern uint32_t g_pb_param_va;
static volatile int s_pb_lost;
int nv2a_pb_stream_lost(void) { return s_pb_lost; }
static uint32_t s_pb_lost_segments, s_pb_force_at;

void nv2a_pb_dump_recent(const char *why)
{
    static int done;   /* RE-SoT (2026-12-08): the first 4 losses, was the first only */
    s_pb_lost = 1;
    if (done >= 4) return;
    done++;
    fprintf(stderr, "[PB] stream lost (%s). Segments, oldest first:\n", why);
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t at = (s_recent_segment + i) & 15u;
        fprintf(stderr, "[PB]   %08X -> %08X\n", s_recent_segments[at].start, s_recent_segments[at].put);
    }
    if (g_pb_param_va) {     /* reT2T: the words up to the one being run, from the ring (nv2a_pb_exec_pairs keeps no copy) */
        const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
        for (uint32_t at = g_pb_param_va - 4 * 63; at != g_pb_param_va + 4; at += 4)
            if (at >= XBOX_CONTIG_BASE) fprintf(stderr, "[PB]   ring %08X: %08X\n", at, *(const uint32_t *)(mem + at));
    }
    /* The current segment: its start and its last words. A JUMP or CALL anywhere
     * in it is printed too, as those are what can carry the walk past PUT. */
    {
        uint32_t n = (s_recent_word - s_recent_segment_word) & (PB_RECENT_WORDS - 1u);
        fprintf(stderr, "[PB] Current segment, %u headers and control words:\n", n);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t at = (s_recent_segment_word + i) & (PB_RECENT_WORDS - 1u);
            uint32_t w = s_recent_words[at].word;
            if (i < 32 || i + 64 >= n || (w & 3u) || (w & 0xE0000003u) == 0x20000000u ||
                    ((w & 0x1FFCu) >= 0x1FF0u))
                fprintf(stderr, "[PB]   %08X: %08X\n", s_recent_words[at].va, w);
        }
    }
}

static void pb_left_memory(uint32_t va, int in_call)
{
    static unsigned shown;
    nv2a_pb_dump_recent("walk left physical memory");
    if (shown++ < 12)
        fprintf(stderr, "  [PB] walk left physical memory at 0x%08X (%s), after word"
                        " %08X at 0x%08X\n", va, in_call ? "in a CALL" : "ring",
                s_last_word, s_last_word_va);
}

static uint32_t pb_walk(uint32_t va, uint32_t end_va, int in_call,
                        uint32_t *jumps, uint32_t *unknown)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t words = 0;

    while (va < end_va && words < 0x100000u && !s_pb_lost) {
        uint32_t w;
        /* RE-SoT: the same bound as pb_scan_to. A CALL or a JUMP inside one
         * can name a physical address past the 64 MB the contiguous window
         * maps; reading it faulted the ack thread (xbox-demo, hourglass room
         * 0103_Hourglass, at 0x8DA53F24 and 0x8E7EF754, also in the
         * committed build). The GPU would have fetched nothing there. */
        if (va < XBOX_CONTIG_BASE || va >= XBOX_CONTIG_BASE + 0x04000000u - 4) {
            pb_left_memory(va, in_call);
            break;
        }
        w = *(const uint32_t *)(mem + va);
        va += 4;
        words++;

        if ((w & 3u) == 1u || (w & 0xE0000003u) == 0x20000000u) {
            uint32_t target = (w & 3u) == 1u ? (w & 0xFFFFFFFCu)
                                             : (w & 0x1FFFFFFCu);
            (*jumps)++;
            s_last_word = w; s_last_word_va = va - 4;
            if (!in_call)
                break;                        /* the ring: a jump ends it */
            va = XBOX_CONTIG_BASE | (target & 0x0FFFFFFFu);
            end_va = va + 0x400000u;
            continue;
        }
        if ((w & 0xFFFF0003u) == 0x00020000u) {  /* RETURN */
            if (in_call)
                break;
            continue;
        }
        if ((w & 3u) == 2u) {                    /* CALL */
            if (!in_call) {
                uint32_t sub = XBOX_CONTIG_BASE | ((w & 0xFFFFFFFCu) & 0x0FFFFFFFu);
                s_last_word = w; s_last_word_va = va - 4;
                s_tot_calls++;
                words += pb_walk(sub, sub + 0x400000u, 1, jumps, unknown);
            }
            continue;
        }
        if ((w & 0x00030003u) == 0u) {
            uint32_t count  = (w >> 18) & 0x7FFu;
            uint32_t subch  = (w >> 13) & 7u;
            uint32_t method =  w & 0x1FFCu;
            int noninc = (w & 0xE0000000u) == 0x40000000u;

            /* RE-SoT: bulk data never crosses END, RAM or a method boundary. */
            uint32_t consumed = pb_payload(subch,method,mem,va,end_va,count,noninc);
            va += consumed*4; words += consumed;
            for (uint32_t i = consumed; i < count && va < end_va && !s_pb_lost
                     && va < XBOX_CONTIG_BASE + 0x04000000u - 4; i++) {
                uint32_t m = noninc ? method : method + i * 4;
                note(subch, m);
                /* Same walk, two consumers: the survey counts, the executor
                 * acts. Keeping them on one decode means they can never
                 * disagree about what the stream said. */
                if (s_exec_enabled)
                    nv2a_pb_exec_method(subch, m,
                                        *(const uint32_t *)(mem + va));
                va += 4;
                words++;
            }
            continue;
        }
        (*unknown)++;
    }
    return words;
}

/* RE-SoT: walk from one PUT to the next, following JUMPs like the GPU.
 *
 * A PUT is always on a command boundary, so the stream from the previous PUT
 * reaches the new one exactly; a JUMP on the way (the ring's wrap, or a hop
 * over space the title reserved) just moves the read position. The budget is
 * what stops a corrupt stream rather than an address comparison. */
#if defined(_WIN32)
#include <windows.h>
#elif (defined(__ANDROID__) || defined(__SWITCH__))
/* RE-SoT: use the host clock for Android's executor diagnostics too. */
#include "../platform/win32_compat.h"
#endif
uint64_t g_nv2a_exec_ticks;     /* RE-SoT: QPC ticks spent in nv2a_pb_scan_to */
uint32_t g_nv2a_scan_serial;    /* RE-SoT: one per executed segment (hw_span_hash) */

static void pb_scan_to(uint32_t start_va, uint32_t put_va);

/* RE-SoT (console run 49, 2026-12-06): the remaining lost streams all broke on the
 * word right after the title's last token of a frame (DIRECT_FLIP/COLOR, PUSHBUFFER),
 * and an "unknown immediate token" there named a slot executed ~1800 tokens earlier:
 * the word read was the PREVIOUS lap's, i.e. not yet rewritten when the executor read
 * it, although PUT was past it. Until that is understood: a word that cannot be right
 * (a JUMP or CALL out of physical memory, a token with no slot) is read again for up
 * to 4 ms before the rest of the segment is given up, and the outcome is logged
 * ("[PB] settle"), which tells a late write (recovered) from a real overwrite. */
uint32_t g_pb_param_va;   /* the ring word the method being executed came from, or 0 */
static unsigned s_settle_tries, s_settle_fixed;
uint32_t nv2a_pb_settle_word(uint32_t va, uint32_t w, const char *what)
{
#if defined(_WIN32) || (defined(__ANDROID__) || defined(__SWITCH__))
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    LARGE_INTEGER f, t0, t;
    uint32_t now = w;
    unsigned spins = 0;
    long long us;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    t = t0;
    for (;;) {
        MemoryBarrier();
        now = *(volatile const uint32_t *)(mem + va);
        if (now != w) break;
        QueryPerformanceCounter(&t);
        if ((t.QuadPart - t0.QuadPart) * 250 > f.QuadPart) break;   /* 4 ms */
        if (++spins > 64) Sleep(0);
    }
    if (now != w) QueryPerformanceCounter(&t);
    us = f.QuadPart ? (long long)((t.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart) : 0;
    s_settle_tries++;
    if (now != w) s_settle_fixed++;
    if (s_settle_tries <= 32)
        fprintf(stderr, "[PB] settle: %s at %08X was %08X, %s %08X after %lld us (%u of %u recovered)\n",
                what, va, w, now != w ? "became" : "still", now, us, s_settle_fixed, s_settle_tries);
    return now;
#else
    (void)va; (void)what;
    return w;
#endif
}
static int pb_control_out_of_memory(uint32_t w)
{
    uint32_t target;
    if ((w & 3u) == 1u || (w & 3u) == 2u) target = w & 0xFFFFFFFCu;
    else if ((w & 0xE0000003u) == 0x20000000u) target = w & 0x1FFFFFFCu;
    else return 0;
    return (target & 0x0FFFFFFFu) >= 0x04000000u - 4;
}

void nv2a_pb_scan_to(uint32_t start_va, uint32_t put_va)
{
#if defined(_WIN32) || (defined(__ANDROID__) || defined(__SWITCH__))
    /* RE-SoT: Android previously reported zero executor time, producing
     * negative exclusive timings and misleading performance attribution. */
    LARGE_INTEGER t0, t1;
    g_nv2a_scan_serial++;
    QueryPerformanceCounter(&t0);
    pb_scan_to(start_va, put_va);
    QueryPerformanceCounter(&t1);
    g_nv2a_exec_ticks += (uint64_t)(t1.QuadPart - t0.QuadPart);
#else
    pb_scan_to(start_va, put_va);
#endif
}

static void pb_scan_to(uint32_t start_va, uint32_t put_va)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t va = start_va, words = 0, jumps = 0, unknown = 0;

    if (s_exec_enabled < 0)
        s_exec_enabled = getenv("RECOMP_PB_EXEC") != NULL;
    if (!s_exec_enabled && !getenv("RECOMP_PB_SCAN"))
        return;
    s_recent_segments[s_recent_segment & 15u].start = start_va;
    s_recent_segments[s_recent_segment & 15u].put = put_va;
    s_recent_segment = (s_recent_segment + 1) & 15u;
    s_recent_segment_word = s_recent_word;
    s_pb_lost = 0;
    {   /* RE-SoT: test hook, RESOT_PB_FORCE_LOST=N: every Nth segment is
         * declared lost after 64 words, to exercise the recovery below. */
        static int force = -1;
        if (force < 0) { const char *e = getenv("RESOT_PB_FORCE_LOST"); force = e ? atoi(e) : 0; }
        if (force > 0 && s_tot_segments % (uint64_t)force == (uint64_t)force - 1)
            s_pb_force_at = 64;
        else
            s_pb_force_at = 0;
    }
    if (s_survey < 0) s_survey = getenv("RECOMP_PB_SCAN") != NULL;
    const int plain = s_exec_enabled > 0 && !s_survey && !s_pb_force_at;
    while (va != put_va && words < 0x100000u && !s_pb_lost) {
        uint32_t w;

        if (va < XBOX_CONTIG_BASE || va >= XBOX_CONTIG_BASE + 0x04000000u - 4) {
            pb_left_memory(va, 0);
            break;                               /* left physical memory */
        }
        if (s_pb_force_at && words == s_pb_force_at) {
            nv2a_pb_dump_recent("forced (RESOT_PB_FORCE_LOST)");
            break;
        }
        w = *(const uint32_t *)(mem + va);
        __builtin_prefetch(mem + va + 128);
        if (plain) {
            /* reT2T: a run of "one method, one word" commands (nv2a_pb_exec.c); only its first word is kept for the report
             * of a lost stream, which reads the rest from the ring itself. */
            extern uint32_t nv2a_pb_exec_pairs(const uint32_t *w, uint32_t words, uint32_t va);
            uint32_t end = put_va > va ? put_va : XBOX_CONTIG_BASE + 0x04000000u - 4, n;
            if (end > XBOX_CONTIG_BASE + 0x04000000u - 4) end = XBOX_CONTIG_BASE + 0x04000000u - 4;
            n = nv2a_pb_exec_pairs((const uint32_t *)(mem + va), (end - va) / 4, va);
            if (n) {
                s_recent_words[s_recent_word].va = va;
                s_recent_words[s_recent_word].word = w;
                s_recent_word = (s_recent_word + 1) & (PB_RECENT_WORDS - 1u);
                va += n * 4; words += n;
                continue;
            }
        }
        if (pb_control_out_of_memory(w))
            w = nv2a_pb_settle_word(va, w, "control word");
        s_recent_words[s_recent_word].va = va;
        s_recent_words[s_recent_word].word = w;
        s_recent_word = (s_recent_word + 1) & (PB_RECENT_WORDS - 1u);
        va += 4;
        words++;
        if ((w & 3u) == 1u || (w & 0xE0000003u) == 0x20000000u) {    /* JUMP */
            uint32_t target = (w & 3u) == 1u ? (w & 0xFFFFFFFCu)
                                             : (w & 0x1FFFFFFCu);
            s_last_word = w; s_last_word_va = va - 4;
            va = XBOX_CONTIG_BASE | (target & 0x0FFFFFFFu);
            jumps++;
            continue;
        }
        if ((w & 0xFFFF0003u) == 0x00020000u)                        /* RETURN */
            continue;
        if ((w & 3u) == 2u) {                                        /* CALL */
            uint32_t sub = XBOX_CONTIG_BASE | ((w & 0xFFFFFFFCu) & 0x0FFFFFFFu);
            s_last_word = w; s_last_word_va = va - 4;
            s_tot_calls++;
            words += pb_walk(sub, sub + 0x400000u, 1, &jumps, &unknown);
            continue;
        }
        if ((w & 0x00030003u) == 0u) {
            uint32_t count  = (w >> 18) & 0x7FFu;
            uint32_t subch  = (w >> 13) & 7u;
            uint32_t method =  w & 0x1FFCu;
            int noninc = (w & 0xE0000000u) == 0x40000000u;
            uint32_t i;

            /* RE-SoT: PUT can be behind va across a ring jump. Only a PUT
             * ahead of this payload truncates the original scalar loop. */
            i = pb_payload(subch,method,mem,va,
                           put_va < va ? XBOX_CONTIG_BASE+0x04000000u-4 : put_va,count,noninc);
            va += i*4; words += i;
            for (; i < count && va != put_va && !s_pb_lost
                        && va < XBOX_CONTIG_BASE + 0x04000000u - 4; i++) {
                uint32_t m = noninc ? method : method + i * 4;
                note(subch, m);
                if (s_exec_enabled) {
                    g_pb_param_va = va;
                    nv2a_pb_exec_method(subch, m, *(const uint32_t *)(mem + va));
                    g_pb_param_va = 0;
                }
                va += 4;
                words++;
            }
            continue;
        }
        unknown++;
    }
    if (s_pb_lost) {
        /* The caller still sets GET to this segment's PUT, so the next walk
         * starts on a boundary again. Tokens in the skipped words are never
         * executed; their slots stay taken (a few, of tens of thousands), and
         * a skipped flip is released by nv2a_direct_flip_wait's timeout. */
        s_pb_lost = 0;
        if (s_pb_lost_segments++ < 32)
            fprintf(stderr, "[PB] lost stream: rest of segment %08X -> %08X skipped at %08X"
                    " (%u so far)\n", start_va, put_va, va, s_pb_lost_segments);
    }
    s_tot_words += words;
    s_tot_unknown += unknown;
    s_tot_jumps += jumps;
    s_tot_segments++;
}

void nv2a_pb_scan(uint32_t start_va, uint32_t end_va)
{
    uint32_t words, jumps = 0, unknown = 0;

    if (s_exec_enabled < 0)
        s_exec_enabled = getenv("RECOMP_PB_EXEC") != NULL;
    static int scan = -1;
    if (scan < 0)
        scan = getenv("RECOMP_PB_SCAN") != NULL;
    if (!(scan || s_exec_enabled) || end_va <= start_va)
        return;
    if (end_va - start_va > 0x400000u)        /* a sane single-frame bound */
        end_va = start_va + 0x400000u;

    words = pb_walk(start_va, end_va, 0, &jumps, &unknown);

    s_tot_words += words;
    s_tot_unknown += unknown;
    s_tot_jumps += jumps;
    s_tot_segments++;
}
