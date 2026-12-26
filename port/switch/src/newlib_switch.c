/* reSOT (Switch): what newlib and libnx lack for the runtime's POSIX layer.
 * pread/pwrite after street2-nx's switch/stubs.cpp: newlib has neither, and
 * the kernel's file layer reads at offsets from several threads, so the seek
 * and the transfer go together under one lock. */
#include <malloc.h>
#include <pthread.h>
#include <string.h>
#include <stdio.h>
#include <sys/types.h>
#include <unistd.h>

static pthread_mutex_t s_io = PTHREAD_MUTEX_INITIALIZER;

/* File I/O into or out of guest memory, through a 1 MB buffer of ordinary
 * heap memory. Guest memory is code memory (memory_switch.c), which the SD
 * card service cannot address: libnx falls back to reading it a small piece
 * at a time (fsdev_read_safe), one service call each, and a large read from
 * prince.bf took minutes. Other buffers go straight through. */
extern int resot_nx_in_reservation(const void *p, size_t n);
#define BOUNCE_BYTES (1u << 20)
static __thread unsigned char *t_bounce;

static unsigned char *bounce(void)
{
    if (!t_bounce) t_bounce = memalign(0x1000, BOUNCE_BYTES);
    return t_bounce;
}

ssize_t resot_nx_read(int fd, void *buf, size_t n)
{
    unsigned char *b;
    size_t done = 0;
    if (!resot_nx_in_reservation(buf, n) || !(b = bounce())) return read(fd, buf, n);
    while (done < n) {
        size_t want = n - done < BOUNCE_BYTES ? n - done : BOUNCE_BYTES;
        ssize_t got = read(fd, b, want);
        if (got < 0) return done ? (ssize_t)done : got;
        memcpy((unsigned char *)buf + done, b, (size_t)got);
        done += (size_t)got;
        if ((size_t)got < want) break;   /* end of file */
    }
    return (ssize_t)done;
}

ssize_t resot_nx_write(int fd, const void *buf, size_t n)
{
    unsigned char *b;
    size_t done = 0;
    if (!resot_nx_in_reservation(buf, n) || !(b = bounce())) return write(fd, buf, n);
    while (done < n) {
        size_t chunk = n - done < BOUNCE_BYTES ? n - done : BOUNCE_BYTES;
        memcpy(b, (const unsigned char *)buf + done, chunk);
        ssize_t put = write(fd, b, chunk);
        if (put < 0) return done ? (ssize_t)done : put;
        done += (size_t)put;
        if ((size_t)put < chunk) break;
    }
    return (ssize_t)done;
}

ssize_t pread(int fd, void *buf, size_t count, off_t offset)
{
    ssize_t n = -1;
    pthread_mutex_lock(&s_io);
    off_t at = lseek(fd, 0, SEEK_CUR);
    if (lseek(fd, offset, SEEK_SET) >= 0) n = resot_nx_read(fd, buf, count);
    if (at >= 0) lseek(fd, at, SEEK_SET);
    pthread_mutex_unlock(&s_io);
    return n;
}

ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset)
{
    ssize_t n = -1;
    pthread_mutex_lock(&s_io);
    off_t at = lseek(fd, 0, SEEK_CUR);
    if (lseek(fd, offset, SEEK_SET) >= 0) n = resot_nx_write(fd, buf, count);
    if (at >= 0) lseek(fd, at, SEEK_SET);
    pthread_mutex_unlock(&s_io);
    return n;
}

/* libnx gives newlib no thread_detach, so pthread_detach fails with ENOSYS
 * (street2-nx's stubs.cpp). The runtime's detached threads live as long as
 * the title; one that ends keeps its stack until the process exits. */
struct __pthread_t;
int __syscall_thread_detach(struct __pthread_t *t) { (void)t; return 0; }

/* ── libc functions newlib on libnx does not provide ─────────── */

#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include <string.h>
#include <sys/statvfs.h>
#include <time.h>
#include <switch.h>
#include <stdlib.h>

