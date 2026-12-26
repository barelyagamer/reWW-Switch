/* RE-SoT: the direct path's records. Contract and reasons in nv2a_direct.h. */
#define NV_DIRECT_SLOTS 16384
#define NV_DIRECT_BUCKETS 8192

typedef struct NvDirectRecord {
    /* reT2T: one cache line that the title alone reads and writes; records start on a line. */
    struct NvDirectRecord *next;   /* bucket, or the dead list */
    uint32_t va, slot;
    uint64_t hash;                 /* reWW: of indices (direct_list_hash) */
    uint16_t win[8];               /* reWW: direct_list_win of the indices, eight places */
    uint32_t full_flip;            /* reWW: title flip of the last full hash */
    uint32_t prim, count;          /* as draw's, which lie on the executor's line */
    int dead;                      /* left the buckets (changed, or dropped with the tables) */
    volatile uint32_t sent;        /* tokens sent (title); run: tokens executed. Equal: none on its way (direct_reap). They were one
                                    * counter, changed by both threads at every draw, which moved the line from core to core twice. */
    uint32_t used;                 /* title flip of the last draw (direct_age) */
    /* reT2T: and the executor's, what a hit reads first (nv2a_direct.h) */
    uint16_t *indices;
    volatile uint32_t run;
    NvDirectDraw draw;
} NvDirectRecord;
_Static_assert(offsetof(NvDirectRecord, indices) == 64 || sizeof(long) != 8, "the title's line and the executor's");

/* reWW: each indexed draw compared the title's whole index list (~1 KB) with the
 * record's copy, on the title thread (console run 4: memcmp 355 samples under
 * DrawIndexedVertices, ~1.2% of the title's busy time; "0 lists changed" in every
 * console log). Now the title's list is hashed (one read stream, 4 lanes) and
 * compared with the hash taken when the record was made. A change still makes a
 * new record. RESOT_DIRECT_LIST_HASH=0 = old. */
static int direct_list_hash_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_DIRECT_LIST_HASH"); on = !(e && *e == '0'); }
    return on;
}
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
/* reWW: with the CPU's CRC32C instructions, four independent lanes: the
 * multiply chains below were half of DrawIndexedVertices on the console
 * (console run 6 fight, ~1.7% of the title thread; ~750 KB of indices hashed
 * a frame). A changed list still changes some lane (2^-32 chance of a miss
 * for a random change in one lane). */
static inline uint64_t direct_list_hash(const uint8_t *p, uint32_t n)
{
    uint32_t a = 0x9E3779B9u ^ n, b = 0x85EBCA6Bu, c = 0xC2B2AE35u, d = 0x27D4EB2Fu;
    uint64_t w0, w1, w2, w3;
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        a = __crc32cd(a, w0); b = __crc32cd(b, w1); c = __crc32cd(c, w2); d = __crc32cd(d, w3);
    }
    for (; i + 8 <= n; i += 8) { memcpy(&w0, p + i, 8); a = __crc32cd(a, w0); }
    for (; i < n; i++) b = __crc32cb(b, p[i]);
    return ((((uint64_t)a << 32) | b) ^ ((((uint64_t)c << 32) | d) * 0x9E3779B97F4A7C15ull)) + n;
}
#else
static inline uint64_t direct_list_hash(const uint8_t *p, uint32_t n)
{
    uint64_t a = 0x9E3779B97F4A7C15ull ^ n, b = 0xC2B2AE3D27D4EB4Full, c = 0x165667B19E3779F9ull,
             d = 0x27D4EB2F165667C5ull, w0, w1, w2, w3;
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        a = (a ^ w0) * 0x100000001B3ull; b = (b ^ w1) * 0x100000001B3ull;
        c = (c ^ w2) * 0x100000001B3ull; d = (d ^ w3) * 0x100000001B3ull;
        a ^= a >> 29; b ^= b >> 31; c ^= c >> 27; d ^= d >> 33;
    }
    for (; i + 8 <= n; i += 8) { memcpy(&w0, p + i, 8); a = (a ^ w0) * 0x100000001B3ull; a ^= a >> 29; }
    for (; i < n; i++) b = (b ^ p[i]) * 0x100000001B3ull;
    a = (a ^ (b * 0x9E3779B97F4A7C15ull)) * 0xBF58476D1CE4E5B9ull;
    c = (c ^ (d * 0x94D049BB133111EBull)) * 0xBF58476D1CE4E5B9ull;
    return (a ^ (a >> 31)) + 0x9E3779B97F4A7C15ull * (c ^ (c >> 29));
}
#endif

NvDirectDraw *g_nv2a_direct_draw;
void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
static CRITICAL_SECTION s_direct_lock;
static NvDirectRecord *s_direct_bucket[NV_DIRECT_BUCKETS], *s_direct_dead;
static NvDirectRecord *volatile s_direct_slot[NV_DIRECT_SLOTS];
static uint32_t s_direct_free[NV_DIRECT_SLOTS], s_direct_free_count;
static int s_direct_modeval = -1;
volatile int g_nv2a_direct_mode_ro[16] __attribute__((aligned(64))) = { -1 };   /* reWW: one line, read-mostly */
/* reWW: the counters in two blocks of whole cache lines, one written by the title
 * thread, one by the executor. Declared one by one they sat side by side, and each
 * draw moved the shared lines between the two cores (false sharing). */
static struct {
    uint64_t tokens, words, records, changed, full, longs, compared;
    uint64_t pb_runs, pb_records, pb_changed, pb_refused, pb_full, up_refused;
} __attribute__((aligned(64))) s_dt;                     /* title */
static struct {
    uint64_t draws, indices, pb_draws, arrays, ups, up_words;
    uint32_t up_exec_seq;
} __attribute__((aligned(64))) s_dx;                     /* executor */
#define s_direct_tokens s_dt.tokens
#define s_direct_words s_dt.words
#define s_direct_records s_dt.records
#define s_direct_changed s_dt.changed
#define s_direct_full s_dt.full
#define s_direct_long s_dt.longs
#define s_direct_compared s_dt.compared
#define s_direct_pb_runs s_dt.pb_runs
#define s_direct_pb_records s_dt.pb_records
#define s_direct_pb_changed s_dt.pb_changed
#define s_direct_pb_refused s_dt.pb_refused
#define s_direct_pb_full s_dt.pb_full
#define s_direct_up_refused s_dt.up_refused
#define s_direct_draws s_dx.draws
#define s_direct_indices s_dx.indices
#define s_direct_pb_draws s_dx.pb_draws
#define s_direct_arrays s_dx.arrays
#define s_direct_ups s_dx.ups
#define s_direct_up_words s_dx.up_words
#define s_direct_up_exec_seq s_dx.up_exec_seq
extern void nv2a_pb_dump_recent(const char *why);
#define NV_DIRECT_UP_SLOTS 65536 /* more than the ring can hold tokens */
/* RE-SoT: slots are taken by the title thread and returned by the executor, in
 * whatever order, through a ring of free token numbers with one writer at each end:
 * no lock. Most slots are a few dozen words (vertex state 34, combiner 58): those live
 * in the slot itself; only longer ones are allocated. A malloc and a lock per token
 * were about 2% of the title thread's samples (RESOT_PROFILE_MS, retail, 2026-11-02). */
#define NV_DIRECT_UP_INLINE 64
typedef struct { uint32_t prim, words; uint32_t *data; } NvUpHead;
static struct { uint32_t prim, words; uint32_t *data; uint32_t inline_words[NV_DIRECT_UP_INLINE]; } s_direct_up[NV_DIRECT_UP_SLOTS];

/* reWW (2026-12-23, console run 18: nv2a_direct_up_begin 2.5% of the title thread, a third of
 * it on the exclusive store that takes a slot, a fifth behind the arena's lock): the 65536
 * slots above (18 MB) and the 8 MB arena are used in turn, so every token wrote memory last
 * touched ~25 frames ago -- always a miss to DRAM -- and the exclusive store then waited for
 * those misses. The title thread now takes its slots from a small ring that stays in the L2
 * cache, with nothing shared: a slot is free when its data pointer is NULL (the executor's
 * last write to it), and the next slot is simply the next one round. If that one is still in
 * use (the executor is far behind, or a token was lost) the call takes a slot of the old
 * pool instead. Other threads (the loading movie) always use the old pool.
 * A token of this ring is WARM | sequence number, and the slot remembers it: a stale ring
 * word of an earlier lap never matches (the old pool can only tell an empty slot).
 * RESOT_WARM_SLOTS=0: old pool only. */
#define NV_WARM_SLOTS 2048u              /* a power of two */
#define NV_WARM_TOKEN 0x80000000u
static struct { uint32_t prim, words; uint32_t *data; uint32_t token, pad[3]; uint32_t inline_words[NV_DIRECT_UP_INLINE]; }
    __attribute__((aligned(64))) s_warm[NV_WARM_SLOTS];
static struct { uint32_t seq; int on; uint64_t takes, busy; } __attribute__((aligned(64))) s_warm_title = { 0, -1, 0, 0 };
void nv2a_direct_warm_set(int on) { s_warm_title.on = on; }   /* RESOT_SPEED_AB (title: read at every token) */
#if defined(__SWITCH__)
extern int resot_is_title_thread(void);
#endif
static inline NvUpHead *up_slot(uint32_t token)
{
    return (NvUpHead *)(token & NV_WARM_TOKEN ? (void *)&s_warm[token & (NV_WARM_SLOTS - 1)] : (void *)&s_direct_up[token]);
}
/* reT2T: The Two Thrones sends some 5500 slots a frame, and the title is up to two frames ahead whenever the executor is the slower
 * one: the 2048 warm slots were all in use for 70 % of the calls, which then took the old pool (18 MB used in turn: a miss to DRAM on
 * both sides, and an exclusive store). Now the title's slots lie one behind the other in a lane of 4 MB: a head of four words (the
 * token, words, primitive, size of the whole record), then the words. The title alone writes it and its head, the executor alone moves
 * the tail, past each record it has run; both walk through memory in order, which the processor's own prefetcher follows. The token is
 * the record's place counted in fours since the start, so words of an earlier round never match. Two records can be run in the other
 * order (a slot taken, then the collected vertices sent before its token is): the title keeps NV_LANE_MARGIN clear of the tail.
 * Full, too long, or another thread: the slots above. RESOT_LANE=0: only those. */
#define NV_LANE_WORDS (1u << 20)         /* a power of two: 4 MB = some five frames of the busiest scenes */
#define NV_LANE_MARGIN 16384u
#define NV_LANE_MAX 4096u
#define NV_LANE_TOKEN 0xC0000000u
#define IS_LANE(t) ((t) >= NV_LANE_TOKEN)
static uint32_t s_lane[NV_LANE_WORDS] __attribute__((aligned(64)));
static struct { uint32_t head, tail_seen; int on; uint64_t takes, busy; } __attribute__((aligned(64))) s_lane_title = { 0, 0, -1, 0, 0 };
static struct { uint32_t at; } __attribute__((aligned(64))) s_lane_x;  /* the tail: executor writes, title reads when it needs room */
#define s_lane_tail s_lane_x.at
static inline uint32_t *lane_at(uint32_t token) { return s_lane + ((token << 2) & (NV_LANE_WORDS - 1)); }
static inline uint32_t *up_data(uint32_t token) { return IS_LANE(token) ? lane_at(token) + 4 : up_slot(token)->data; }
static inline uint32_t up_words(uint32_t token) { return IS_LANE(token) ? lane_at(token)[1] : up_slot(token)->words; }
static inline uint32_t up_prim(uint32_t token) { return IS_LANE(token) ? lane_at(token)[2] : up_slot(token)->prim; }
static inline uint32_t *lane_take(uint32_t prim, uint32_t words, uint32_t *token)      /* title */
{
    const uint32_t need = 4 + ((words + 3u) & ~3u);
    uint32_t head = s_lane_title.head, pos = head & (NV_LANE_WORDS - 1), *r, t;
    if (pos + need > NV_LANE_WORDS) { head += NV_LANE_WORDS - pos; pos = 0; }
    if (__builtin_expect(head + need - s_lane_title.tail_seen > NV_LANE_WORDS - NV_LANE_MARGIN, 0)) {
        /* acquire: the executor has read the records it left behind */
        s_lane_title.tail_seen = __atomic_load_n(&s_lane_tail, __ATOMIC_ACQUIRE);
        if (head + need - s_lane_title.tail_seen > NV_LANE_WORDS - NV_LANE_MARGIN) { s_lane_title.busy++; return NULL; }
    }
    r = s_lane + pos;
    __builtin_prefetch(r + need + 16, 1);
    t = NV_LANE_TOKEN | (head >> 2);
    r[0] = t; r[1] = words; r[2] = prim; r[3] = need;
    s_lane_title.head = head + need;
    s_lane_title.takes++;
    *token = t;
    return r + 4;
}
/* 25 Dec: the lane is 4 MB used in turn, so always cold, and a quarter of the executor's waits were for its lines: two requests a
 * record, 192 and 256 bytes ahead, left out most of the long ones (constants). Now its lines are asked for one after the other, each
 * once, up to 1 KB past the record being run, and less near the end of what the title has sent (it is writing the lines after that). */
