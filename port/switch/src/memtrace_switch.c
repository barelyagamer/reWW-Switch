/*
 * reT2T diagnosis (cmake -DRESOT_MEMTRACE=ON, off in every other build): the memory accesses of the drawing code and of the
 * title thread's host part, for a model of the Switch's caches on the PC (devdata/tools/ret2t/cachesim.c). The idea is
 * renut_nx_ultimate_base's miss census; here the compiler does the recording: the files named in CMakeLists.txt are built
 * with -fsanitize=thread, which puts a call in front of every load and store, and these are the functions it calls.
 *
 * sdmc:/switch/reWW/memtrace.txt with a number N starts a recording of N frames; logs/memtrace-<k>-<thread>.bin: records of
 * 16 bytes, { uint32 code offset, uint32 the word a 4 or 8 byte load gets (its low half), uint64 address (48 bits) | bytes << 48 (13 bits) |
 * prefetch << 61 | write << 62 | frame mark << 63 }. The first record is the guest memory's base address, code offset 0xFFFFFFFF.
 */
#include <switch.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef RESOT_DIR
#define RESOT_DIR "sdmc:/switch/reWW"
#endif
#define SLOTS 7
#define CAP (192u << 20)
#define W (1ull << 62)
#define P (1ull << 61)
#define MARK (1ull << 63)

extern char _start;
extern volatile uint32_t g_resot_flip_count;
typedef struct { uint8_t *buf; size_t at; uint32_t flip; } Slot;
static Slot s_slot[SLOTS];
static volatile int s_on, s_used, s_started;
static volatile uint32_t s_round;
static __thread Slot *t_slot;
static __thread uint32_t t_round;

static void put(Slot *s, uint32_t pc, uint32_t word, uint64_t v)
{
    uint32_t *o = (uint32_t *)(s->buf + s->at);
    if (s->at + 16 > CAP) return;
    o[0] = pc; o[1] = word; *(uint64_t *)(o + 2) = v;
    s->at += 16;
}
extern ptrdiff_t g_xbox_mem_offset;
static void rec(const void *p, uint64_t bytes, uint64_t kind, void *ret)
{
    Slot *s;
    uint64_t tp;
    __asm__("mrs %0, tpidr_el0" : "=r"(tp));
    if (!tp) return;                                    /* a thread without thread-locals (newlib_switch.c, resot_nx_set_tp) */
    s = t_slot;
    if (t_round != s_round) {
        int k = __atomic_fetch_add(&s_used, 1, __ATOMIC_RELAXED);
        t_round = s_round;
        t_slot = s = k < SLOTS ? &s_slot[k] : NULL;
        if (s) s->flip = ~0u;
    }
    if (!s || !s->buf) return;
    if (s->flip != g_resot_flip_count) {
        if (!s->at) put(s, 0xFFFFFFFFu, 0, (uint64_t)g_xbox_mem_offset & 0xFFFFFFFFFFFFull);
        s->flip = g_resot_flip_count; put(s, 0, 0, MARK | s->flip);
    }
    put(s, (uint32_t)((uintptr_t)ret - (uintptr_t)&_start), kind ? 0 : bytes == 4 ? *(const uint32_t *)p : bytes == 8 ? (uint32_t)*(const uint64_t *)p : 0,
        ((uint64_t)(uintptr_t)p & 0xFFFFFFFFFFFFull) | bytes << 48 | kind);
}
#define REC(p, n, k) do { if (__builtin_expect(s_on, 0)) rec((p), (n), (k), __builtin_return_address(0)); } while (0)