/* The two names the runtime asks for: the page (4 KB on Horizon) and the
 * cores an application may run on (0-2; the fourth belongs to the system). */
long sysconf(int name)
{
    switch (name) {
    case _SC_PAGESIZE: return 0x1000;
    case _SC_NPROCESSORS_ONLN:
    case _SC_NPROCESSORS_CONF: return 3;
    default: errno = EINVAL; return -1;
    }
}

int posix_memalign(void **out, size_t alignment, size_t size)
{
    void *p = memalign(alignment < sizeof(void *) ? sizeof(void *) : alignment, size);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}

/* mktime without the time zone: days since 1970 by the civil calendar. */
time_t timegm(struct tm *tm)
{
    long long y = tm->tm_year + 1900LL, m = tm->tm_mon + 1;
    if (m <= 2) { y--; m += 12; }
    long long era = (y >= 0 ? y : y - 399) / 400;
    long long yoe = y - era * 400;
    long long doy = (153 * (m - 3) + 2) / 5 + tm->tm_mday - 1;
    long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long long days = era * 146097 + doe - 719468;
    return (time_t)(days * 86400 + tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec);
}

/* The Xbox's free-space queries are answered from the SD card. */
int fstatvfs(int fd, struct statvfs *buf)
{
    FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
    s64 total = 0, free_bytes = 0;
    (void)fd;
    if (!fs || R_FAILED(fsFsGetTotalSpace(fs, "/", &total)) || R_FAILED(fsFsGetFreeSpace(fs, "/", &free_bytes))) {
        errno = ENOSYS;
        return -1;
    }
    memset(buf, 0, sizeof *buf);
    buf->f_bsize = buf->f_frsize = 0x8000;
    buf->f_blocks = (fsblkcnt_t)(total / 0x8000);
    buf->f_bfree = buf->f_bavail = (fsblkcnt_t)(free_bytes / 0x8000);
    buf->f_namemax = 255;
    return 0;
}

/* Spread threads over the application's cores (0-2), and allow each on all
 * of them, so Horizon can run a waiting thread elsewhere while another spins.
 * Horizon gives threads of one priority no time slices (only priorities 59
 * and 63 round-robin), so two threads sharing a core at the same priority
 * leave one stalled for as long as the other busy-waits. */
/* Every spread thread, for the sampler in main_switch.c. */
Handle g_resot_threads[64];
const char *g_resot_thread_kind[64];
volatile unsigned g_resot_thread_count;

/* 1 when the process owns core 3 and RESOT_GUEST_CORE3=1 or RESOT_CORE3_AB=1. */
volatile int g_resot_core3_on;
int resot_nx_core3_allowed(void)
{
    static int allowed = -1;
    if (allowed < 0) {
        u64 pmask = 0;
        const char *on = getenv("RESOT_GUEST_CORE3"), *ab = getenv("RESOT_CORE3_AB");
        Result r = svcGetInfo(&pmask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
        int owns = R_SUCCEEDED(r) && (pmask & 0x8);
        allowed = owns && ((on && *on == '1') || (ab && *ab == '1'));
        g_resot_core3_on = allowed;
        fprintf(stderr, "[THREAD] process core mask 0x%llX (0x%X): core 3 %s for the guest threads\n",
                (unsigned long long)pmask, r, !owns ? "not ours" : allowed ? "shared" : "left alone");
    }
    return allowed;
}
unsigned resot_nx_core3_mask(void) { return resot_nx_core3_allowed() && g_resot_core3_on ? 0xF : 0x7; }

void resot_nx_thread_spread(const char *who)
{
    static volatile unsigned next;
    unsigned n = __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
    if (n < 64) {
        g_resot_threads[n] = threadGetCurHandle();
        g_resot_thread_kind[n] = who;
        __atomic_store_n(&g_resot_thread_count, n + 1, __ATOMIC_RELEASE);
    }
    /* The title thread owns core 0 and the NV2A executor core 1
     * (resot_nx_thread_boost); everything else -- audio, shader compiles, the
     * display thread, game workers -- prefers core 2 and moves only to an idle
     * core. Spread by creation order, the compiler and audio shared the
     * executor's core and the frame rate dipped whenever they ran. */
    int title = !strcmp(who, "title");
    s32 core = title ? 0 : 2;
    u32 mask = title ? 0x1 : 0x7;
    /* reWW (after StevensND's NFSMW-Renut, renut_nx_ultimate_base port 758): the
     * fourth core, normally the system's, for every thread but the title's: core 2
     * stays preferred, and the kernel moves a waiting thread to core 3 when that
     * core is free. Console run 9's fight: guest threads 1 (70-87%) and 2 (~30%)
     * shared core 2 with the present thread, more than one core's worth.
     * Only when the process owns core 3 (its mask is logged). RESOT_GUEST_CORE3=1
     * on; RESOT_CORE3_AB=1 flips it every 5 s window (sdl_gpu_deko3d.cpp). */
    if (!title && resot_nx_core3_mask() == 0xF) mask = 0xF;
    Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, mask);
    if (n < 24 || R_FAILED(rc))
        fprintf(stderr, "[THREAD] %s thread %u: ideal core %d, mask 0x%X (0x%X)\n", who, n, (int)core, (unsigned)mask, rc);
}