static uint32_t s_lane_front;            /* executor: the first word not asked for yet, counted as token << 2 */
static uint32_t s_ring_left;             /* executor: words left in this piece of the ring (nv2a_pb_exec_pairs) */
static inline void lane_ask(uint32_t token)
{
    const uint32_t at = token << 2, upto = at + (s_ring_left < 64u ? 16u + s_ring_left * 4u : 256u);
    uint32_t f = s_lane_front, n = 12;
    if (at - f + 1024u > 2048u) f = at & ~15u;   /* first one, or a jump over the lane's end */
    for (; (int32_t)(upto - f) > 0 && n; f += 16, n--) __builtin_prefetch(s_lane + (f & (NV_LANE_WORDS - 1)));
    s_lane_front = f;
}
/* The record is there, and not one that was run a round of the ring ago. */
static inline int lane_ready(uint32_t token)                         /* executor */
{
    const uint32_t *r = lane_at(token);
    lane_ask(token);
    return r[0] == token && (int32_t)(s_lane_tail - (token << 2)) <= (int32_t)NV_LANE_MARGIN;
}

/* reWW: the longer slots from one arena instead of malloc/free. The title
 * allocated with malloc and the executor freed, so both threads took newlib's
 * one heap lock for every long token (console run 2: _malloc_r and its lock
 * ~2.5% of the title, _free_r and its unlock ~2% of the executor). Blocks are
 * taken in order at the head (title) and given back by the executor in any
 * order: a given-back block is marked, and the tail moves over marked blocks
 * only. A block never given back (a lost token) stops the tail; the arena then
 * fills and every later long slot falls back to malloc, as before. Each block:
 * a 4-word header (size in words, state), then the words, 16-byte aligned. */
#define NV_DIRECT_ARENA_WORDS (1u << 21) /* 8 MB */
enum { NV_ARENA_LIVE = 1, NV_ARENA_FREED = 2 };
static uint32_t *s_up_arena;
/* reWW: title-written and executor-written words on separate 64-byte cache lines.
 * Side by side, every draw pulled the line across cores both ways (false sharing). */
static volatile LONG s_up_arena_lock __attribute__((aligned(64)));
static volatile uint32_t s_up_arena_head __attribute__((aligned(64))); /* words, ever increasing (title) */
static uint32_t s_up_arena_tail_seen;                                 /* title: the tail as last read */
static volatile uint32_t s_up_arena_tail __attribute__((aligned(64))); /* executor */
static uint64_t s_up_arena_takes __attribute__((aligned(64))), s_up_arena_misses; /* title */

static uint32_t *up_arena_take(uint32_t words)          /* title */
{
    const uint32_t cap = NV_DIRECT_ARENA_WORDS;
    uint32_t need = 4 + ((words + 3u) & ~3u), head, tail, pos, skip;
    if (!s_up_arena || need > cap / 8) return NULL;
    /* reWW (perf, console run 13: ~0.4% of the title on this line): an acquire
     * exchange takes the lock without draining the title's store buffer (the
     * sequentially consistent one did, every draw); release stores below. */
    if (__atomic_exchange_n(&s_up_arena_lock, 1, __ATOMIC_ACQUIRE)) return NULL; /* a second caller: malloc */
    head = s_up_arena_head;
    /* reWW: the tail as last read (it only moves forward, so an old read only
     * underestimates the room); read again only when that seems too small. */
    tail = s_up_arena_tail_seen;
    pos = head & (cap - 1);
    skip = pos + need > cap ? cap - pos : 0;
    if ((head - tail) + skip + need > cap) {
        s_up_arena_tail_seen = tail = s_up_arena_tail;
        MemoryBarrier();                /* the executor's reads of freed blocks are done */
        if ((head - tail) + skip + need > cap) {
            __atomic_store_n(&s_up_arena_lock, 0, __ATOMIC_RELEASE);
            return NULL;
        }
    }
    if (skip) {                         /* the end of the arena, given back at once */
        s_up_arena[pos] = skip; s_up_arena[pos + 1] = NV_ARENA_FREED;
        head += skip; pos = 0;
    }
    s_up_arena[pos] = need; s_up_arena[pos + 1] = NV_ARENA_LIVE;
    /* headers before the head that shows them: a release store (the executor
     * reads head, then a full barrier, then the headers -- up_arena_give) */
    __atomic_store_n(&s_up_arena_head, head + need, __ATOMIC_RELEASE);
    s_up_arena_takes++;
    __atomic_store_n(&s_up_arena_lock, 0, __ATOMIC_RELEASE);
    return s_up_arena + pos + 4;
}

static int up_arena_owns(const uint32_t *data)
{
    return s_up_arena && data >= s_up_arena && data < s_up_arena + NV_DIRECT_ARENA_WORDS;
}

static void up_arena_give(uint32_t *data)               /* executor */
{
    const uint32_t cap = NV_DIRECT_ARENA_WORDS;
    uint32_t tail = s_up_arena_tail, head;
    data[-3] = NV_ARENA_FREED;
    head = s_up_arena_head;
    MemoryBarrier();                    /* headers up to that head are written */
    while (tail != head) {
        const uint32_t *h = s_up_arena + (tail & (cap - 1));
        if (h[1] != NV_ARENA_FREED) break;
        tail += h[0];
    }
    MemoryBarrier();                    /* this block's words were read before it is reused */
    s_up_arena_tail = tail;
}

/* reWW: the same arena once more, small enough to stay in the L2 cache, taken from by the
 * title thread alone (no lock). Full or too long: the arena above. */
#define NV_WARM_ARENA_WORDS (1u << 16) /* 256 KB */
static uint32_t *s_warm_arena;
static struct { uint32_t head, tail_seen; uint64_t takes, misses; } __attribute__((aligned(64))) s_warm_at;   /* title */
static uint32_t s_warm_arena_head __attribute__((aligned(64)));      /* title writes, executor reads */
static uint32_t s_warm_arena_tail __attribute__((aligned(64)));      /* executor writes, title reads */
static uint32_t *warm_arena_take(uint32_t words)        /* title */
{
    const uint32_t cap = NV_WARM_ARENA_WORDS;
    uint32_t need = 4 + ((words + 3u) & ~3u), head = s_warm_at.head, pos = head & (cap - 1), skip;
    if (!s_warm_arena || need > cap / 8) return NULL;
    skip = pos + need > cap ? cap - pos : 0;
    if ((head - s_warm_at.tail_seen) + skip + need > cap) {
        /* acquire: the executor's reads of the blocks it gave back are done */
        s_warm_at.tail_seen = __atomic_load_n(&s_warm_arena_tail, __ATOMIC_ACQUIRE);
        if ((head - s_warm_at.tail_seen) + skip + need > cap) { s_warm_at.misses++; return NULL; }
    }
    if (skip) {
        s_warm_arena[pos] = skip; s_warm_arena[pos + 1] = NV_ARENA_FREED;
        head += skip; pos = 0;
    }
    s_warm_arena[pos] = need; s_warm_arena[pos + 1] = NV_ARENA_LIVE;
    s_warm_at.head = head + need;
    __atomic_store_n(&s_warm_arena_head, head + need, __ATOMIC_RELEASE);
    s_warm_at.takes++;
    return s_warm_arena + pos + 4;
}
static int warm_arena_owns(const uint32_t *data)
{
    return s_warm_arena && data >= s_warm_arena && data < s_warm_arena + NV_WARM_ARENA_WORDS;
}
static void warm_arena_give(uint32_t *data)             /* executor */
{
    const uint32_t cap = NV_WARM_ARENA_WORDS;
    uint32_t tail = s_warm_arena_tail, head;
    data[-3] = NV_ARENA_FREED;
    head = __atomic_load_n(&s_warm_arena_head, __ATOMIC_ACQUIRE);   /* headers up to it are written */
    while (tail != head) {
        const uint32_t *h = s_warm_arena + (tail & (cap - 1));
        if (h[1] != NV_ARENA_FREED) break;
        tail += h[0];
    }
    __atomic_store_n(&s_warm_arena_tail, tail, __ATOMIC_RELEASE);   /* this block was read before */
}
static uint32_t s_direct_up_free[NV_DIRECT_UP_SLOTS];
static volatile LONG s_direct_up_head __attribute__((aligned(64)));      /* reWW: own cache lines */
static volatile LONG s_direct_up_tail __attribute__((aligned(64)));
static volatile LONG s_direct_up_tail_seen __attribute__((aligned(64))); /* reWW: title side, see nv2a_direct_up_begin */   /* title takes at head, executor returns at tail */
/* RE-SoT (console run 47, lost streams with "unknown immediate token"): when each
 * slot was last returned, in tokens executed; printed when a token names an empty
 * slot, to tell a token run twice (freed a moment ago) from stale ring words of an
 * earlier lap (freed long ago) from a word that is no token at all (>= slots). */
static uint32_t s_direct_up_freed_at[NV_DIRECT_UP_SLOTS];
static void direct_unknown_token(const char *what, uint32_t token)
{
    static unsigned shown;
    if (shown++ < 24)
        fprintf(stderr, "[DIRECT] unknown %s token %u: %s; tokens executed %u, this slot freed at %u (%u ago),"
                " slots free %ld\n", what, token, token >= NV_DIRECT_UP_SLOTS ? "not a slot number" : "slot empty",
                s_direct_up_exec_seq, token < NV_DIRECT_UP_SLOTS ? s_direct_up_freed_at[token] : 0,
                token < NV_DIRECT_UP_SLOTS ? s_direct_up_exec_seq - s_direct_up_freed_at[token] : 0,
                (long)(s_direct_up_tail - s_direct_up_head));
}
static uint32_t s_direct_array_prim;

/* RE-SoT (console run 49): a token whose slot is empty, read straight from the ring,
 * may be the previous lap's word not yet rewritten (nv2a_pb_settle_word): read it
 * again for up to 4 ms and take the new token if it names a filled slot. */
extern uint32_t g_pb_param_va;
extern uint32_t nv2a_pb_settle_word(uint32_t va, uint32_t w, const char *what);
static int direct_slot_ready(uint32_t *token)
{
    uint32_t va = g_pb_param_va, now;
    if (IS_LANE(*token)) {
        if (__builtin_expect(lane_ready(*token), 1)) return 1;
    } else if (*token & NV_WARM_TOKEN) {        /* reWW: the title thread's small ring, taken and run in order */
        uint32_t k = *token & (NV_WARM_SLOTS - 1);
        __builtin_prefetch(&s_warm[(k + 1) & (NV_WARM_SLOTS - 1)]);
        __builtin_prefetch(&s_warm[(k + 2) & (NV_WARM_SLOTS - 1)]);
        if (s_warm[k].token == *token && s_warm[k].data) return 1;
    } else
    {   /* reWW (perf): the title fills slots on another core, so the executor's
         * first read of a slot header waits for the line to come across (console
         * run 13, slow windows: ~1.5% of the executor on that one load). Tokens
         * are taken (free[head++]) and freed (free[tail++] = token) in the same
         * order, so the k-th token executed sits at free[tail % N]: start
         * fetching the next two headers now. Only a hint: a wrong guess costs a
         * wasted line fill, nothing else. */
        uint32_t t1 = s_direct_up_free[(uint32_t)(s_direct_up_tail + 1) % NV_DIRECT_UP_SLOTS];
        uint32_t t2 = s_direct_up_free[(uint32_t)(s_direct_up_tail + 2) % NV_DIRECT_UP_SLOTS];
        if (t1 < NV_DIRECT_UP_SLOTS) __builtin_prefetch(&s_direct_up[t1].data);
        if (t2 < NV_DIRECT_UP_SLOTS) __builtin_prefetch(&s_direct_up[t2].data);
    }
    if (*token < NV_DIRECT_UP_SLOTS && s_direct_up[*token].data) return 1;
    if (!va || *(volatile const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset() + va) != *token) return 0;
    now = nv2a_pb_settle_word(va, *token, "token");
    if (now == *token) return 0;
    MemoryBarrier();
    if (IS_LANE(now)) {
        if (!lane_ready(now)) return 0;
    } else if (now & NV_WARM_TOKEN) {
        if (s_warm[now & (NV_WARM_SLOTS - 1)].token != now || !s_warm[now & (NV_WARM_SLOTS - 1)].data) return 0;
    } else if (now >= NV_DIRECT_UP_SLOTS || !s_direct_up[now].data) return 0;
    *token = now;
    return 1;
}