extern void resot_nx_set_tp(void);
static void control(void *unused)
{
    static int round;
    (void)unused;
    resot_nx_set_tp();
    for (;;) {
        FILE *f;
        int n = 3, i;
        uint32_t c;
        svcSleepThread(200000000ll);
        f = fopen(RESOT_DIR "/memtrace.txt", "r");
        if (!f) continue;
        if (fscanf(f, "%d", &n) != 1 || n < 1) n = 3;
        fclose(f);
        remove(RESOT_DIR "/memtrace.txt");
        for (i = 0; i < SLOTS; i++) { if (!s_slot[i].buf) s_slot[i].buf = malloc(CAP); s_slot[i].at = 0; }
        s_used = 0;
        s_round++;
        c = g_resot_flip_count;
        while (g_resot_flip_count == c) svcSleepThread(200000ll);
        c = g_resot_flip_count;
        __atomic_store_n(&s_on, 1, __ATOMIC_SEQ_CST);
        while (g_resot_flip_count - c < (uint32_t)n) svcSleepThread(200000ll);
        __atomic_store_n(&s_on, 0, __ATOMIC_SEQ_CST);
        svcSleepThread(100000000ll);
        for (i = 0; i < SLOTS; i++) {
            char name[96];
            if (!s_slot[i].buf || !s_slot[i].at) continue;
            snprintf(name, sizeof name, RESOT_DIR "/logs/memtrace-%d-%d.bin", round, i);
            f = fopen(name, "wb");
            if (f) { fwrite(s_slot[i].buf, 1, s_slot[i].at, f); fclose(f); }
            fprintf(stderr, "[MEMTRACE] %d frames, thread %d: %u KB%s\n", n, i, (unsigned)(s_slot[i].at >> 10), s_slot[i].at + 16 > CAP ? " (full)" : "");
        }
        round++;
    }
}
static Thread s_thread;
static void start(void)
{
    if (__atomic_exchange_n(&s_started, 1, __ATOMIC_SEQ_CST)) return;
    if (R_SUCCEEDED(threadCreate(&s_thread, control, NULL, NULL, 0x10000, 0x3B, -2))) threadStart(&s_thread);
}

void __tsan_init(void) {}
void __tsan_func_entry(void *pc) { (void)pc; if (__builtin_expect(!s_started, 0) && g_resot_flip_count > 10u) start(); }
void __tsan_func_exit(void) {}
#define RW(N) \
    void __tsan_read##N(void *p) { REC(p, N, 0); } \
    void __tsan_write##N(void *p) { REC(p, N, W); }
RW(1) RW(2) RW(4) RW(8) RW(16)
#define URW(N) \
    void __tsan_unaligned_read##N(void *p) { REC(p, N, 0); } \
    void __tsan_unaligned_write##N(void *p) { REC(p, N, W); }
URW(2) URW(4) URW(8) URW(16)
void __tsan_read_range(void *p, size_t n) { REC(p, n > 8191 ? 8191 : n, 0); }
void __tsan_write_range(void *p, size_t n) { REC(p, n > 8191 ? 8191 : n, W); }
void __tsan_vptr_update(void *p, void *v) { (void)v; REC(p, 8, W); }
void __tsan_vptr_read(void *p) { REC(p, 8, 0); }
void resot_mt_prefetch(const void *p) { REC(p, 1, P); __builtin_prefetch(p); }