/* Threads that stand in for hardware interrupts (the kernel timer thread:
 * vblank, DPCs, timers; the NV2A ack thread: busy-bit handshakes and the
 * push-buffer executor) one priority above the guest's threads. Horizon never
 * time-slices threads of equal priority, so a guest thread busy-waiting for
 * one of those bits (D3D's present waits for the vblank acknowledge) kept the
 * thread that clears it off its core: 3-4 fps on the console, fine in
 * Ryujinx, whose host OS time-slices. Like a real interrupt, these now
 * preempt the guest the moment they wake. */
void resot_nx_thread_boost(const char *who)
{
    s32 prio = 0x2C;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    Result rc = svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)(prio - 1));
    if (!strcmp(who, "nv2a-ack")) {
        extern uintptr_t g_resot_exec_tp;
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, 0x2);   /* the executor: core 1 alone */
        g_resot_exec_tp = (uintptr_t)__builtin_thread_pointer();   /* reWW: RESOT_WAITWHO */
    }
    fprintf(stderr, "[THREAD] %s: priority 0x%X -> 0x%X (0x%X)\n", who, (unsigned)prio,
            (unsigned)(prio - 1), rc);
}

/* reWW: the NV2A executor's encoder thread (nv2a_hw_native.inc): core 2, at the
 * executor's priority, above the guest's threads there: its pieces are ~0.2 ms and the
 * executor takes over any it has not started. */
void resot_nx_thread_encoder(void)
{
    Result a = svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 0x4), b = svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2B);
    fprintf(stderr, "[THREAD] encoder: core 2, priority 0x2B (0x%X 0x%X)\n", a, b);
}

/* reT2T: work nobody waits for (kernel_file.c, the filler file of a save): core 2, below every thread of the game. */
void resot_nx_thread_behind(void)
{
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 0x4);
    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3B);
}

/* Host files the guest has open, by path, for sharing one descriptor between
 * guest handles. Horizon's file system refuses to open a file again while
 * another open of it can write (the Xbox title holds its raw Partition0.img
 * open and opens it once more: "open FAILED ... errno=5" on the console, the
 * save screen then waiting forever; macOS, under Ryujinx, allows it). On that
 * refusal kernel_file.c shares the open descriptor instead; reads and writes
 * through a shared descriptor go by explicit offset (pread/pwrite), and the
 * descriptor is closed with its last handle. */
#define SHARE_SLOTS 64
static struct { char path[512]; int fd; int refs; } s_share[SHARE_SLOTS];
static pthread_mutex_t s_share_lock = PTHREAD_MUTEX_INITIALIZER;