/* RE-SoT: pushbuffers D3D copies into the ring whole (NV097_RESOT_DIRECT_PUSHBUFFER).
 * Retail Vulkan, heavy scene, 2026-11-02: about two thirds of all draws came that way,
 * as index packets the executor decoded and whose vertices it converted again on every
 * frame. A record is the buffer's words, split into runs of packets and draws; it lives
 * until the title's words differ, then dies as an index record does (direct_reap). */
#define NV_DIRECT_PB_SLOTS 4096
#define NV_DIRECT_PB_BUCKETS 2048
#define NV_DIRECT_PB_MAX_WORDS (1u << 20)
typedef struct { uint32_t at, end; int32_t draw; } NvDirectPbRun;   /* draw < 0: packets [at, end) */
typedef struct { NvDirectDraw draw; uint16_t *indices; } NvDirectPbDraw;
typedef struct NvDirectPb {
    struct NvDirectPb *next;
    uint32_t va, words, slot, nruns, ndraws;
    uint32_t *data;
    NvDirectPbRun *runs;
    NvDirectPbDraw *draws;
    volatile long pending;
} NvDirectPb;
static NvDirectPb *s_direct_pb_bucket[NV_DIRECT_PB_BUCKETS], *s_direct_pb_dead;
static NvDirectPb *volatile s_direct_pb_slot[NV_DIRECT_PB_SLOTS];
static uint32_t s_direct_pb_free[NV_DIRECT_PB_SLOTS], s_direct_pb_free_count;

int nv2a_direct_mode(void)
{
    static volatile long claimed;
    if (s_direct_modeval < 0) {
        /* The title's first draw and the executor's encoder start can meet here. */
        if (!InterlockedCompareExchange(&claimed, 1, 0)) {
            const char *e = getenv("RESOT_DIRECT_DRAW");
            InitializeCriticalSection(&s_direct_lock);
            for (uint32_t i = 1; i < NV_DIRECT_SLOTS; i++) s_direct_free[s_direct_free_count++] = NV_DIRECT_SLOTS - i;
            for (uint32_t i = 0; i < NV_DIRECT_UP_SLOTS; i++) s_direct_up_free[i] = i;
            for (uint32_t i = 1; i < NV_DIRECT_PB_SLOTS; i++) s_direct_pb_free[s_direct_pb_free_count++] = NV_DIRECT_PB_SLOTS - i;
            s_direct_up_tail = NV_DIRECT_UP_SLOTS;
            {   /* reWW: the long-slot arena, 64-byte aligned, kept for the process */
                uint8_t *m = (uint8_t *)malloc((size_t)NV_DIRECT_ARENA_WORDS * 4 + 64);
                if (m) s_up_arena = (uint32_t *)(m + ((64u - ((uintptr_t)m & 63u)) & 63u));
                m = (uint8_t *)malloc((size_t)NV_WARM_ARENA_WORDS * 4 + 64);
                if (m) s_warm_arena = (uint32_t *)(m + ((64u - ((uintptr_t)m & 63u)) & 63u));
            }
            /* RE-SoT: on by default on every renderer and host since 2026-11-02, at
             * the user's request, after the demo and retail were played with it
             * (D3D12). RESOT_DIRECT_DRAW=0 returns to the NV2A ring. */
            s_direct_modeval = e ? atoi(e) : 1;
            fprintf(stderr, "[DIRECT] mode %d (%s)\n", s_direct_modeval, e ? "RESOT_DIRECT_DRAW" : "default");
            MemoryBarrier();
            g_nv2a_direct_mode_ro[0] = s_direct_modeval;   /* reWW: the hooks' inline copy */
        }
        while (s_direct_modeval < 0) Sleep(0);
    }
    return s_direct_modeval;
}

/* Every live record goes to the dead list; the ones still in use are found again
 * as new records. Keeps the tables bounded across levels. */
static void direct_drop_all(void)
{
    for (uint32_t b = 0; b < NV_DIRECT_BUCKETS; b++) {
        while (s_direct_bucket[b]) {
            NvDirectRecord *r = s_direct_bucket[b];
            s_direct_bucket[b] = r->next;
            r->dead = 1;
            r->next = s_direct_dead; s_direct_dead = r;
        }
    }
}

/* reWW (perf): the whole list was hashed at every draw: ~2 KB a draw read from
 * memory the title wrote long before (cold lines), ~800 draws a frame on the
 * title thread. Every log so far, console and Ryujinx, reads "0 lists changed".
 * Now as the resident meshes are checked (ng_resident_valid, "0 changes missed
 * by probes" over millions): eight 32-byte windows spread over the list every
 * draw, the whole list every 16 title flips per record (staggered by slot), and
 * always when the record was last fully checked 32 or more flips ago. A full
 * check that finds a change the windows passed is counted ([DIRECT] "... list
 * changes found only by the full hash"). RESOT_DIRECT_LIST_PROBE=0: whole list
 * every draw, as before. Lists of 512 bytes or less are always hashed whole. */
static volatile LONG s_direct_flips_issued, s_direct_flips_done;   /* defined again below (tentative) */
static uint64_t s_direct_list_probe_missed;
static int direct_list_probe_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_DIRECT_LIST_PROBE"); on = !(e && *e == '0'); }
    return on;
}
/* reWW (2026-12-23): three of the eight windows a draw -- the first, the last and one of the six
 * between them, another one each frame -- instead of all eight, which read ~450 KB of index
 * lists a frame through the L2 cache (console run 18: ~40% of nv2a_direct_prepare). A list
 * replaced by another one differs in the first windows looked at, as before; an edit inside a
 * list is seen within six frames, or by the whole check every 16. */
static inline uint32_t direct_list_win_at(uint32_t n, uint32_t k) { return (uint32_t)((uint64_t)(n - 32) * k / 7) & ~1u; }
static inline uint16_t direct_list_win(const uint8_t *p, uint32_t n, uint32_t k)
{
    uint64_t h = direct_list_hash(p + direct_list_win_at(n, k), 32);
    h ^= h >> 32;
    return (uint16_t)(h ^ (h >> 16));
}
static inline uint32_t direct_list_win_mid(uint32_t flips, uint32_t slot) { return 1 + (flips + slot) % 6; }

/* reWW: RESOT_DRAW_PREDICT=0 turns the draw-order predictor off. reT2T: by the last frame's order (Order, nv2a_pb_exec.c). */
static Order s_order_t;                  /* title: the frame's index lists by slot */
static uint32_t s_order_t_asked;         /* the place in the last frame up to which records were asked for */
static uint64_t s_direct_pred_hits;
static int direct_pred_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_DRAW_PREDICT"); on = !(e && *e == '0'); }
#if defined(__SWITCH__)
    {   /* the look-ahead switch (RESOT_PREFETCH=0 / RESOT_PF_AB=1 on/off windows) */
        extern volatile int g_resot_pf_on;
        return on && g_resot_pf_on;
    }
#else
    return on;
#endif
}

uint32_t nv2a_direct_prepare(uint32_t prim, uint32_t count, uint32_t indices_va)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint16_t *guest = (const uint16_t *)(mem + indices_va);
    NvDirectRecord *r, **p;
    uint32_t token, guess;
    if (!nv2a_direct_mode()) return 0;
    if (!count || count > NV_MAX_INDICES) { s_direct_long++; return 0; }
    EnterCriticalSection(&s_direct_lock);
    /* reWW (draw-order predictor, after Chansey's renut memory predictor): a frame draws in nearly the same order as the last one. If
     * the key of the record that is next in that order matches, it is the record the bucket walk would find (live records are unique
     * by key), and its line was asked for two draws ago -- no bucket and chain misses. */
    r = NULL; p = NULL;
    order_frame(&s_order_t, (uint32_t)s_direct_flips_issued);
    guess = order_next(&s_order_t, 0);
    if (guess < NV_DIRECT_SLOTS && direct_pred_on()) {
        NvDirectRecord *q = s_direct_slot[guess];
        if (q && q->va == indices_va && q->count == count && q->prim == prim && !q->dead) {
            r = q;
            s_direct_pred_hits++;
        }
    }
    if (!r) {
        p = &s_direct_bucket[((indices_va >> 1) ^ (count * 2654435761u)) % NV_DIRECT_BUCKETS];
        while (*p && ((*p)->va != indices_va || (*p)->count != count || (*p)->prim != prim)) p = &(*p)->next;
        r = *p;
    }
    if (r && direct_list_hash_on() && direct_list_probe_on() && count * 2 > 512) {
        /* reWW: windows every draw, the whole list now and then (see above) */
        uint32_t flips = (uint32_t)s_direct_flips_issued, since = flips - r->full_flip;
        int full = since >= 32 || (since && ((flips + r->slot) & 15) == 0);
        if (!full) {
            uint32_t mid = direct_list_win_mid(flips, r->slot);
            if (direct_list_win((const uint8_t *)guest, count * 2, 0) != r->win[0] ||
                direct_list_win((const uint8_t *)guest, count * 2, 7) != r->win[7] ||
                direct_list_win((const uint8_t *)guest, count * 2, mid) != r->win[mid]) full = 2;   /* changed: confirm */
        }
        if (full) {
            if (direct_list_hash((const uint8_t *)guest, count * 2) != r->hash) {
                if (full == 1) s_direct_list_probe_missed++;
                goto changed;
            }
            r->full_flip = flips;
        }
    } else
    if (r && (direct_list_hash_on() ? direct_list_hash((const uint8_t *)guest, count * 2) != r->hash
                                    : memcmp(r->indices, guest, (size_t)count * 2) != 0)) {
changed:
        if (!p) {   /* found by the predictor: its place in the bucket */
            p = &s_direct_bucket[((indices_va >> 1) ^ (count * 2654435761u)) % NV_DIRECT_BUCKETS];
            while (*p != r) p = &(*p)->next;
        }
        *p = r->next;
        r->dead = 1;
        r->next = s_direct_dead; s_direct_dead = r;
        s_direct_changed++;
        r = NULL;
    }
    if (!r) {
        uint32_t lo = 65535, hi = 0;
        if (!s_direct_free_count) {
            /* Slots return when the executor reaps, at its next flip. (reT2T: direct_age keeps it from getting here.) */
            direct_drop_all();
            s_direct_full++;
            LeaveCriticalSection(&s_direct_lock);
            return 0;
        }
        r = (NvDirectRecord *)aligned_alloc(64, (sizeof *r + 63) & ~(size_t)63); /* reWW: lookup fields on one line */
        if (r) memset(r, 0, sizeof *r);
        r->indices = (uint16_t *)malloc((size_t)count * 2);
        memcpy(r->indices, guest, (size_t)count * 2);
        r->hash = direct_list_hash((const uint8_t *)r->indices, count * 2); /* reWW */
        if (count * 2 > 512)
            for (uint32_t k = 0; k < 8; k++) r->win[k] = direct_list_win((const uint8_t *)r->indices, count * 2, k);
        r->full_flip = (uint32_t)s_direct_flips_issued;
        for (uint32_t i = 0; i < count; i++) {
            if (r->indices[i] < lo) lo = r->indices[i];
            if (r->indices[i] > hi) hi = r->indices[i];
        }
        r->va = indices_va;
        r->draw.prim = r->prim = prim; r->draw.count = r->count = count;
        r->draw.lo = (uint16_t)lo; r->draw.hi = (uint16_t)hi;
        r->slot = s_direct_free[--s_direct_free_count];
        s_direct_slot[r->slot] = r;
        r->next = s_direct_bucket[((indices_va >> 1) ^ (count * 2654435761u)) % NV_DIRECT_BUCKETS];
        s_direct_bucket[((indices_va >> 1) ^ (count * 2654435761u)) % NV_DIRECT_BUCKETS] = r;
        s_direct_records++;
    }
    /* reWW: learn the order. reT2T: and ask for the record two draws ahead, and for what is read of the next draw's list. */
    order_use(&s_order_t, r->slot);
    if (direct_pred_on()) {
        const uint32_t at = s_order_t.at, a = order_next(&s_order_t, 0), b = order_next(&s_order_t, 1);
        const NvDirectRecord *q = a < NV_DIRECT_SLOTS ? s_direct_slot[a] : NULL, *q2 = b < NV_DIRECT_SLOTS ? s_direct_slot[b] : NULL;
        if (q && s_order_t_asked <= at) __builtin_prefetch(q, 1);       /* the order jumped: only its record */
        else if (q) {
            const uint32_t n = q->count * 2;
            const uint8_t *g = mem + q->va;
            if (n > 512) {
                const uint8_t *last = g + n - 32, *mid = g + direct_list_win_at(n, direct_list_win_mid((uint32_t)s_direct_flips_issued, q->slot));
                __builtin_prefetch(g); __builtin_prefetch(g + 31);
                __builtin_prefetch(last); __builtin_prefetch(last + 31);
                __builtin_prefetch(mid); __builtin_prefetch(mid + 31);
            } else      /* a short list is read whole, and most are short: at most eight lines, nine where it lies across */
                for (const uint8_t *l = (const uint8_t *)((uintptr_t)g & ~(uintptr_t)63); l < g + n; l += 64) __builtin_prefetch(l);
        }
        if (q2) __builtin_prefetch(q2, 1);
        s_order_t_asked = at + 2;
    }
    r->used = (uint32_t)s_direct_flips_issued;
    r->sent++;                          /* inside s_direct_lock, and the token reaches the executor through KickOff, which orders it */
    token = r->slot;
    s_direct_tokens++;
    s_direct_compared += count;
    /* The packets 0x002A2A53.. would have written, less the token's two words. */
    s_direct_words += (count + 1) / 2 + count / 1022 + 4;
    LeaveCriticalSection(&s_direct_lock);
    return token;
}