#define ATOMICS(B, T) \
    T __tsan_atomic##B##_load(const volatile T *a, int o) { (void)o; REC((const void *)a, B / 8, 0); return __atomic_load_n(a, __ATOMIC_SEQ_CST); } \
    void __tsan_atomic##B##_store(volatile T *a, T v, int o) { (void)o; REC((const void *)a, B / 8, W); __atomic_store_n(a, v, __ATOMIC_SEQ_CST); } \
    T __tsan_atomic##B##_exchange(volatile T *a, T v, int o) { (void)o; REC((const void *)a, B / 8, W); return __atomic_exchange_n(a, v, __ATOMIC_SEQ_CST); } \
    T __tsan_atomic##B##_fetch_add(volatile T *a, T v, int o) { (void)o; REC((const void *)a, B / 8, W); return __atomic_fetch_add(a, v, __ATOMIC_SEQ_CST); } \
    T __tsan_atomic##B##_fetch_sub(volatile T *a, T v, int o) { (void)o; REC((const void *)a, B / 8, W); return __atomic_fetch_sub(a, v, __ATOMIC_SEQ_CST); } \
    T __tsan_atomic##B##_fetch_and(volatile T *a, T v, int o) { (void)o; REC((const void *)a, B / 8, W); return __atomic_fetch_and(a, v, __ATOMIC_SEQ_CST); } \
    T __tsan_atomic##B##_fetch_or(volatile T *a, T v, int o) { (void)o; REC((const void *)a, B / 8, W); return __atomic_fetch_or(a, v, __ATOMIC_SEQ_CST); } \
    T __tsan_atomic##B##_fetch_xor(volatile T *a, T v, int o) { (void)o; REC((const void *)a, B / 8, W); return __atomic_fetch_xor(a, v, __ATOMIC_SEQ_CST); } \
    int __tsan_atomic##B##_compare_exchange_strong(volatile T *a, T *c, T v, int o, int fo) \
    { (void)o; (void)fo; REC((const void *)a, B / 8, W); return __atomic_compare_exchange_n(a, c, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); } \
    int __tsan_atomic##B##_compare_exchange_weak(volatile T *a, T *c, T v, int o, int fo) \
    { (void)o; (void)fo; REC((const void *)a, B / 8, W); return __atomic_compare_exchange_n(a, c, v, 1, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); } \
    T __tsan_atomic##B##_compare_exchange_val(volatile T *a, T c, T v, int o, int fo) \
    { (void)o; (void)fo; REC((const void *)a, B / 8, W); __atomic_compare_exchange_n(a, &c, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return c; }
ATOMICS(8, uint8_t) ATOMICS(16, uint16_t) ATOMICS(32, uint32_t) ATOMICS(64, uint64_t)
void __tsan_atomic_thread_fence(int o) { (void)o; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
void __tsan_atomic_signal_fence(int o) { (void)o; __atomic_signal_fence(__ATOMIC_SEQ_CST); }

/* The library's copies and compares, called from anywhere (-Wl,--wrap). */
extern void *__real_memcpy(void *, const void *, size_t);
extern void *__real_memmove(void *, const void *, size_t);
extern void *__real_memset(void *, int, size_t);
extern int __real_memcmp(const void *, const void *, size_t);
#define RANGE(p, n, k) do { size_t r_n = (n), r_o; for (r_o = 0; r_o < r_n; r_o += 4096) rec((const char *)(p) + r_o, r_n - r_o > 4096 ? 4096 : r_n - r_o, (k), ret); } while (0)
void *__wrap_memcpy(void *d, const void *a, size_t n)
{
    if (__builtin_expect(s_on, 0)) { void *ret = __builtin_return_address(0); RANGE(a, n, 0); RANGE(d, n, W); }
    return __real_memcpy(d, a, n);
}
void *__wrap_memmove(void *d, const void *a, size_t n)
{
    if (__builtin_expect(s_on, 0)) { void *ret = __builtin_return_address(0); RANGE(a, n, 0); RANGE(d, n, W); }
    return __real_memmove(d, a, n);
}
void *__wrap_memset(void *d, int c, size_t n)
{
    if (__builtin_expect(s_on, 0)) { void *ret = __builtin_return_address(0); RANGE(d, n, W); }
    return __real_memset(d, c, n);
}
int __wrap_memcmp(const void *a, const void *b, size_t n)
{
    int r = __real_memcmp(a, b, n);
    if (__builtin_expect(s_on, 0)) {
        void *ret = __builtin_return_address(0); size_t m = n;
        if (r) for (m = 0; m < n && ((const char *)a)[m] == ((const char *)b)[m]; m++) ;
        RANGE(a, m + (r != 0), 0); RANGE(b, m + (r != 0), 0);
    }
    return r;
}