void resot_nx_file_opened(const char *path, int fd)
{
    pthread_mutex_lock(&s_share_lock);
    for (int i = 0; i < SHARE_SLOTS; i++)
        if (s_share[i].refs == 0) {
            snprintf(s_share[i].path, sizeof s_share[i].path, "%s", path);
            s_share[i].fd = fd;
            s_share[i].refs = 1;
            break;
        }
    pthread_mutex_unlock(&s_share_lock);
}

int resot_nx_file_share(const char *path)
{
    int fd = -1;
    pthread_mutex_lock(&s_share_lock);
    for (int i = 0; i < SHARE_SLOTS; i++)
        if (s_share[i].refs > 0 && !strcmp(s_share[i].path, path)) {
            s_share[i].refs++;
            fd = s_share[i].fd;
            break;
        }
    pthread_mutex_unlock(&s_share_lock);
    return fd;
}

/* 1: other handles still use fd (do not close it); 0: close it. */
int resot_nx_file_release(int fd)
{
    int keep = 0;
    pthread_mutex_lock(&s_share_lock);
    for (int i = 0; i < SHARE_SLOTS; i++)
        if (s_share[i].refs > 0 && s_share[i].fd == fd) {
            keep = --s_share[i].refs > 0;
            break;
        }
    pthread_mutex_unlock(&s_share_lock);
    return keep;
}

int resot_nx_file_shared(int fd)
{
    int shared = 0;
    pthread_mutex_lock(&s_share_lock);
    for (int i = 0; i < SHARE_SLOTS; i++)
        if (s_share[i].refs > 1 && s_share[i].fd == fd) { shared = 1; break; }
    pthread_mutex_unlock(&s_share_lock);
    return shared;
}

/* The lifted code is compiled with -mtp=el0 (CMakeLists.txt): it reads the
 * thread pointer from TPIDR_EL0 in one instruction instead of calling
 * __aarch64_read_tp, which was the title thread's largest single cost in the
 * console profile (4.6%, plus the call around every emulated-register access).
 * libnx keeps the pointer at tpidrro_el0+0x1F8 and leaves TPIDR_EL0 unused;
 * Horizon saves TPIDR_EL0 with each thread. Every thread copies it in before
 * running anything: main() calls this, and every pthread starts through the
 * --wrap'ed pthread_create below. */
void resot_nx_set_tp(void)
{
    uint64_t ro, tp;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(ro));
    tp = *(volatile uint64_t *)(uintptr_t)(ro + 0x1F8);
    __asm__ volatile("msr tpidr_el0, %0" : : "r"(tp) : "memory");
}

struct resot_thread_start { void *(*fn)(void *); void *arg; };
static void *resot_thread_entry(void *p)
{
    struct resot_thread_start s = *(struct resot_thread_start *)p;
    free(p);
    resot_nx_set_tp();
    return s.fn(s.arg);
}
int __real_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg);
int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg)
{
    struct resot_thread_start *s = malloc(sizeof *s);
    int rc;
    if (!s) return 12; /* ENOMEM */
    s->fn = fn; s->arg = arg;
    rc = __real_pthread_create(t, a, resot_thread_entry, s);
    if (rc) free(s);
    return rc;
}

#ifdef RESOT_MEMSTAT
/* Diagnostic build only (cmake -DRESOT_MEMSTAT=ON): bytes compared and copied
 * per call site, for finding which memcmp/memcpy calls the executor's time
 * goes to (the profiler sees only the PC inside memcmp). */