/* RE-SoT: how far the title may run ahead, in frames. Retail Vulkan, heavy scene,
 * 2026-11-02, KickOff 32 submissions ahead: 145 fps instead of about 100, but after
 * some minutes most of the level drew black, while the light probes' zero results rose
 * from 24% to 42% of reports: the title reads a query's report a fixed number of
 * frames after issuing it, and about two frames ahead it read them unfinished. The
 * KickOff limit counts submissions (about 17 a frame there), so it cannot say
 * frames; this does. The title may compute the next frame while the executor draws
 * this one, as it did with 8 submissions, but not flip again before the executor
 * has executed its previous flip. */
static volatile LONG s_direct_flips_issued, s_direct_flips_done;
static HANDLE s_direct_flip_ev;
static uint64_t s_direct_flip_waits, s_direct_flip_timeouts;
static int s_direct_flip_ahead = -1;
static void direct_flip_init(void)
{
    const char *e = getenv("RESOT_FLIP_AHEAD");
    if (!s_direct_flip_ev) s_direct_flip_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    /* RE-SoT: 2 since 2026-11-02 (night). With 1 the title waited at most flips
     * and title and executor alternated: empty view about 400 fps against 780,
     * heavy scene about 84 against 145. With 2 (user, Vulkan, retail, about 33,000
     * flips): about 700 and 143 fps, no black level seen, the title never waited.
     * The black level appeared between flips 40,000 and 54,000 with no limit, so
     * a longer session at 2 is still to be seen. */
    s_direct_flip_ahead = e ? atoi(e) : 2;
    if (s_direct_flip_ahead < 0) s_direct_flip_ahead = 0;
    fprintf(stderr, "[DIRECT] flips ahead of the executor: at most %d%s\n",
        s_direct_flip_ahead, s_direct_flip_ahead ? "" : " (no limit)");
}
/* Title thread: whether nv2a_direct_flip_wait would wait. The title then kicks
 * first, so that the commands up to its previous flip reach the executor: without
 * that kick the flip waited for was often still unsubmitted, and the title sat out
 * the 100 ms timeout on most frames (8 fps, 2026-11-02). */
int nv2a_direct_flip_behind(void)
{
    if (s_direct_flip_ahead < 0) direct_flip_init();
    return s_direct_flip_ahead > 0 && s_direct_flips_issued - s_direct_flips_done >= s_direct_flip_ahead;
}
/* reT2T, title thread, once a flip: index lists nobody drew for half a minute leave before the table is full. Until then it was emptied in one go
 * (direct_drop_all), once in 16,000 new lists, some ten levels; the frame after that made every list and mesh of the scene anew. 64 slots a flip,
 * and only while fewer than a quarter of them are free (RESOT_DIRECT_AGE=<slots>, for tests: 16384 = always, 0 = never). */
static uint64_t s_direct_aged;
static void direct_age(void)
{
    static uint32_t at, below = ~0u;
    const uint32_t now = (uint32_t)s_direct_flips_issued;
    if (below == ~0u) { const char *e = getenv("RESOT_DIRECT_AGE"); below = e ? (uint32_t)atoi(e) : NV_DIRECT_SLOTS / 4; }
    if (s_direct_modeval < 1 || s_direct_free_count >= below) return;
    EnterCriticalSection(&s_direct_lock);
    for (uint32_t n = 0; n < 64; n++) {
        NvDirectRecord *r, **p;
        at = (at + 1) % NV_DIRECT_SLOTS;
        r = s_direct_slot[at];
        if (!r || r->dead || now - r->used < 1800u) continue;
        p = &s_direct_bucket[((r->va >> 1) ^ (r->count * 2654435761u)) % NV_DIRECT_BUCKETS];
        while (*p && *p != r) p = &(*p)->next;
        if (!*p) continue;
        *p = r->next;
        r->dead = 1;
        r->next = s_direct_dead; s_direct_dead = r;     /* the executor frees it once none of its tokens is on the way */
        s_direct_aged++;
    }
    LeaveCriticalSection(&s_direct_lock);
}
/* Only while the executor still has submitted work: an idle executor has executed
 * everything it was given, so it is not behind, and the flip waited for was never
 * submitted (D3D can hold it back, e.g. KickOff's 0x2000 branch, which writes no
 * DMA_PUT). Waiting for it then only ran into the timeout: 8 fps after some minutes,
 * even with the kick in sub_0036C840 (2026-11-02). */
void nv2a_direct_flip_wait(void)
{
    extern int xbox_Nv2aExecutorIdle(void);
    extern void xbox_FramebufferLimitFrame(void);
    /* reWW: the user's frame cap (30 / 59 / 60) was only applied by the D3D11
     * renderer; the direct renderer's title thread now waits here, once per flip,
     * holding no lock. No cap = returns at once. */
    xbox_FramebufferLimitFrame();
    if (s_direct_flip_ahead < 0) direct_flip_init();
    if (nv2a_direct_flip_behind() && !xbox_Nv2aExecutorIdle()) {
        DWORD start = GetTickCount();
        s_direct_flip_waits++;
        while (nv2a_direct_flip_behind() && !xbox_Nv2aExecutorIdle()) {
            if (GetTickCount() - start > 100) {
                s_direct_flip_timeouts++;
                /* RE-SoT: a flip the executor lost (stream lost) is never
                 * executed; without this every later frame waited 100 ms
                 * (console: 73 issued, 43 executed, 8.9 fps). */
                InterlockedExchange(&s_direct_flips_done, s_direct_flips_issued - s_direct_flip_ahead + 1);
                break;
            }
            if (s_direct_flip_ev) WaitForSingleObject(s_direct_flip_ev, 1);
            else Sleep(0);
        }
    }
    InterlockedIncrement(&s_direct_flips_issued);
    direct_age();
}
/* Executor thread, at a flip token. */
static void direct_flip_done(void)
{
    InterlockedIncrement(&s_direct_flips_done);
    if (s_direct_flip_ev) SetEvent(s_direct_flip_ev);
}

/* RE-SoT: executor thread. Frees the guest-byte copies of resident meshes not
 * drawn for `age` frames, so the store does not stay full of earlier scenes.
 * Their converted vertices stay in the GPU buffer until its next reset; the
 * entry is simply stored again (as new) if the mesh comes back. One sweep a
 * frame at most. Returns the bytes freed. */
static void direct_resident_drop_one(NvDirectResident *res, uint32_t now, uint32_t age, uint32_t *freed)
{
    if (!res->source || !res->bytes || now - res->used_frame < age) return;
    s_direct_source_bytes -= res->bytes;
    *freed += res->bytes;
    free(res->source);
    res->source = NULL; res->bytes = 0; res->generation = 0; res->changes = 0; res->checked_frame = 0; res->full_frame = 0;
}
/* reWW: every way of a draw (nv2a_direct.h NV_DIRECT_WAYS) */
static void direct_resident_drop(NvDirectDraw *d, uint32_t now, uint32_t age, uint32_t *freed)
{
    direct_resident_drop_one(&d->resident, now, age, freed);
    if (d->more)
        for (uint32_t k = 0; k + 1 < NV_DIRECT_WAYS; k++) direct_resident_drop_one(&d->more[k], now, age, freed);
}
/* reWW: frees a draw's guest-byte copies (all ways) when its record dies */
static void direct_resident_free(NvDirectDraw *d)
{
    s_direct_source_bytes -= d->resident.bytes;
    free(d->resident.source);
    d->resident.source = NULL; d->resident.bytes = 0;
    if (d->more) {
        for (uint32_t k = 0; k + 1 < NV_DIRECT_WAYS; k++) {
            s_direct_source_bytes -= d->more[k].bytes;
            free(d->more[k].source);
        }
        free(d->more);
        d->more = NULL;
    }
}
static uint64_t s_direct_res_sweeps, s_direct_res_evicted;
static uint32_t direct_resident_evict(uint32_t now, uint32_t age)
{
    static uint32_t last_sweep;
    static unsigned told;
    uint32_t freed = 0;
    if (last_sweep == now) return 0;
    last_sweep = now;
    for (uint32_t i = 0; i < NV_DIRECT_SLOTS; i++) {
        NvDirectRecord *r = s_direct_slot[i];
        if (r) direct_resident_drop(&r->draw, now, age, &freed);
    }
    for (uint32_t i = 0; i < NV_DIRECT_PB_SLOTS; i++) {
        NvDirectPb *r = s_direct_pb_slot[i];
        if (r && r->draws)
            for (uint32_t d = 0; d < r->ndraws; d++) direct_resident_drop(&r->draws[d].draw, now, age, &freed);
    }
    s_direct_res_sweeps++; s_direct_res_evicted += freed;
    if (!told++)
        fprintf(stderr, "[DIRECT] resident store full (%u KB): meshes unused for %u frames are dropped from now on\n",
                s_direct_source_bytes >> 10, age);
    return freed;
}

static void direct_pb_free(NvDirectPb *r)
{
    for (uint32_t i = 0; i < r->ndraws; i++) {
        direct_resident_free(&r->draws[i].draw);
        free(r->draws[i].indices);
    }
    free(r->draws); free(r->runs); free(r->data); free(r);
}

/* Title thread. The words as packets: only plain method headers (no JUMP, CALL or
 * RETURN), each wholly inside the buffer. A draw is a one-method SET_BEGIN_END with a
 * primitive, then only ARRAY_ELEMENT16 (non-incrementing or single) and ARRAY_ELEMENT32
 * (single) packets, then a one-method SET_BEGIN_END 0, all on subchannel 0, with 1 to
 * NV_MAX_INDICES indices: exactly what the executor's BEGIN, element and END cases turn
 * into a draw_primitive. Anything else stays packets. NULL: not plain packets. */