extern int __real_memcmp(const void *, const void *, size_t);
extern void *__real_memcpy(void *, const void *, size_t);
extern void *__real_memmove(void *, const void *, size_t);
#define MS_SLOTS 1024
static struct { uintptr_t ra; uint64_t bytes, calls; } s_ms[3][MS_SLOTS];
static void ms_note(int k, uintptr_t ra, size_t n)
{
    unsigned h = (unsigned)((ra * 0x9E3779B97F4A7C15ull) >> 54);
    for (unsigned i = 0; i < MS_SLOTS; i++) {
        unsigned j = (h + i) & (MS_SLOTS - 1);
        if (s_ms[k][j].ra == ra || !s_ms[k][j].ra) {
            s_ms[k][j].ra = ra; s_ms[k][j].bytes += n; s_ms[k][j].calls++;
            return;
        }
    }
}
int __wrap_memcmp(const void *a, const void *b, size_t n)
{ ms_note(0, (uintptr_t)__builtin_return_address(0), n); return __real_memcmp(a, b, n); }
void *__wrap_memcpy(void *d, const void *s, size_t n)
{ ms_note(1, (uintptr_t)__builtin_return_address(0), n); return __real_memcpy(d, s, n); }
void *__wrap_memmove(void *d, const void *s, size_t n)
{ ms_note(2, (uintptr_t)__builtin_return_address(0), n); return __real_memmove(d, s, n); }
void resot_memstat_report(void)
{
    extern char __start__[];
    static const char *const kind[3] = {"memcmp", "memcpy", "memmove"};
    for (int k = 0; k < 3; k++) {
        uint64_t total = 0;
        for (int i = 0; i < MS_SLOTS; i++) total += s_ms[k][i].bytes;
        fprintf(stderr, "[MEMSTAT] %s: %llu KB since the last report; top callers (offset, KB, calls):",
                kind[k], (unsigned long long)(total >> 10));
        for (int t = 0; t < 12; t++) {
            int best = -1;
            for (int i = 0; i < MS_SLOTS; i++)
                if (s_ms[k][i].bytes && (best < 0 || s_ms[k][i].bytes > s_ms[k][best].bytes)) best = i;
            if (best < 0) break;
            fprintf(stderr, " %lx %llu %llu;", (unsigned long)(s_ms[k][best].ra - (uintptr_t)__start__),
                    (unsigned long long)(s_ms[k][best].bytes >> 10), (unsigned long long)s_ms[k][best].calls);
            s_ms[k][best].bytes = 0;   /* taken: not listed twice */
        }
        fprintf(stderr, "\n");
        for (int i = 0; i < MS_SLOTS; i++) { s_ms[k][i].bytes = 0; s_ms[k][i].calls = 0; }
    }
}
#endif

#ifdef RESOT_LOCKSTAT
/* reWW (diag, -DRESOT_LOCKSTAT=ON): the title thread's blocked lock takes, by lock
 * address and caller, every 10 s ([LOCKSUM]). Resolve callers and static locks
 * with nm/reWW.map (offsets from the load address, as the profiler's). */
extern int resot_is_title_thread(void);
extern void __real_mutexLock(Mutex *m);
extern void __real_rmutexLock(RMutex *m);
#define LOCKSUM_SLOTS 64
extern __thread uint32_t g_xbox_kernel_caller;
static struct { uintptr_t lock, ret; u64 ticks; u32 n, kc; } s_locksum[LOCKSUM_SLOTS];
static void locksum_add(const void *lock, uintptr_t ret, u64 ticks)
{
    extern char __start__[];
    static u64 last, total;
    static int busy;
    unsigned i;
    u64 now = armGetSystemTick();
    uint32_t kc = g_xbox_kernel_caller;
    for (i = 0; i < LOCKSUM_SLOTS; i++)
        if (!s_locksum[i].n || (s_locksum[i].lock == (uintptr_t)lock && s_locksum[i].ret == ret && s_locksum[i].kc == kc)) break;
    if (i < LOCKSUM_SLOTS) { s_locksum[i].lock = (uintptr_t)lock; s_locksum[i].ret = ret; s_locksum[i].ticks += ticks; s_locksum[i].n++; s_locksum[i].kc = kc; }
    total += ticks;
    if (!last) last = now;
    if (now - last < armNsToTicks(10000000000ull) || busy) return;
    busy = 1;
    fprintf(stderr, "[LOCKSUM] over %.1f s: title blocked %.1f ms on locks\n",
            armTicksToNs(now - last) / 1e9, armTicksToNs(total) / 1e6);
    for (int k = 0; k < 10; k++) {
        unsigned b = LOCKSUM_SLOTS;
        for (i = 0; i < LOCKSUM_SLOTS; i++)
            if (s_locksum[i].n && (b == LOCKSUM_SLOTS || s_locksum[i].ticks > s_locksum[b].ticks)) b = i;
        if (b == LOCKSUM_SLOTS) break;
        uintptr_t l = s_locksum[b].lock;
        fprintf(stderr, "[LOCKSUM]   %8.2f ms %6u blocks  lock %#lx caller %#lx guest kernel caller %08X\n",
                armTicksToNs(s_locksum[b].ticks) / 1e6, s_locksum[b].n, (unsigned long)l,
                (unsigned long)s_locksum[b].ret, s_locksum[b].kc);
        s_locksum[b].n = 0;
    }
    memset(s_locksum, 0, sizeof s_locksum);
    total = 0; last = now;
    busy = 0;
}
void __wrap_mutexLock(Mutex *m)
{
    if (!resot_is_title_thread()) { __real_mutexLock(m); return; }
    if (mutexTryLock(m)) return;
    u64 t0 = armGetSystemTick();
    __real_mutexLock(m);
    locksum_add(m, (uintptr_t)__builtin_return_address(0), armGetSystemTick() - t0);
}
void __wrap_rmutexLock(RMutex *m)
{
    if (!resot_is_title_thread()) { __real_rmutexLock(m); return; }
    if (rmutexTryLock(m)) return;
    u64 t0 = armGetSystemTick();
    __real_rmutexLock(m);
    locksum_add(m, (uintptr_t)__builtin_return_address(0), armGetSystemTick() - t0);
}
#endif

/* reWW diag (2026-12-18): what the title thread waits for. Console run 13's heavy
 * scenes: the title waited 8-17% of its time in svcWaitProcessWideKeyAtomic, and the
 * guest-wait sums ([WAITSUM]) cover only ~16 ms of it per 10 s. RESOT_WAITWHO=1 times
 * every condition-variable wait of the title thread and keys it by the first return
 * addresses found on its stack (a scan: the lifted code keeps no frame chain); every
 * 10 s the five longest are logged as offsets from main ([WAITWHO]). */