static NvDirectPb *direct_pb_parse(const uint32_t *w, uint32_t n)
{
    NvDirectPb *r;
    uint32_t at, start = 0, draws = 0, packets = 0;
    for (at = 0; at < n; ) {
        uint32_t h = w[at], count = (h >> 18) & 0x7FFu;
        if ((h & 0x00030003u) || ((h & 0xE0000000u) && (h & 0xE0000000u) != 0x40000000u) || at + 1 + count > n)
            return NULL;
        at += 1 + count;
        packets++;
    }
    r = (NvDirectPb *)calloc(1, sizeof *r);
    if (!r) return NULL;
    r->data = (uint32_t *)malloc((size_t)n * 4);
    r->runs = (NvDirectPbRun *)malloc((size_t)(packets + 1) * sizeof *r->runs);
    r->draws = (NvDirectPbDraw *)calloc(packets / 2 + 1, sizeof *r->draws);
    if (!r->data || !r->runs || !r->draws) { direct_pb_free(r); return NULL; }
    memcpy(r->data, w, (size_t)n * 4);
    r->words = n;
    for (at = 0; at < n; ) {
        uint32_t h = w[at], count = (h >> 18) & 0x7FFu, q, indices = 0;
        if (h == 0x000417FCu && w[at + 1]) {
            for (q = at + 2; q < n; ) {
                uint32_t e = w[q], c = (e >> 18) & 0x7FFu;
                int noninc = (e & 0xE0000000u) == 0x40000000u;
                if (((e & 0x1FFCu) == 0x1800u && !(e & 0xE000u) && (noninc || c == 1)))
                    indices += 2 * c;
                else if (e == 0x00041808u)
                    indices += 1;
                else
                    break;
                q += 1 + c;
            }
            if (q + 1 < n && w[q] == 0x000417FCu && !w[q + 1] && indices && indices <= NV_MAX_INDICES) {
                NvDirectPbDraw *d = &r->draws[draws];
                uint32_t k = 0, lo = 65535, hi = 0;
                d->indices = (uint16_t *)malloc((size_t)indices * 2);
                if (!d->indices) { r->ndraws = draws; direct_pb_free(r); return NULL; }
                for (uint32_t p = at + 2; p < q; ) {
                    uint32_t e = w[p], c = (e >> 18) & 0x7FFu;
                    for (uint32_t i = 1; i <= c; i++) {
                        if ((e & 0x1FFCu) == 0x1800u) {
                            d->indices[k++] = (uint16_t)(w[p + i] & 0xFFFF);
                            d->indices[k++] = (uint16_t)(w[p + i] >> 16);
                        } else d->indices[k++] = (uint16_t)(w[p + i] & 0xFFFF);
                    }
                    p += 1 + c;
                }
                for (uint32_t i = 0; i < k; i++) {
                    if (d->indices[i] < lo) lo = d->indices[i];
                    if (d->indices[i] > hi) hi = d->indices[i];
                }
                d->draw.prim = w[at + 1]; d->draw.count = k;
                d->draw.lo = (uint16_t)lo; d->draw.hi = (uint16_t)hi;
                if (at > start) r->runs[r->nruns++] = (NvDirectPbRun){start, at, -1};
                r->runs[r->nruns++] = (NvDirectPbRun){at, q + 2, (int32_t)draws};
                draws++;
                at = start = q + 2;
                continue;
            }
        }
        at += 1 + count;
    }
    if (n > start) r->runs[r->nruns++] = (NvDirectPbRun){start, n, -1};
    r->ndraws = draws;
    return r;
}

uint32_t nv2a_direct_pushbuffer(uint32_t va, uint32_t words)
{
    const uint32_t *guest = (const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset() + va);
    uint32_t b = ((va >> 2) ^ (words * 2654435761u)) % NV_DIRECT_PB_BUCKETS;
    NvDirectPb *r, **p;
    if (nv2a_direct_mode() <= 0 || !words || words > NV_DIRECT_PB_MAX_WORDS) return 0;
    EnterCriticalSection(&s_direct_lock);
    for (p = &s_direct_pb_bucket[b]; *p && ((*p)->va != va || (*p)->words != words); p = &(*p)->next) {}
    r = *p;
    if (r && memcmp(r->data, guest, (size_t)words * 4)) {
        *p = r->next;
        r->next = s_direct_pb_dead; s_direct_pb_dead = r;
        s_direct_pb_changed++;
        r = NULL;
    }
    if (!r) {
        if (!s_direct_pb_free_count) {
            /* Slots return when the executor reaps, at its next flip. */
            for (uint32_t i = 0; i < NV_DIRECT_PB_BUCKETS; i++)
                while (s_direct_pb_bucket[i]) {
                    NvDirectPb *d = s_direct_pb_bucket[i];
                    s_direct_pb_bucket[i] = d->next;
                    d->next = s_direct_pb_dead; s_direct_pb_dead = d;
                }
            s_direct_pb_full++;
            LeaveCriticalSection(&s_direct_lock);
            return 0;
        }
        if (!(r = direct_pb_parse(guest, words))) {
            s_direct_pb_refused++;
            LeaveCriticalSection(&s_direct_lock);
            return 0;
        }
        r->va = va;
        r->slot = s_direct_pb_free[--s_direct_pb_free_count];
        s_direct_pb_slot[r->slot] = r;
        r->next = s_direct_pb_bucket[b]; s_direct_pb_bucket[b] = r;
        s_direct_pb_records++;
    }
    __atomic_fetch_add(&r->pending, 1, __ATOMIC_RELAXED);   /* reWW (perf): as in nv2a_direct_prepare */
    s_direct_pb_runs++;
    LeaveCriticalSection(&s_direct_lock);
    return r->slot;
}