extern Result __real_condvarWaitTimeout(CondVar *c, Mutex *m, u64 timeout);
extern char __code_start[], __rodata_start[];
extern int main(int, char **);
#define WAITWHO_N 64
#define WAITWHO_RA 8
static struct { uintptr_t ra[WAITWHO_RA]; u64 ticks; u32 n; } s_waitwho_t[2][WAITWHO_N];
uintptr_t g_resot_exec_tp;   /* the NV2A executor ("nv2a-ack"), set in resot_nx_thread_boost */
Result __wrap_condvarWaitTimeout(CondVar *c, Mutex *m, u64 timeout)
{
    static int on;
    static u64 windows[2];
    if (!on) { const char *e = getenv("RESOT_WAITWHO"); on = e && *e == '1' ? 1 : 0; }
    int who = on != 1 ? -1 : resot_is_title_thread() ? 0 :
              g_resot_exec_tp && g_resot_exec_tp == (uintptr_t)__builtin_thread_pointer() ? 1 : -1;
    if (who < 0) return __real_condvarWaitTimeout(c, m, timeout);
    static uintptr_t stack_ends[2];
    __typeof__(s_waitwho_t[0]) *const tab = &s_waitwho_t[who];
#define s_waitwho (*tab)
    uintptr_t ra[WAITWHO_RA] = {0};
    {
        const uintptr_t lo = (uintptr_t)__code_start, hi = (uintptr_t)__rodata_start;
        const uintptr_t *sp = (const uintptr_t *)__builtin_frame_address(0);
        uintptr_t stack_end = stack_ends[who];   /* this thread's stack mapping: the scan stays inside */
        if (!stack_end) {
            MemoryInfo mi; u32 pi;
            stack_end = R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)sp)) ? (uintptr_t)(mi.addr + mi.size) : (uintptr_t)(sp + 64);
            stack_ends[who] = stack_end;
        }
        int words = (int)((stack_end - (uintptr_t)sp) / sizeof *sp);
        if (words > 2048) words = 2048;
        int k = 0;
        for (int i = 0; i < words && k < WAITWHO_RA; i++) {
            uintptr_t v = sp[i];
            if (v < lo + 4 || v >= hi || (v & 3)) continue;
            u32 ins = *(const u32 *)(v - 4);
            if ((ins & 0xFC000000u) != 0x94000000u && (ins & 0xFFFFFC1Fu) != 0xD63F0000u) continue;
            int seen = 0;   /* stale copies of the same few library frames: once each */
            for (int j = 0; j < k; j++) if (ra[j] == v) seen = 1;
            if (!seen) ra[k++] = v;
        }
    }
    u64 t0 = armGetSystemTick();
    Result r = __real_condvarWaitTimeout(c, m, timeout);
    u64 t1 = armGetSystemTick();
    u32 h = 0;
    for (int i = 0; i < WAITWHO_RA; i++) h = h * 31u + (u32)(ra[i] >> 2);
    for (int p = 0; p < WAITWHO_N; p++) {
        int s = (h + p) % WAITWHO_N;
        if (!s_waitwho[s].n || !memcmp(s_waitwho[s].ra, ra, sizeof ra)) {
            memcpy(s_waitwho[s].ra, ra, sizeof ra);
            s_waitwho[s].ticks += t1 - t0; s_waitwho[s].n++;
            break;
        }
    }
    u64 *const window = &windows[who];
    if (!*window) *window = t1;
    if (t1 - *window >= armNsToTicks(10000000000ull)) {
        u64 all = 0;
        for (int s = 0; s < WAITWHO_N; s++) all += s_waitwho[s].ticks;
        fprintf(stderr, "[WAITWHO] %s waited %.0f ms in 10 s (main at %p); longest:\n",
                who ? "executor" : "title", armTicksToNs(all) / 1e6, (void *)main);
        for (int top = 0; top < 5; top++) {
            int best = -1;
            for (int s = 0; s < WAITWHO_N; s++)
                if (s_waitwho[s].n && (best < 0 || s_waitwho[s].ticks > s_waitwho[best].ticks)) best = s;
            if (best < 0) break;
            fprintf(stderr, "[WAITWHO]  %.0f ms, %u waits:", armTicksToNs(s_waitwho[best].ticks) / 1e6, s_waitwho[best].n);
            for (int i = 0; i < WAITWHO_RA; i++)
                if (s_waitwho[best].ra[i]) fprintf(stderr, " main%+ld", (long)(s_waitwho[best].ra[i] - (uintptr_t)main));
            fprintf(stderr, "\n");
            s_waitwho[best].n = 0; s_waitwho[best].ticks = 0;
        }
        memset(s_waitwho, 0, sizeof s_waitwho);
        *window = t1;
    }
    return r;
#undef s_waitwho
}

/* reT2T: minutes the console's own clock is ahead of UTC now (time zone and summer time from the system settings), for the
 * dates the game shows beside its saves. RESOT_UTC_OFFSET=minutes answers something else (the emulator is set to UTC). */
int resot_nx_utc_offset_minutes(void)
{
    const char *e = getenv("RESOT_UTC_OFFSET");
    TimeCalendarTime t;
    TimeCalendarAdditionalInfo info;
    u64 now = 0;
    if (e && *e) return atoi(e);
    if (R_FAILED(timeGetCurrentTime(TimeType_Default, &now)) || R_FAILED(timeToCalendarTimeWithMyRule(now, &t, &info))) return 0;
    return (int)(info.offset / 60);
}