uint32_t *nv2a_direct_up_begin(uint32_t prim, uint32_t words, uint32_t *token)
{
    uint32_t *data, t;
    LONG head;
    if (!words || words > NV_MAX_INLINE) { s_direct_up_refused++; return NULL; }
#if defined(__SWITCH__)
    if (__builtin_expect(s_warm_title.on < 0, 0)) {
        const char *e = getenv("RESOT_WARM_SLOTS");
        s_warm_title.on = !(e && *e == '0');
    }
    if (__builtin_expect(s_lane_title.on < 0, 0)) { const char *e = getenv("RESOT_LANE"); s_lane_title.on = !(e && *e == '0'); }
    const int title = resot_is_title_thread();
    if (__builtin_expect(title && s_lane_title.on && words <= NV_LANE_MAX, 1) && (data = lane_take(prim, words, token))) return data; /* reT2T */
    if (title && s_warm_title.on) {
        uint32_t seq = s_warm_title.seq++, k = seq & (NV_WARM_SLOTS - 1);
        __builtin_prefetch(&s_warm[(k + 1) & (NV_WARM_SLOTS - 1)], 1);
        __builtin_prefetch(&s_warm[(k + 1) & (NV_WARM_SLOTS - 1)].inline_words[12], 1);
        /* Acquire: nothing is written to the slot before the executor is seen to be done with it. */
        if (!__atomic_load_n(&s_warm[k].data, __ATOMIC_ACQUIRE)) {
            data = words <= NV_DIRECT_UP_INLINE ? s_warm[k].inline_words : warm_arena_take(words);
            if (!data && !(data = up_arena_take(words))) { s_up_arena_misses++; data = (uint32_t *)malloc((size_t)words * 4); }
            if (!data) { s_direct_up_refused++; return NULL; }
            s_warm[k].prim = prim;
            s_warm[k].words = words;
            s_warm[k].token = (seq & 0x3FFFFFFFu) | NV_WARM_TOKEN;
            s_warm[k].data = data;
            s_warm_title.takes++;
            *token = (seq & 0x3FFFFFFFu) | NV_WARM_TOKEN;
            return data;
        }
        s_warm_title.busy++;
    }
#endif
    /* One title thread in practice; the exchange keeps a second D3D caller safe.
     * reWW (2026-12-15): a plain claim while one thread calls was tried; the loading
     * screen's movie thread takes slots too (Ryujinx fr1), so the exchange stays. */
    do {
        head = s_direct_up_head;
        /* reWW: the tail as last read. The executor moves the real one after every
         * token it runs, so reading it here each time pulled its cache line across
         * cores on every draw (console run 4: ~1% of the title). Every entry before
         * a tail once read stays valid, so it is read again only when used up. */
        if ((LONG)(s_direct_up_tail_seen - head) <= 0) {   /* used up (or a second caller's older read) */
            s_direct_up_tail_seen = s_direct_up_tail;
            if ((LONG)(s_direct_up_tail_seen - head) <= 0) { s_direct_up_refused++; return NULL; }
            MemoryBarrier();             /* the entries the executor wrote before moving tail */
        }
        t = s_direct_up_free[(uint32_t)head % NV_DIRECT_UP_SLOTS];
    } while (!__atomic_compare_exchange_n(&s_direct_up_head, &head, head + 1, 0,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    /* reWW: relaxed: the claim needs only atomicity. InterlockedCompareExchange's
     * acquire/release pair drained the title's store buffer -- every ring word
     * it had just written -- on each draw (console run 6 fight: ~1% of the title
     * on the instruction after the exclusive store). The slot's words reach the
     * executor through the KickOff that publishes the ring, which orders them. */
    {   /* reWW (perf): the free list and the slots are written by the executor on
         * another core; console run 13 (slow windows): ~60% of this function on
         * the free-list read. Fetch the next lines now: the free list a line
         * ahead, and (for writing) the header of the slot after this one -- the
         * same line of the list, so that read is already cheap. Hints only. */
        uint32_t tn = s_direct_up_free[(uint32_t)(head + 1) % NV_DIRECT_UP_SLOTS];
        __builtin_prefetch(&s_direct_up_free[(uint32_t)(head + 16) % NV_DIRECT_UP_SLOTS]);
        if (tn < NV_DIRECT_UP_SLOTS) __builtin_prefetch(&s_direct_up[tn].data, 1);
    }
    if (words <= NV_DIRECT_UP_INLINE) data = s_direct_up[t].inline_words;
    else if (!(data = up_arena_take(words))) { s_up_arena_misses++; data = (uint32_t *)malloc((size_t)words * 4); } /* reWW */
    if (!data) { s_direct_up_refused++; return NULL; }   /* out of memory: the slot is lost */
    s_direct_up[t].prim = prim;
    s_direct_up[t].words = words;
    s_direct_up[t].data = data;
    *token = t;
    return data;
}

void nv2a_direct_up_trim(uint32_t token, uint32_t words)
{
    if (IS_LANE(token)) lane_at(token)[1] = words;
    else up_slot(token)->words = words;   /* before its token is written */
}

/* Executor thread: the slot goes back to the title. */
static void direct_slot_free(uint32_t token, uint32_t *data)
{
    if (__builtin_expect(IS_LANE(token), 1)) {
        s_direct_up_exec_seq++;
        __atomic_store_n(&s_lane_tail, (token << 2) + data[-1], __ATOMIC_RELEASE);
        return;
    }
    if (token & NV_WARM_TOKEN) {         /* reWW */
        uint32_t k = token & (NV_WARM_SLOTS - 1);
        if (data != s_warm[k].inline_words) {
            if (warm_arena_owns(data)) warm_arena_give(data);
            else if (up_arena_owns(data)) up_arena_give(data);
            else free(data);
        }
        s_direct_up_exec_seq++;
        __atomic_store_n(&s_warm[k].data, NULL, __ATOMIC_RELEASE);   /* last: the title may take it now */
        return;
    }
    s_direct_up[token].data = NULL;
    s_direct_up_freed_at[token] = ++s_direct_up_exec_seq;
    if (data != s_direct_up[token].inline_words) {
        if (up_arena_owns(data)) up_arena_give(data); /* reWW */
        else free(data);
    }
    s_direct_up_free[(uint32_t)s_direct_up_tail % NV_DIRECT_UP_SLOTS] = token;
    MemoryBarrier();
    InterlockedExchange(&s_direct_up_tail, s_direct_up_tail + 1);
}

/* Executor thread, between frames. A dead record with no token pending can no
 * longer be reached: its token is the only way to it. */
static void direct_reap(void)
{
    NvDirectRecord **p;
    EnterCriticalSection(&s_direct_lock);
    p = &s_direct_dead;
    while (*p) {
        NvDirectRecord *r = *p;
        if (r->sent != r->run) { p = &r->next; continue; }
        *p = r->next;
        s_direct_slot[r->slot] = NULL;
        s_direct_free[s_direct_free_count++] = r->slot;
        direct_resident_free(&r->draw);
        free(r->indices); free(r);
    }
    {
        NvDirectPb **q = &s_direct_pb_dead;
        while (*q) {
            NvDirectPb *r = *q;
            if (r->pending) { q = &r->next; continue; }
            *q = r->next;
            s_direct_pb_slot[r->slot] = NULL;
            s_direct_pb_free[s_direct_pb_free_count++] = r->slot;
            direct_pb_free(r);
        }
    }
    LeaveCriticalSection(&s_direct_lock);
}

/* reWW: a run of copied packet words, as the ring walker takes them (pb_walk):
 * the bulk words of a packet (vertex program and constant uploads, element
 * and inline data) through nv2a_pb_exec_payload in one go, the rest one
 * method at a time. Word by word, the program uploads of the replayed
 * packets were ~8% of the executor on the console (run 2: each word went
 * through the method switch to nv2a_vsh_program_word). Same state either
 * way: the payload path is the one the ring already uses. */
static void direct_exec_words(const uint32_t *data, uint32_t words)
{
    for (uint32_t at = 0; at < words; ) {
        uint32_t w = data[at++], count = (w >> 18) & 0x7FFu, i;
        uint32_t subch = (w >> 13) & 7u, method = w & 0x1FFCu;
        int noninc = (w & 0xE0000000u) == 0x40000000u;
        if (count > words - at) count = words - at;
        i = count ? nv2a_pb_exec_payload(subch, method, data + at, count, noninc) : 0;
        at += i;
        for (; i < count; i++)
            nv2a_pb_exec_method(subch, noninc ? method : method + i * 4, data[at++]);
    }
}

/* Executor thread: what the copied words would have done. A draw is the BEGIN, element
 * and END cases of nv2a_pb_exec_method run as one, as direct_execute runs an index
 * record, so the native encoder keeps the draw's resident geometry across frames. */
static void direct_execute_pushbuffer(uint32_t token)
{
    NvDirectPb *r = token < NV_DIRECT_PB_SLOTS ? s_direct_pb_slot[token] : NULL;
    if (!r) {
        static unsigned told;
        nv2a_pb_dump_recent("unknown pushbuffer token");
        if (told++ < 8) fprintf(stderr, "[DIRECT] unknown pushbuffer token %u\n", token);
        return;
    }
    for (uint32_t k = 0; k < r->nruns; k++) {
        const NvDirectPbRun *run = &r->runs[k];
        if (run->draw < 0) {
            if (run->end > run->at) direct_exec_words(r->data + run->at, run->end - run->at); /* reWW */
        } else {
            NvDirectPbDraw *d = &r->draws[run->draw];
            s_gpu.prim = d->draw.prim;
            s_gpu.inline_count = 0; s_gpu.imm_count = 0;
            s_gpu.idx = d->indices;   /* reWW: read in place, not copied */
            s_gpu.idx_count = d->draw.count;
            g_nv2a_direct_draw = &d->draw;
            draw_primitive();
            g_nv2a_direct_draw = NULL;
            s_gpu.idx = s_gpu.idx_buf;
            s_gpu.prim = 0;
            s_gpu.inline_count = 0; s_gpu.imm_count = 0;
            s_direct_pb_draws++;
        }
    }
    InterlockedDecrement(&r->pending);
}

/* Executor thread: what walking the list would have ended in. draw_primitive
 * keeps every policy that applies to a pushbuffer draw. */
/* reT2T: the next draws' data, asked for before they are reached. A frame draws in the last one's order (Order), and a resident mesh
 * costs some fifteen cache lines: its record, and the guest bytes its check looks at, each a wait of ~150 ns. One step a draw: three
 * draws ahead the record; two ahead, with the record here, the way that hit last where that is not the first (one draw in five); one
 * ahead the guest bytes. Hints only: a wrong guess or a full list costs nothing. (Until 25 Dec one or two lines went out a command
 * and the next draw's record waited behind the bytes of the one before; a recording of the busy scenes, which have three commands
 * a draw, showed three lines in four asked for too late or never.) RESOT_AHEAD=0: off. */
static Order s_order_x;                                     /* executor: the frame's index lists by slot */
static uint32_t s_ahead_rec, s_ahead_way, s_ahead_mesh;     /* places in the last frame's order up to which each step is done */
static inline const NvDirectResident *ahead_resident(const NvDirectRecord *r)
{
    return r->draw.way && r->draw.more ? &r->draw.more[r->draw.way - 1] : &r->draw.resident;
}
static void ahead_mesh(const NvDirectRecord *r)
{
    const NvDirectResident *q = ahead_resident(r);
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    if (!q->source) return;
    if (q->bytes > 1024) {
        const int calm = s_ng_frame_id - q->since >= 60;       /* as ng_resident_hit chooses them */
        const uint32_t turn = 1 + ((s_ng_frame_id + r->draw.count) & 7);
        for (uint32_t k = 0; k < 10; k++)
            if (!calm || !k || k == 9 || k == turn) { ahead_push(mem + q->probe_at[k]); ahead_push(mem + q->probe_at[k] + 63); }
    } else for (uint32_t k = 0; k < 8 && q->probe_hash[k]; k++) {   /* small: all of it, by its spans (ng_res_probe_hashes) */
        const uint8_t *p = mem + q->probe_at[k], *end = p + q->probe_hash[k];
        for (p = (const uint8_t *)((uintptr_t)p & ~(uintptr_t)63); p < end; p += 64) ahead_push(p);
    }
}
static void direct_ahead(void)                              /* before and after a draw */
{
    const uint32_t old = s_order_x.now ^ 1u, n = s_order_x.n[old], at = s_order_x.at;
    const uint16_t *l = s_order_x.id[old];
    uint32_t rec = s_ahead_rec, way = s_ahead_way, mesh = s_ahead_mesh, end;
    const NvDirectRecord *r;
    if (rec < at || rec > at + 3) rec = at;                 /* the order jumped, or a new frame */
    if (way < at) way = at;
    if (way > rec) way = rec;
    if (mesh < at) mesh = at;
    if (mesh > way) mesh = way;
    for (end = at + 1 < way ? at + 1 : way; mesh < end; mesh++) if ((r = s_direct_slot[l[mesh]])) ahead_mesh(r);
    for (end = at + 2 < rec ? at + 2 : rec; way < end; way++)
        if ((r = s_direct_slot[l[way]]) && ahead_resident(r) != &r->draw.resident) {
            const char *q = (const char *)ahead_resident(r);
            for (uint32_t k = 0; k < offsetof(NvDirectResident, key); k += 64) ahead_push(q + k);
            ahead_push(q + offsetof(NvDirectResident, key) - 1);
        }
    for (end = at + 3 < n ? at + 3 : n; rec < end; rec++)
        if ((r = s_direct_slot[l[rec]]))
            for (uint32_t k = offsetof(NvDirectRecord, indices); k < offsetof(NvDirectRecord, draw.resident.key); k += 64) {
                if (rec == at) __builtin_prefetch((const char *)r + k); else ahead_push((const char *)r + k);
            }
    s_ahead_rec = rec; s_ahead_way = way; s_ahead_mesh = mesh;
}
/* reT2T, RESOT_VERTEX_WATCH=1 (a test): the game's sprites (36-byte vertices, D3D's DrawVertices) lie in three buffers it fills in turn, and only D3D's
 * wait for a fence keeps it from writing over corners not drawn yet: are they at the executor's draw what they were at the title's draw call? */
typedef struct { uint32_t va, count, crc, flip; } NvVertexWatch;
static NvVertexWatch s_vwatch[16384];
static volatile uint32_t s_vwatch_put, s_vwatch_get;
int g_nv2a_vertex_watch = -1;
static uint32_t vertex_watch_crc(uint32_t va, uint32_t bytes)
{
    const uint8_t *p = (const uint8_t *)xbox_GetMemoryOffset() + va;
    uint32_t c = ~0u, i = 0;
    for (; i + 8 <= bytes; i += 8) { uint64_t v; memcpy(&v, p + i, 8); c = __crc32cd(c, v); }
    for (; i < bytes; i++) c = __crc32cb(c, p[i]);
    return c;
}
void nv2a_vertex_watch_title(uint32_t va, uint32_t count)
{
    static uint32_t flip = ~0u, n, corners, said;
    NvVertexWatch *w = &s_vwatch[s_vwatch_put & 16383u];
    if (!count || s_vwatch_put - s_vwatch_get >= 16384u) return;
    if (flip != (uint32_t)s_direct_flips_issued) {
        if (flip % 600u == 0 && said++ < 60) fprintf(stderr, "[VWATCH] flip %u: %u sprite draws, %u corners (the three buffers hold 24000)\n", flip, n, corners);
        flip = (uint32_t)s_direct_flips_issued; n = corners = 0;
    }
    w->va = XBOX_CONTIG_BASE | (va & 0x0FFFFFFFu); w->count = count; w->flip = flip; w->crc = vertex_watch_crc(w->va, count * 36u);
    n++; corners += count;
    __atomic_store_n(&s_vwatch_put, s_vwatch_put + 1u, __ATOMIC_RELEASE);
}
void nv2a_vertex_watch_executor(uint32_t va, uint32_t count)
{
    static uint64_t checked, changed, lost; static uint32_t said;
    uint32_t put = __atomic_load_n(&s_vwatch_put, __ATOMIC_ACQUIRE), at;
    va = XBOX_CONTIG_BASE | (va & 0x0FFFFFFFu);
    for (at = s_vwatch_get; at != put; at++) if (s_vwatch[at & 16383u].va == va && s_vwatch[at & 16383u].count == count) break;
    if (at == put) { lost++; return; }
    lost += at - s_vwatch_get;
    {
        const NvVertexWatch w = s_vwatch[at & 16383u];
        s_vwatch_get = at + 1u; checked++;
        if (vertex_watch_crc(w.va, w.count * 36u) != w.crc) {
            changed++;
            if (said++ < 300)
                fprintf(stderr, "[VWATCH] overwritten: sprite of flip %u, title now at %u, executor done %u; %08X, %u corners\n",
                        w.flip, (uint32_t)s_direct_flips_issued, (uint32_t)s_direct_flips_done, w.va, w.count);
        }
        if (checked % 50000u == 0) fprintf(stderr, "[VWATCH] %llu sprite draws checked, %llu overwritten before they were drawn, %llu not matched\n",
                (unsigned long long)checked, (unsigned long long)changed, (unsigned long long)lost);
    }
}
/* Title: it is about to write into the `bytes` at `va` anew (the next of the sprite buffers, after D3D's wait): is a draw from there still to be executed? This finds every
 * wait that ends too early, also when the executor then wins the race. */
static uint32_t s_vwatch_moves, s_vwatch_early, s_vwatch_early_draws, s_vwatch_early_corners;
void nv2a_vertex_watch_move(uint32_t va, uint32_t bytes)
{
    const uint32_t put = s_vwatch_put; uint32_t at = __atomic_load_n(&s_vwatch_get, __ATOMIC_ACQUIRE), n = 0, corners = 0;
    va = XBOX_CONTIG_BASE | (va & 0x0FFFFFFFu);
    for (; at != put; at++) if (s_vwatch[at & 16383u].va - va < bytes) { n++; corners += s_vwatch[at & 16383u].count; }
    s_vwatch_moves++;
    if (n) { s_vwatch_early++; s_vwatch_early_draws += n; s_vwatch_early_corners += corners; }
}
static void vertex_watch_report(void)
{
    static uint32_t m, e, d, c;
    if (g_nv2a_vertex_watch <= 0 || s_vwatch_moves == m) return;
    fprintf(stderr, "[VWATCH] next sprite buffer taken %u times, %u of them with draws still to come from it (%u draws, %u corners)\n",
            s_vwatch_moves - m, s_vwatch_early - e, s_vwatch_early_draws - d, s_vwatch_early_corners - c);
    m = s_vwatch_moves; e = s_vwatch_early; d = s_vwatch_early_draws; c = s_vwatch_early_corners;
}
static int direct_ahead_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_AHEAD"); on = !(e && *e == '0'); }
    return on;
}
static void direct_execute(uint32_t token)
{
    NvDirectRecord *r = token < NV_DIRECT_SLOTS ? s_direct_slot[token] : NULL;
    NvDirectDraw *d;
    if (!r) {
        static unsigned told;
        nv2a_pb_dump_recent("unknown token");
        if (told++ < 8) fprintf(stderr, "[DIRECT] unknown token %u\n", token);
        return;
    }
    d = &r->draw;
    const int ahead = direct_ahead_on();
    if (ahead) {
        order_frame(&s_order_x, s_ng_frame_id);
        order_use(&s_order_x, token);
        direct_ahead();
        ahead_run(6);
    }
    s_gpu.prim = d->prim;
    s_gpu.idx_count = d->count;
    s_gpu.inline_count = 0; s_gpu.imm_count = 0;
    s_gpu.idx = r->indices;   /* reWW: read in place, not copied */
    g_nv2a_direct_draw = d;
    draw_primitive();
    g_nv2a_direct_draw = NULL;
    if (ahead) { direct_ahead(); ahead_run(8); }
    s_gpu.idx = s_gpu.idx_buf;
    s_direct_draws++; s_direct_indices += d->count;
    s_gpu.prim = 0;
    r->run = r->run + 1;
}

/* Executor thread: what BEGIN, DRAW_ARRAYS.. and END would have ended in. */
static void direct_execute_arrays(uint32_t start_count)
{
    uint32_t start = start_count >> 16, count = start_count & 0xFFFFu;
    for (uint32_t i = 0; i < count; i++) s_gpu.idx_buf[i] = (uint16_t)(start + i);
    s_gpu.idx = s_gpu.idx_buf;
    s_gpu.prim = s_direct_array_prim;
    s_gpu.idx_count = count;
    s_gpu.inline_count = 0; s_gpu.imm_count = 0;
    draw_primitive();
    s_direct_arrays++;
    s_gpu.prim = 0;
}

/* Executor thread: what BEGIN, INLINE_ARRAY.. and END would have ended in. */
static void direct_execute_up(uint32_t token)
{
    uint32_t *data;
    if (!direct_slot_ready(&token)) {
        static unsigned told;
        nv2a_pb_dump_recent("unknown UP token");
        if (told++ < 8) fprintf(stderr, "[DIRECT] unknown UP token %u\n", token);
        return;
    }
    data = up_data(token);
    s_gpu.prim = up_prim(token);
    s_gpu.idx_count = 0; s_gpu.imm_count = 0;
    s_gpu.inline_count = up_words(token);
    memcpy(s_gpu.inline_buf, data, (size_t)s_gpu.inline_count * 4);
    s_direct_ups++; s_direct_up_words += s_gpu.inline_count;
    draw_inline_array();
    s_gpu.prim = 0; s_gpu.inline_count = 0;
    direct_slot_free(token, data);
}

/* Executor thread: VERTEX_DATA_ARRAY_FORMAT and _OFFSET. Word 0 is 1 if formats are
 * set, 1..16 the formats, 17 a mask of offsets set, 18..33 the offsets. */
static void direct_execute_vertex_state(uint32_t token)
{
    uint32_t *data;
    if (!direct_slot_ready(&token)) {
        nv2a_pb_dump_recent("unknown vertex state token");
        return;
    }
    data = up_data(token);
    /* reT2T: most of these set the formats they already have (500 a frame, a hundred loads and stores each) */
    if (data[0] && (!s_attr_formats_set || memcmp(s_attr_formats, data + 1, sizeof s_attr_formats))) {
        for (uint32_t i = 0; i < NV_VERTEX_ATTRS; i++) {
            VertexAttr *a = &s_gpu.attr[i];
            a->type = data[1 + i] & 0x0F;
            a->size = (data[1 + i] >> 4) & 0x0F;
            a->stride = (data[1 + i] >> 8) & 0xFF;
        }
        memcpy(s_attr_formats, data + 1, sizeof s_attr_formats);
        s_attr_formats_set = 1;
    }
    for (uint32_t m = data[17] & ((1u << NV_VERTEX_ATTRS) - 1u); m; m &= m - 1) {
        const uint32_t i = (uint32_t)__builtin_ctz(m);
        s_gpu.attr[i].offset = dma_resolve(data[18 + i]);
    }
    direct_slot_free(token, data);
}

/* Executor thread: see NV097_RESOT_DIRECT_PACKETS. Only ever holds what the capture
 * accepted, packets on subchannels the routine wrote, with no JUMP or CALL. */
static void direct_execute_packets(uint32_t token)
{
    uint32_t *data, words;
    if (!direct_slot_ready(&token)) {
        nv2a_pb_dump_recent("unknown packets token");
        return;
    }
    data = up_data(token);
    words = up_words(token);
    direct_exec_words(data, words); /* reWW: bulk words in one go */
    direct_slot_free(token, data);
}

#define DIRECT_SLOT(what) \
    if (!direct_slot_ready(&token)) { \
        direct_unknown_token(what, token); \
        nv2a_pb_dump_recent("unknown " what " token"); \
        return; \
    } \
    data = up_data(token)

/* Executor thread: a combiner program object as 0x002A2693..0x002A2752 sends it. Word 0
 * is 1 if the final combiner applies, then the object's first 0x39 words. */
static void direct_execute_combiner(uint32_t token)
{
    uint32_t *data, *p;
    DIRECT_SLOT("combiner");
    p = data + 1;
    for (uint32_t i = 0; i < 8; i++) {
        s_gpu.rc.alpha_icw[i] = p[i];
        s_gpu.rc.factor0[i] = p[10 + i];
        s_gpu.rc.factor1[i] = p[18 + i];
        s_gpu.rc.alpha_ocw[i] = p[26 + i];
        s_gpu.rc.color_icw[i] = p[34 + i];
        s_gpu.rc.color_ocw[i] = p[45 + i];
    }
    if (data[0]) { s_gpu.rc.final0 = p[8]; s_gpu.rc.final1 = p[9]; }
    s_gpu.clip_plane_mode = p[42];
    s_gpu.rc.final_c0 = p[43];
    s_gpu.rc.final_c1 = p[44];
    s_gpu.rc.control = p[53];
    s_gpu.rc.dot_mapping = p[55]; s_gpu.rc.stage_input = p[56];   /* reT2T */
    s_gpu.rc_seen = 1;
    direct_slot_free(token, data);
}

/* Executor thread: bump-environment words of stages 1 to 3 (0x0029B9B6..0x0029B9F3). */
static void direct_execute_bump(uint32_t token)
{
    uint32_t *data;
    DIRECT_SLOT("bump");
    for (uint32_t s = 0; s < 3; s++)
        for (uint32_t i = 0; i < 6; i++)
            tex_stage_method(0x1B68 + s * 0x40 + i * 4, data[s * 6 + i]);
    direct_slot_free(token, data);
}

/* Executor thread: one immediate call: first method, then its values. */
static void direct_execute_immediate(uint32_t token)
{
    uint32_t *data;
    DIRECT_SLOT("immediate");
    for (uint32_t i = 1; i < up_words(token); i++)
        imm_vertex_method(data[0] + (i - 1) * 4, data[i]);
    direct_slot_free(token, data);
}

/* reT2T, executor thread: NV097_RESOT_DIRECT_LIST. The two calls every picture and letter is made of are written
 * out, the others go through the method table. */
static void direct_execute_list(uint32_t token)
{
    uint32_t *data, n, i, flags;
    DIRECT_SLOT("vertex list");
    n = up_words(token); flags = data[0];
    if (flags & 0x100u) nv2a_pb_exec_method(0, NV097_RESOT_DIRECT_BEGIN, flags & 0xFFu);
    for (i = 1; i < n; ) {
        uint32_t m = data[i] & 0xFFFFu, c = data[i] >> 16, k;
        const uint32_t *w = data + i + 1;
        if (i + 1 + c > n) break;
        if (m == NV097_SET_VERTEX4F && c == 4) {
            memcpy(s_gpu.imm_attr[0], w, 16);
            s_gpu.imm_used |= 1;
            imm_emit_vertex();
        } else if (c == 2 && m > NV097_SET_VERTEX_DATA2F_M && m < NV097_SET_VERTEX_DATA2F_M + NV_VERTEX_ATTRS * 8) {
            float *a = s_gpu.imm_attr[(m - NV097_SET_VERTEX_DATA2F_M) / 8];
            memcpy(a, w, 8); a[2] = 0.0f; a[3] = 1.0f;
            s_gpu.imm_used |= (uint16_t)(1u << ((m - NV097_SET_VERTEX_DATA2F_M) / 8));
        } else
            for (k = 0; k < c; k++) imm_vertex_method(m + k * 4, w[k]);
        i += 1 + c;
    }
    direct_slot_free(token, data);
    if (flags & 0x200u) nv2a_pb_exec_method(0, NV097_RESOT_DIRECT_END, 0);
}

/* Executor thread: SURFACE_CLIP_HORIZONTAL and _VERTICAL. */
static void direct_execute_clip(uint32_t token)
{
    uint32_t *data;
    DIRECT_SLOT("clip");
    s_gpu.clip_x = data[0] & 0xFFFFu; s_gpu.clip_w = data[0] >> 16;
    s_gpu.clip_y = data[1] & 0xFFFFu; s_gpu.clip_h = data[1] >> 16;
    direct_slot_free(token, data);
}

/* Executor thread: one clear: rectangle, values and mask. The clear itself keeps the
 * executor's one implementation, under its method number. */
static void direct_execute_clear(uint32_t token)
{
    uint32_t *data;
    DIRECT_SLOT("clear");
    nv2a_pb_exec_method(0, 0x1D98, data[0]);
    nv2a_pb_exec_method(0, 0x1D9C, data[1]);
    s_gpu.zstencil_clear = data[2];
    s_gpu.clear_color = data[3];
    nv2a_pb_exec_method(0, NV097_CLEAR_SURFACE, data[4]);
    direct_slot_free(token, data);
}

/* Executor thread: TRANSFORM_CONSTANT_LOAD, then the words as the batched path takes them. */
static void direct_execute_constants(uint32_t token)
{
    uint32_t *data;
    DIRECT_SLOT("constants");
    nv2a_vsh_set_constant_load(data[0]);
    nv2a_vsh_constant_words(data + 1, up_words(token) - 1);
    direct_slot_free(token, data);
}

/* Executor thread: load slot, then the program's words. */
static void direct_execute_program(uint32_t token)
{
    uint32_t *data;
    DIRECT_SLOT("program");
    nv2a_vsh_set_load_slot(data[0]);
    nv2a_vsh_program_words(data + 1, up_words(token) - 1);
    direct_slot_free(token, data);
}

/* Executor thread: the viewport lives in the constant file, c[59] offset, c[58] scale. */
static void direct_execute_viewport(uint32_t token)
{
    uint32_t *data;
    DIRECT_SLOT("viewport");
    for (uint32_t i = 0; i < 4; i++) {
        nv2a_vsh_constant_component(59, i, data[1 + i]);
        if (data[0]) nv2a_vsh_constant_component(58, i, data[5 + i]);
    }
    direct_slot_free(token, data);
}

/* Executor thread: see NV097_RESOT_DIRECT_FIXED_COMBINER. */
static void direct_execute_fixed_combiner(uint32_t token)
{
    uint32_t *data;
    DIRECT_SLOT("fixed combiner");
    s_gpu.rc.control = data[0];
    s_gpu.rc_seen = 1;
    for (uint32_t i = 0; i < 8; i++) {
        s_gpu.rc.color_icw[i] = data[1 + i];
        s_gpu.rc.color_ocw[i] = data[9 + i];
        s_gpu.rc.alpha_icw[i] = data[17 + i];
        s_gpu.rc.alpha_ocw[i] = data[25 + i];
    }
    direct_slot_free(token, data);
}

/* Executor thread: the stage's registers 0x08, 0x0C and 0x14. */
static void direct_execute_texture(uint32_t token)
{
    uint32_t *data, base;
    if (!direct_slot_ready(&token)) {
        nv2a_pb_dump_recent("unknown texture token");
        return;
    }
    data = up_data(token);
#if defined(__SWITCH__)
    if (!s_tex_record && data[0] < 4) {     /* reT2T: neither the edges nor the filter say whether there is a picture */
        Texture *t = &s_gpu.texs[data[0]];
        t->addr_u = data[1] & 0xF; t->addr_v = (data[1] >> 8) & 0xF;
        t->filter = data[3];
        direct_slot_free(token, data);
        return;
    }
#endif
    base = NV_TEX_FIRST + data[0] * 0x40;
    tex_stage_method(base + 0x08, data[1]);
    tex_stage_method(base + 0x0C, data[2]);
    tex_stage_method(base + 0x14, data[3]);
    direct_slot_free(token, data);
}

/* Executor thread: the fields SURFACE_PITCH, COLOR_OFFSET, ZETA_OFFSET and
 * DEPTH_TEST_ENABLE would have set. Slots are shared with UP. */
static void direct_execute_surface(uint32_t token)
{
    uint32_t *data;
    if (!direct_slot_ready(&token)) {
        nv2a_pb_dump_recent("unknown surface token");
        return;
    }
    data = up_data(token);
    s_gpu.pitch = data[0] & 0xFFFFu;
    s_gpu.zeta_pitch = data[0] >> 16;
    if (s_ftrace == 2)
        fprintf(stderr, "[FTRACE] color offset -> %08X%c", data[1], 10);
    s_gpu.color_offset = data[1];
    s_gpu.zeta_offset = data[2];
    s_gpu.depth_test = data[3];
    direct_slot_free(token, data);
}

/* Executor thread: the fog fields FOG_ENABLE, FOG_MODE and FOG_PARAM would have set.
 * Disabling writes only the enable, as 0x002A1471 does. Slots are shared with UP. */
static void direct_execute_fog(uint32_t token)
{
    uint32_t *data;
    if (!direct_slot_ready(&token)) {
        nv2a_pb_dump_recent("unknown fog token");
        return;
    }
    data = up_data(token);
    s_gpu.fog_enable = data[0];
    if (data[0]) {
        s_gpu.fog_mode = data[1];
        memcpy(&s_gpu.fog_param[0], &data[2], 4);
        memcpy(&s_gpu.fog_param[1], &data[3], 4);
    }
    direct_slot_free(token, data);
}

/* RESOT_FRAME_LOG=<file>: one line per guest flip, milliseconds since the last,
 * for percentiles. Written in blocks so that it does not disturb what it times. */
static void direct_frame_log(void)
{
    static const char *path = (const char *)-1;
    static FILE *file;
    static LARGE_INTEGER last, frequency;
    static char block[65536];
    static uint32_t used;
    LARGE_INTEGER now;
    if (path == (const char *)-1) {
        path = getenv("RESOT_FRAME_LOG");
        if (path) file = fopen(path, "w");
        QueryPerformanceFrequency(&frequency);
    }
    if (!file) return;
    QueryPerformanceCounter(&now);
    if (last.QuadPart) {
        used += (uint32_t)snprintf(block + used, 32, "%.3f\n",
            1000.0 * (double)(now.QuadPart - last.QuadPart) / (double)frequency.QuadPart);
        if (used > 4096) { fwrite(block, 1, used, file); fflush(file); used = 0; }
    }
    last = now;
}

/* Executor thread, at each guest flip. */
static void vertex_watch_report(void);
static void direct_flip(void)
{
    static LARGE_INTEGER last, frequency;
    LARGE_INTEGER now;
    direct_frame_log();
    if (nv2a_direct_mode() <= 0) return;
    direct_reap();
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    if (now.QuadPart - last.QuadPart < 5 * frequency.QuadPart) return;
    last = now;
    fprintf(stderr, "[DIRECT] %llu tokens, %llu ring words avoided, %llu draws, %llu indices; "
        "%llu records, %llu lists changed (%llu found only by the full hash), %llu table full, %llu refused; %llu left unused for 30 s\n",
        (unsigned long long)s_direct_tokens, (unsigned long long)s_direct_words,
        (unsigned long long)s_direct_draws, (unsigned long long)s_direct_indices,
        (unsigned long long)s_direct_records, (unsigned long long)s_direct_changed,
        (unsigned long long)s_direct_list_probe_missed,
        (unsigned long long)s_direct_full, (unsigned long long)s_direct_long, (unsigned long long)s_direct_aged);
    fprintf(stderr, "[DIRECT] draw-order predictor: %llu of %llu lookups found without the buckets\n",
        (unsigned long long)s_direct_pred_hits, (unsigned long long)s_direct_tokens);
    fprintf(stderr, "[DRAWS] by path: direct indexed %llu, pushbuffer %llu, user-pointer %llu; Begin/End token "
        "immediate %llu inline %llu indexed %llu; ring immediate %llu inline %llu indexed %llu\n",
        (unsigned long long)s_direct_draws, (unsigned long long)s_direct_pb_draws, (unsigned long long)s_direct_ups,
        (unsigned long long)s_draw_path[0][0], (unsigned long long)s_draw_path[0][1],
        (unsigned long long)s_draw_path[0][2], (unsigned long long)s_draw_path[1][0],
        (unsigned long long)s_draw_path[1][1], (unsigned long long)s_draw_path[1][2]);
    {
    extern volatile uint32_t g_ret2t_fence_waits, g_ret2t_fence_wait_us;   /* kernel_bridge.c: D3D's sleep until a fence */
    static uint32_t waits, us; static LONG flips;
    uint32_t w = g_ret2t_fence_waits, u = g_ret2t_fence_wait_us; LONG f = s_direct_flips_issued;
    fprintf(stderr, "[DIRECT] flips: %ld issued, %ld executed; title waited %llu times, %llu after 100 ms; slept for a fence %u times in %ld frames, %.2f ms a frame\n",
        (long)s_direct_flips_issued, (long)s_direct_flips_done,
        (unsigned long long)s_direct_flip_waits, (unsigned long long)s_direct_flip_timeouts, w - waits, (long)(f - flips), f != flips ? (u - us) / 1000.0 / (f - flips) : 0.0);
    { extern void ret2t_fence_wait_report(long); ret2t_fence_wait_report((long)(f - flips)); }
    vertex_watch_report();
    waits = w; us = u; flips = f;
    }
    fprintf(stderr, "[DIRECT] pushbuffers: %llu runs, %llu draws, %llu records, %llu changed, "
        "%llu not plain packets, %llu table full\n",
        (unsigned long long)s_direct_pb_runs, (unsigned long long)s_direct_pb_draws,
        (unsigned long long)s_direct_pb_records, (unsigned long long)s_direct_pb_changed,
        (unsigned long long)s_direct_pb_refused, (unsigned long long)s_direct_pb_full);
    fprintf(stderr, "[DIRECT] %llu array draws, %llu user-pointer draws, %llu words; %llu refused\n",
        (unsigned long long)s_direct_arrays, (unsigned long long)s_direct_ups,
        (unsigned long long)s_direct_up_words, (unsigned long long)s_direct_up_refused);
    fprintf(stderr, "[DIRECT] long slots: %llu from the arena, %llu by malloc (arena full, busy or too long), %u KB in use\n",
        (unsigned long long)s_up_arena_takes, (unsigned long long)s_up_arena_misses,
        (unsigned)((s_up_arena_head - s_up_arena_tail) / 256u)); /* reWW */
    fprintf(stderr, "[DIRECT] slot lane: %llu taken (words %u), %llu found it full\n",
        (unsigned long long)s_lane_title.takes, s_lane_title.head, (unsigned long long)s_lane_title.busy); /* reT2T */
    fprintf(stderr, "[DIRECT] warm slots: %llu taken, %llu in use already (old pool instead); long ones: %llu, %llu did not fit\n",
        (unsigned long long)s_warm_title.takes, (unsigned long long)s_warm_title.busy,
        (unsigned long long)s_warm_at.takes, (unsigned long long)s_warm_at.misses); /* reWW */
    /* What the draws last saw: a wrong token shows here long before it can be found in a picture. */
    fprintf(stderr, "[DIRECT] state: xf %u, surface %08X pitch %u clip %u,%u %ux%u format %X; c58 %g %g %g %g c59 %g %g %g %g\n",
        s_gpu.xf_mode, s_gpu.color_offset, s_gpu.pitch, s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h, s_gpu.format,
        nv2a_vsh_constant(58)[0], nv2a_vsh_constant(58)[1], nv2a_vsh_constant(58)[2], nv2a_vsh_constant(58)[3],
        nv2a_vsh_constant(59)[0], nv2a_vsh_constant(59)[1], nv2a_vsh_constant(59)[2], nv2a_vsh_constant(59)[3]);
    {
        const uint32_t *pw; const uint8_t *pi; uint32_t pn = 0, pc = nv2a_vsh_pack_gpu(&pw, &pi, &pn);
        fprintf(stderr, "[DIRECT] program: %u instructions, %u inputs, first %08X %08X; input 0 is %u\n",
            pc, pn, pc ? pw[0] : 0, pc ? pw[1] : 0, pn ? pi[0] : 99);
    }
    for (int i = 0; i < 4; i++)
        fprintf(stderr, "[DIRECT] attr %d: type %u size %u stride %u offset %08X\n", i,
            s_gpu.attr[i].type, s_gpu.attr[i].size, s_gpu.attr[i].stride, s_gpu.attr[i].offset);
    fprintf(stderr, "[DIRECT] resident: %llu hits, %llu changed, %llu new, %llu in the ring; "
        "%llu bytes uploaded, %llu avoided, %llu resets, %llu moved in time, %u source bytes; %llu sweeps dropped %llu KB; %llu changes missed by probes; checks: %llu full (small), %llu full, %llu probes\n",
        (unsigned long long)s_direct_res_hits, (unsigned long long)s_direct_res_changed,
        (unsigned long long)s_direct_res_new, (unsigned long long)s_direct_res_ring,
        (unsigned long long)s_direct_res_upload, (unsigned long long)s_direct_res_avoided,
        (unsigned long long)s_direct_res_resets, (unsigned long long)s_direct_res_renewed, s_direct_source_bytes,
        (unsigned long long)s_direct_res_sweeps, (unsigned long long)(s_direct_res_evicted >> 10),
        (unsigned long long)s_direct_res_probe_miss, (unsigned long long)s_direct_res_checks[0],
        (unsigned long long)s_direct_res_checks[1], (unsigned long long)s_direct_res_checks[2]);
    fprintf(stderr, "[DIRECT] resident stored again: moved %llu (%llu KB), constants %llu (%llu KB), layout %llu (%llu KB), "
        "bytes changed %llu (%llu KB); %llu of them drawn earlier in the same frame\n",
        (unsigned long long)s_direct_res_why[0], (unsigned long long)(s_direct_res_why[4] >> 10),
        (unsigned long long)s_direct_res_why[1], (unsigned long long)(s_direct_res_why[5] >> 10),
        (unsigned long long)s_direct_res_why[2], (unsigned long long)(s_direct_res_why[6] >> 10),
        (unsigned long long)s_direct_res_why[3], (unsigned long long)(s_direct_res_why[7] >> 10),
        (unsigned long long)s_direct_res_why[8]);
}

/* RE-SoT: the Switch host's stall report (port/switch/src/main_switch.c),
 * when KickOffs stop: what the title might be waiting for on this path. */
void nv2a_direct_stall_report(void)
{
    fprintf(stderr, "[STALL] direct: user-pointer slots free %ld of %d, records free %u,"
            " pushbuffer records free %u, flips %ld issued %ld executed\n",
            (long)(s_direct_up_tail - s_direct_up_head), NV_DIRECT_UP_SLOTS,
            s_direct_free_count, s_direct_pb_free_count, (long)s_direct_flips_issued, (long)s_direct_flips_done);
}
