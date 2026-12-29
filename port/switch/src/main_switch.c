/**
 * reSOT - Nintendo Switch host entry point (libnx), one recompiled Xbox
 * target per NRO.
 *
 * The counterpart of port/android/src/main_android.c, after street2-nx's
 * switch/main.cpp: the applet's main loop stays on the main thread, and the
 * lifted entry point runs on a thread of its own with a large stack.
 *
 *   sdmc:/switch/reWW/            reWW.nro, resot-options.ini, logs/, saves/,
 *                                  shadercache/
 *   sdmc:/switch/reWW/game/       the user's own disc files: default.xbe,
 *                                  prince.bf, VIDEO/, SOUND/, ... (checked)
 *
 * Start it in title mode (hold R while starting a game, or a forwarder):
 * applet mode leaves too little memory for the guest's 4 GB space and the
 * renderer, and says so.
 */
#include <switch.h>
#include <netinet/in.h>

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "platform/win32_compat.h"
#include "platform/mmio_decode.h"
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "apu.h"
#include "target.h"
#include "host_files.h"
#include "sha256.h"
#include "../../windows/src/options.h"

#ifndef RESOT_REGS_PINNED
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
#endif
#ifndef RESOT_REGS_PINNED
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
#endif
extern ptrdiff_t g_xbox_mem_offset;
extern MCPXAPUState *g_apu_state;

extern void xbe_entry_point(void);
extern int recomp_dispatch_init(void);
extern bool apu_hook_handle_mmio(void *ctx, uintptr_t fault_addr,
                                 uint32_t fault_xbox_va, int is_write);
extern void xbox_OhciInit(void);
extern int  xbox_OhciOwnsAddress(uint32_t xbox_va);
extern int  xbox_OhciHandleMmio(void *ctx, uint32_t xbox_va);
extern int  xbox_Ac97HandleFault(void *ucontext, uintptr_t fault);
extern void xbox_path_init(const char *game_dir, const char *save_dir);
extern void xbox_FramebufferAndroidSetWindow(void *sdl_window);
extern void xbox_FramebufferSetWowProvider(void (*)(char *, size_t));
extern void resot_current_wow(char *, size_t);
extern int  resot_nx_is_trapped(uintptr_t address);
extern void resot_nx_memory_report(void);
extern void *resot_nx_window(int width, int height);
extern void resot_nx_window_resize(int width, int height);
extern void resot_nx_input_start(void);
extern void resot_nx_input_poll(void);

#define APU_TRAP_BASE 0xFE800000u
#define APU_TRAP_END  0xFE880000u
#define RESOT_DIR     "sdmc:/switch/reWW"

static char s_game_dir[512] = RESOT_DIR "/game";
static char s_data_dir[512] = RESOT_DIR;
static volatile int s_game_running;
static volatile int s_foreground = 1;
static pthread_mutex_t s_foreground_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_foreground_changed = PTHREAD_COND_INITIALIZER;

/* ── hooks the shared runtime calls on the arm64 hosts ─────── */

const char *resot_android_data_dir(void) { return s_data_dir; }

/* The renderer parks while another applet (HOME menu, sleep) has the screen. */
void resot_android_wait_foreground(void)
{
    pthread_mutex_lock(&s_foreground_lock);
    while (!s_foreground) pthread_cond_wait(&s_foreground_changed, &s_foreground_lock);
    pthread_mutex_unlock(&s_foreground_lock);
}
unsigned resot_android_resume_generation(void) { return 0; }   /* the NWindow survives */
/* Stock clocks: the console paces the display (vsync); nothing to request. */
void resot_android_set_frame_limit(int fps) { (void)fps; }
int resot_android_effective_frame_limit(int configured) { return configured; }
void resot_android_thread_cores(int game) { (void)game; }
void resot_android_gpu_turbo(int shown) { (void)shown; }
void resot_android_gpu_turbo_option(int enabled) { (void)enabled; }

static void set_foreground(int active)
{
    pthread_mutex_lock(&s_foreground_lock);
    s_foreground = active;
    pthread_cond_broadcast(&s_foreground_changed);
    pthread_mutex_unlock(&s_foreground_lock);
    fprintf(stderr, "[POWER] renderer %s\n", active ? "resumed" : "parked (another applet has the screen)");
    if (!active) { extern void resot_pgo_dump(const char *); resot_pgo_dump("focus lost"); }
}

/* ── logs ──────────────────────────────────────────────────── */

FILE *resot_log;

static void redirect_log(FILE *stream, const char *name)
{
    char path[700], archive[800], dir[600];
    snprintf(dir, sizeof dir, "%s/logs", s_data_dir);
    mkdir(dir, 0755);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    if (access(path, F_OK) == 0) {
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        snprintf(archive, sizeof archive, "%s/history", dir);
        mkdir(archive, 0755);
        snprintf(archive, sizeof archive, "%s/history/%04d%02d%02d-%02d%02d%02d-%s", dir,
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, name);
        rename(path, archive);
    }
    freopen(path, "w", stream);
}

/* RE-SoT (stutter fix, 2026-12-03): the log never touches the SD card on a
 * game thread. fflush(stderr) used to write the buffer to the SD card while
 * holding the stream's lock; an SD write can take tens of milliseconds, and
 * the NV2A executor printing its 5-second statistics in that window waited
 * for it, the title waited for the executor, and the game stuttered every few
 * seconds (console run with cuts7: most gameplay spikes right after the stats
 * blocks, the executor sampled inside printf). Now the stream's low-level
 * write only copies into a 2 MB ring in memory (a full ring drops text and
 * says so later, it never waits), and this thread, at low priority on core 2,
 * writes the ring to the file. Process-ending paths call resot_log_sync(). */
#define LOG_RING_BYTES (2u << 20)
static char *s_log_ring;
static size_t s_log_head, s_log_tail, s_log_dropped;   /* byte counters, never wrapped */
static Mutex s_log_ring_lock, s_log_drain_lock;
static int s_log_fd = -1;

static _READ_WRITE_RETURN_TYPE log_ring_write(struct _reent *r, void *cookie, const char *buf,
                                              _READ_WRITE_BUFSIZE_TYPE n)
{
    size_t want = (size_t)n, room, take, at, first;
    (void)r; (void)cookie;
    mutexLock(&s_log_ring_lock);
    room = LOG_RING_BYTES - (s_log_head - s_log_tail);
    take = want <= room ? want : room;
    at = s_log_head % LOG_RING_BYTES;
    first = take < LOG_RING_BYTES - at ? take : LOG_RING_BYTES - at;
    memcpy(s_log_ring + at, buf, first);
    memcpy(s_log_ring, buf + first, take - first);
    s_log_head += take;
    s_log_dropped += want - take;
    mutexUnlock(&s_log_ring_lock);
    return n;
}

static void log_write_all(const char *p, size_t n)
{
    while (n) {
        ssize_t w = write(s_log_fd, p, n);
        if (w <= 0) return;
        p += w; n -= (size_t)w;
    }
}

void resot_log_sync(void)
{
    int held = 0;
    if (!s_log_ring || s_log_fd < 0) return;
    /* A crash path may run while the writer thread is mid-drain (or be that
     * thread): wait a little for it, then write anyway. */
    for (int k = 0; k < 100 && !(held = mutexTryLock(&s_log_drain_lock)); k++) svcSleepThread(2000000ll);
    for (;;) {
        size_t head, tail, dropped, at, chunk;
        mutexLock(&s_log_ring_lock);
        head = s_log_head; tail = s_log_tail; dropped = s_log_dropped; s_log_dropped = 0;
        mutexUnlock(&s_log_ring_lock);
        if (dropped) {
            char note[96];
            int k = snprintf(note, sizeof note, "\n[LOG] %zu bytes of log dropped (ring full)\n", dropped);
            log_write_all(note, (size_t)k);
        }
        if (head == tail) break;
        at = tail % LOG_RING_BYTES;
        chunk = head - tail < LOG_RING_BYTES - at ? head - tail : LOG_RING_BYTES - at;
        log_write_all(s_log_ring + at, chunk);   /* writers only append past head */
        mutexLock(&s_log_ring_lock);
        s_log_tail += chunk;
        mutexUnlock(&s_log_ring_lock);
    }
    if (held) mutexUnlock(&s_log_drain_lock);
}

static void log_async_start(FILE *stream)
{
    mutexInit(&s_log_ring_lock);
    mutexInit(&s_log_drain_lock);
    s_log_ring = (char *)malloc(LOG_RING_BYTES);
    if (!s_log_ring || stream->_file < 0) { free(s_log_ring); s_log_ring = NULL; return; }
    fflush(stream);
    s_log_fd = stream->_file;
    stream->_write = log_ring_write;
}

static void *log_flush_main(void *unused)
{
    (void)unused;
    if (s_log_ring) {
        s32 prio = 0x3B;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, 0x4);
        if (prio < 0x3F) svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)(prio + 1));
    }
    for (unsigned n = 0;; n++) {
        svcSleepThread(250000000ll);
        if (n % 240u == 0) {   /* once a minute: the time of day, to find the moment of a picture or a report in the log */
            time_t now = time(NULL);
            struct tm tm;
            localtime_r(&now, &tm);
            extern uint32_t xbox_ContiguousAllocatedBytes(void);
            fprintf(stderr, "[TIME] %04d-%02d-%02d %02d:%02d:%02d; the game's 64 MB window: at most %u KB used so far\n", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                    tm.tm_hour, tm.tm_min, tm.tm_sec, (unsigned)(xbox_ContiguousAllocatedBytes() >> 10));
        }
        fflush(stderr);   /* into the ring: a memcpy under the stream lock */
        fflush(stdout);
        resot_log_sync();
    }
    return NULL;
}

/* ── MMIO and crashes (from mmio_switch.S) ─────────────────── */

/* The registers that have to fault to be answered (the APU and, with
 * RECOMP_USB, the OHCI controllers), as segv_handler does on Android.
 * Anything else is a crash: it is described, and 0 lets the kernel end the
 * process (Atmosphere writes its crash report). */
static volatile unsigned long s_apu_traps, s_apu_fails;
static volatile uint32_t s_apu_last_va;
static volatile int s_apu_last_write;
extern void resot_nx_apu_report(unsigned long traps, unsigned long fails, uint32_t last_va, int last_write);
extern void resot_nx_apu_watch(void);

/* The tiled aperture (Xbox VA 0xF0000000 + P) is the contiguous window
 * (0x80000000 + P) again. Horizon gives no second view, so it is unmapped;
 * only Direct3D, D3DX and XGraphics fold it in their address arithmetic
 * (port/switch/CMakeLists.txt). An access to it from the rest of the lifted
 * code faults and is performed here at the contiguous window. Counted in
 * the [APU-NX] report line's neighbour, resot_nx_aperture_report. */
static volatile unsigned long s_aperture_faults;
static uint64_t aperture_rd(void *dev, uint32_t off, int size)
{
    const uint8_t *p = (const uint8_t *)g_xbox_mem_offset + 0x80000000u + off;
    (void)dev;
    switch (size) {
    case 1: return *(const volatile uint8_t *)p;
    case 2: { uint16_t v; memcpy(&v, p, 2); return v; }
    case 4: { uint32_t v; memcpy(&v, p, 4); return v; }
    default: { uint64_t v; memcpy(&v, p, 8); return v; }
    }
}
static void aperture_wr(void *dev, uint32_t off, uint64_t val, int size)
{
    uint8_t *p = (uint8_t *)g_xbox_mem_offset + 0x80000000u + off;
    (void)dev;
    switch (size) {
    case 1: *(volatile uint8_t *)p = (uint8_t)val; break;
    case 2: { uint16_t v = (uint16_t)val; memcpy(p, &v, 2); break; }
    case 4: { uint32_t v = (uint32_t)val; memcpy(p, &v, 4); break; }
    default: memcpy(p, &val, 8); break;
    }
}
void resot_nx_aperture_report(void)
{
    static unsigned long last;
    unsigned long n = s_aperture_faults;
    if (n != last) fprintf(stderr, "[MEM] tiled-aperture accesses emulated: %lu (+%lu)\n", n, n - last);
    last = n;
}

int resot_nx_exception(uint32_t desc, ucontext_t *uc)
{
    uintptr_t fault = (uintptr_t)uc->uc_mcontext.fault_address;
    uintptr_t rel = fault - (uintptr_t)g_xbox_mem_offset;
    static volatile int crashed;

    if (g_xbox_mem_offset && rel >= 0xF0000000ull && rel < 0xF4000000ull &&
        mmio_emulate(uc, (uint32_t)(rel - 0xF0000000ull), NULL, aperture_rd, aperture_wr)) {
        unsigned long n = __atomic_add_fetch(&s_aperture_faults, 1, __ATOMIC_RELAXED);
        if (n <= 4) {
            extern char __start__[];
            fprintf(stderr, "[MEM] tiled-aperture access at Xbox VA 0x%08X emulated (PC reWW.elf+0x%llX)\n",
                    (uint32_t)rel, (unsigned long long)(uc->uc_mcontext.pc - 4 - (uintptr_t)__start__));
        }
        return 1;
    }

    if (g_xbox_mem_offset && rel < 0x100000000ull && resot_nx_is_trapped(fault)) {
        uint32_t va = (uint32_t)rel;
        if (va >= APU_TRAP_BASE && va < APU_TRAP_END) {
            /* ESR bit 6 (WnR): the access was a write. */
            s_apu_last_va = va;
            s_apu_last_write = (int)((uc->uc_mcontext.esr >> 6) & 1);
            if (apu_hook_handle_mmio(uc, fault, va, 0)) {
                __atomic_add_fetch(&s_apu_traps, 1, __ATOMIC_RELAXED);
                return 1;
            }
            __atomic_add_fetch(&s_apu_fails, 1, __ATOMIC_RELAXED);
        }
        if (xbox_OhciOwnsAddress(va) && xbox_OhciHandleMmio(uc, va))
            return 1;
        if (xbox_Ac97HandleFault(uc, fault))
            return 1;
    }
    if (__atomic_exchange_n(&crashed, 1, __ATOMIC_SEQ_CST)) return 0;
    fprintf(stderr, "[CRASH] exception 0x%X (esr 0x%08llX) at PC=0x%llX, fault addr=0x%llX\n",
            (unsigned)desc, (unsigned long long)uc->uc_mcontext.esr,
            (unsigned long long)uc->uc_mcontext.pc, (unsigned long long)fault);
    {
        extern char __start__[];   /* the NRO's base: PC offsets match reWW.map */
        fprintf(stderr, "  PC = reWW.elf+0x%llX, LR = reWW.elf+0x%llX\n",
                (unsigned long long)(uc->uc_mcontext.pc - (uintptr_t)__start__),
                (unsigned long long)(uc->uc_mcontext.regs[30] - (uintptr_t)__start__));
    }
    if (g_xbox_mem_offset && rel < 0x100000000ull)
        fprintf(stderr, "  Xbox VA of fault: 0x%08X\n", (uint32_t)rel);
    fprintf(stderr, "  Xbox regs: eax=0x%08X ecx=0x%08X edx=0x%08X esp=0x%08X\n", g_eax, g_ecx, g_edx, g_esp);
    fprintf(stderr, "  Xbox regs: ebx=0x%08X esi=0x%08X edi=0x%08X\n", g_ebx, g_esi, g_edi);
    resot_nx_memory_report();
    /* The shared log only: a worker thread's own stdout was never opened,
     * and flushing it faulted inside this handler (console run 5). */
    if (resot_log) fflush(resot_log);
    resot_log_sync();
    return 0;
}

/* ── the game ──────────────────────────────────────────────── */

static void fail(const char *message)
{
    ErrorApplicationConfig c;
    fprintf(stderr, "[BOOT] %s\n", message);
    fflush(stderr);
    resot_log_sync();
    if (R_SUCCEEDED(errorApplicationCreate(&c, "Warrior Within could not start.", message)))
        errorApplicationShow(&c);
}

static int game_file(const char *name, int directory)
{
    return resot_path_kind(s_game_dir, name, NULL, 0) == (directory ? 2 : 1);
}

static const char *missing_game_file(void)
{
    static const struct { const char *name; int directory; } required[] = {
        {"prince.bf", 0}, {"video", 1}, {"sound", 1}, {"default.xbe", 0}, {"shaders.bin", 0}
    };
    unsigned i, count = strcmp(RESOT_TARGET_ID, "xbox-retail") == 0 ? 5 : 4;
    for (i = 0; i < count; ++i)
        if (!game_file(required[i].name, required[i].directory))
            return required[i].name;
    return NULL;
}

/* The user's default.xbe, checked: every address in the lifted code belongs
 * to exactly this revision. (The EU disc's NTSC substitute that Windows and
 * Android embed is not built in here: the NRO carries no Xbox image.) */
static int load_xbe(void **out_data, size_t *out_size, char *why, size_t why_size)
{
    char path[700], hex[65];
    ResotSha256 sha;
    FILE *f;
    long size;
    void *data;
    if (!resot_path_kind(s_game_dir, "default.xbe", path, sizeof path))
        snprintf(path, sizeof path, "%s/default.xbe", s_game_dir);
    f = fopen(path, "rb");
    if (!f) { snprintf(why, why_size, "Cannot open %s.", path); return 0; }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = size > 0 ? malloc((size_t)size) : NULL;
    if (!data || fread(data, 1, (size_t)size, f) != (size_t)size) {
        fclose(f); free(data);
        snprintf(why, why_size, "Cannot read %s.", path);
        return 0;
    }
    fclose(f);
    resot_sha256_init(&sha);
    resot_sha256_update(&sha, data, (size_t)size);
    resot_sha256_hex(&sha, hex);
    if (strcasecmp(hex, RESOT_XBE_SHA256) != 0) {
        free(data);
        snprintf(why, why_size, "This default.xbe is not the %s build this port supports.\n"
                 "SHA-256 %s, expected %s.", RESOT_TARGET_ID, hex, RESOT_XBE_SHA256);
        return 0;
    }
    *out_data = data;
    *out_size = (size_t)size;
    return 1;
}

/* env.txt's "!KEY" lines: names left unset whatever the defaults say (the
 * runtime tests several of them for presence, not value). */
static char s_unset[16][64];
static int s_unset_count;

static void set_default(const char *name, const char *value)
{
    for (int i = 0; i < s_unset_count; i++)
        if (!strcmp(s_unset[i], name)) return;
    if (!getenv(name)) setenv(name, value, 1);
}

/* The title thread's kernel handle, for the sampler in the applet loop. */
static Handle s_game_thread = INVALID_HANDLE;

/* Where the title thread is, from the kernel: paused for a moment, its PC and
 * LR read, resumed. Mapped with reWW.map / addr2line, it names the function a
 * hang spins in when the guest-level traces cannot (RESOT_SAMPLE_SECS). */
static volatile uintptr_t s_game_tp;   /* the title thread's TLS pointer (game_main) */
/* RE-SoT: for the stutter diagnostics in the kernel layer (kernel_sync.c). */
int resot_is_title_thread(void) { return s_game_tp && s_game_tp == (uintptr_t)__builtin_thread_pointer(); }
static void sample_game_thread(void)
{
    ThreadContext ctx;
    extern char __start__[];
    if (s_game_thread == INVALID_HANDLE) return;
    if (R_FAILED(svcSetThreadActivity(s_game_thread, ThreadActivity_Paused))) return;
    Result rc = svcGetThreadContext3(&ctx, s_game_thread);
    svcSetThreadActivity(s_game_thread, ThreadActivity_Runnable);
    if (R_FAILED(rc)) { fprintf(stderr, "[SAMPLE] context read failed (0x%X)\n", rc); return; }
    {
        MemoryInfo mi; u32 pi;
        if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, ctx.pc.x)))
            fprintf(stderr, "[SAMPLE] PC 0x%llX in a mapping at 0x%llX+0x%llX (type 0x%X perm %u); reWW at %p; SP 0x%llX\n",
                    (unsigned long long)ctx.pc.x, (unsigned long long)mi.addr, (unsigned long long)mi.size,
                    (unsigned)mi.type, (unsigned)mi.perm, (void *)__start__, (unsigned long long)ctx.sp);
    }
    fprintf(stderr, "[SAMPLE] title thread PC=reWW.elf+0x%llX LR=reWW.elf+0x%llX x0=%llX x1=%llX\n",
            (unsigned long long)(ctx.pc.x - (uintptr_t)__start__),
            (unsigned long long)(ctx.lr - (uintptr_t)__start__),
            (unsigned long long)ctx.cpu_gprs[0].x, (unsigned long long)ctx.cpu_gprs[1].x);
    {
        /* The guest's side: its registers are thread-locals, at the same
         * offset from every thread's TLS pointer (the title thread records
         * its own in game_main: Ryujinx's thread context gives another). esp, the kernel call's guest
         * caller and the dwords on top of the guest stack (return addresses
         * among them) say which game function is waiting. */
        extern RECOMP_TLS uint32_t g_xbox_kernel_caller;
        uintptr_t tp = (uintptr_t)__builtin_thread_pointer();
#ifdef RESOT_REGS_PINNED   /* reWW: the guest esp is a host register of the sampled thread */
        uintptr_t off_esp = 0, off_kc = (uintptr_t)&g_xbox_kernel_caller - tp;
        if (s_game_tp && off_kc < 0x100000) {
            uint32_t esp = (uint32_t)ctx.cpu_gprs[RESOT_PIN_ESP_X].x;
#else
        uintptr_t off_esp = (uintptr_t)&g_esp - tp, off_kc = (uintptr_t)&g_xbox_kernel_caller - tp;
        if (s_game_tp && off_esp < 0x100000 && off_kc < 0x100000) {
            uint32_t esp = *(volatile uint32_t *)(s_game_tp + off_esp);
#endif
            (void)off_esp;
            uint32_t kc = *(volatile uint32_t *)(s_game_tp + off_kc);
            char line[256]; int at = 0;
            if (esp >= 0x10000 && esp < 0x08000000u - 64)
                for (int k = 0; k < 12; k++)
                    at += snprintf(line + at, sizeof line - at, " %08X",
                                   *(volatile uint32_t *)((uintptr_t)g_xbox_mem_offset + esp + 4u * k));
            else line[0] = 0;
            fprintf(stderr, "[SAMPLE] guest esp=%08X kernel caller=%08X stack:%s\n", esp, kc, line);
        }
    }
}

/* Where every reWW thread is (newlib_switch.c registers them): offsets
 * from reWW's load address in the emulator (0x8500000 under Ryujinx), for
 * addr2line. A thread inside the kernel shows the PC of its svc. */
extern Handle g_resot_threads[64];
extern const char *g_resot_thread_kind[64];
extern volatile unsigned g_resot_thread_count;
/* CPU load per thread over the last report window: the share of one core each
 * thread used, from the kernel's per-thread tick counts. Under Ryujinx the
 * guest's ARM code runs natively on a much faster CPU, so these shares, not
 * the emulator's frame rate, are what say whether the Switch keeps up. */
static void report_thread_load(void)
{
    static u64 last_ticks[65], last_wall;
    u64 now = armGetSystemTick(), wall = now - last_wall;
    unsigned n = __atomic_load_n(&g_resot_thread_count, __ATOMIC_ACQUIRE);
    char line[700];
    int len = snprintf(line, sizeof line, "[LOAD] core share:");
    for (unsigned i = 0; i <= n && i < 65; i++) {
        Handle h = i < n ? g_resot_threads[i] : s_game_thread;
        const char *who = i < n ? g_resot_thread_kind[i] : "title";
        u64 t = 0;
        if (h == INVALID_HANDLE) continue;
        if (R_FAILED(svcGetInfo(&t, InfoType_ThreadTickCount, h, TickCountInfo_Total)) &&
            R_FAILED(svcGetInfo(&t, InfoType_ThreadTickCountDeprecated, h, TickCountInfo_Total)))
            continue;
        if (last_wall && wall && t >= last_ticks[i] && len < (int)sizeof line - 40) {
            unsigned pct = (unsigned)((t - last_ticks[i]) * 100 / wall);
            if (pct) len += snprintf(line + len, sizeof line - (size_t)len, " %s#%u=%u%%", who, i, pct);
        }
        last_ticks[i] = t;
    }
    if (last_wall) fprintf(stderr, "%s\n", line);
    last_wall = now;
}

/* RESOT_PROFILE=<seconds>: a sampling profiler. Every 2 ms each registered
 * thread is paused for a moment and its PC counted (offsets from reWW's
 * load address; resolve with nm on reWW.elf). At <seconds> after boot and
 * every 20 s after, the counts are written to profile-<n>.txt and reset. */
#define PROF_SLOTS 16384
static struct { u64 pc; u32 count; u8 thread; } s_prof[PROF_SLOTS];
static void prof_hit(u64 pc, unsigned thread)
{
    u64 h = (pc * 0x9E3779B97F4A7C15ull) >> 50;
    for (unsigned k = 0; k < PROF_SLOTS; k++) {
        unsigned i = (unsigned)((h + k) & (PROF_SLOTS - 1));
        if (s_prof[i].count && (s_prof[i].pc != pc || s_prof[i].thread != thread)) continue;
        s_prof[i].pc = pc; s_prof[i].thread = (u8)thread; s_prof[i].count++;
        return;
    }
}
/* RE-SoT (run 35): RESOT_CPU_MHZ=<1224|1428|1581|1785>, off by default: the CPU
 * clock while reWW runs. The title thread is the frame-rate limit in fights and
 * busy rooms (84-95% busy at the stock 1020 MHz, console runs 32-34) and runs
 * nothing but CPU work, so it scales with the clock. Only the clock steps
 * Horizon itself uses (1785 MHz is its CPU boost mode). Re-applied every 5 s
 * (the system may set its own), restored to 1020 MHz at exit. */
static u32 s_cpu_hz;
static Result cpu_set_hz(u32 hz)
{
    Result rc;
    if (hosversionAtLeast(8, 0, 0)) {
        ClkrstSession session;
        rc = clkrstOpenSession(&session, PcvModuleId_CpuBus, 3);
        if (R_SUCCEEDED(rc)) { rc = clkrstSetClockRate(&session, hz); clkrstCloseSession(&session); }
    } else {
        rc = pcvSetClockRate(PcvModule_CpuBus, hz);
    }
    return rc;
}
static u32 cpu_get_hz(void)
{
    u32 hz = 0;
    if (hosversionAtLeast(8, 0, 0)) {
        ClkrstSession session;
        if (R_SUCCEEDED(clkrstOpenSession(&session, PcvModuleId_CpuBus, 3))) {
            if (R_FAILED(clkrstGetClockRate(&session, &hz))) hz = 0;
            clkrstCloseSession(&session);
        }
    } else if (R_FAILED(pcvGetClockRate(PcvModule_CpuBus, &hz))) hz = 0;
    return hz;
}
static void cpu_restore(void)
{
    if (s_cpu_hz) cpu_set_hz(1020000000u);
}
static void *cpu_clock_main(void *arg)
{
    (void)arg;
    for (;;) {
        svcSleepThread(5000000000ll);
        u32 now = cpu_get_hz();
        if (now && now != s_cpu_hz) {
            Result rc = cpu_set_hz(s_cpu_hz);
            fprintf(stderr, "[CPU] clock was %u MHz, set to %u MHz again (rc 0x%X)\n", now / 1000000u,
                    s_cpu_hz / 1000000u, rc);
        }
    }
    return NULL;
}
/* RE-SoT (run 39): what the system gives reWW, read only (nothing is set):
 * CPU, GPU and memory clocks, at start and again 20 s in, in gameplay. */
static u32 clock_read(PcvModuleId id, PcvModule old_id)
{
    u32 hz = 0;
    if (hosversionAtLeast(8, 0, 0)) {
        ClkrstSession session;
        if (R_SUCCEEDED(clkrstOpenSession(&session, id, 3))) {
            if (R_FAILED(clkrstGetClockRate(&session, &hz))) hz = 0;
            clkrstCloseSession(&session);
        }
    } else if (R_FAILED(pcvGetClockRate(old_id, &hz))) hz = 0;
    return hz;
}
static void clocks_report(const char *when)
{
    fprintf(stderr, "[CLOCKS] %s: CPU %u MHz, GPU %.1f MHz, memory %.1f MHz\n", when,
            clock_read(PcvModuleId_CpuBus, PcvModule_CpuBus) / 1000000u,
            clock_read(PcvModuleId_GPU, PcvModule_GPU) / 1e6,
            clock_read(PcvModuleId_EMC, PcvModule_EMC) / 1e6);
}
static void *clocks_later(void *arg)
{
    (void)arg;
    svcSleepThread(20000000000ll);
    clocks_report("20 s in");
    return NULL;
}
/* RE-SoT (run 40, user request): GPU 460.8 MHz and memory 1600 MHz, the
 * fastest handheld profile Horizon offers games (performance configuration
 * 0x92220007: CPU 1020 / GPU 460.8 / EMC 1600), not an overclock. Console run
 * 38 was GPU-bound in alleys and explosions (~24 ms of GPU work a frame) at
 * the clock the system gave a homebrew app. Only ever raised (docked, the
 * system's own clock is higher and stays); re-applied every 5 s, as the
 * system may set its own; the start-up clocks restored at exit.
 * RESOT_GPU_MHZ=<0|307|384|460> (0 = leave the system's), default 460;
 * RESOT_MEM_MHZ=<0|1331|1600>, default 1600. */
static u32 s_gpu_hz, s_mem_hz, s_gpu_hz0, s_mem_hz0;
static Result clock_set(PcvModuleId id, PcvModule old_id, u32 hz)
{
    Result rc;
    if (hosversionAtLeast(8, 0, 0)) {
        ClkrstSession session;
        rc = clkrstOpenSession(&session, id, 3);
        if (R_SUCCEEDED(rc)) { rc = clkrstSetClockRate(&session, hz); clkrstCloseSession(&session); }
    } else {
        rc = pcvSetClockRate(old_id, hz);
    }
    return rc;
}
static void gpu_mem_raise(int log)
{
    u32 now;
    Result rc;
    if (s_gpu_hz && (now = clock_read(PcvModuleId_GPU, PcvModule_GPU)) && now < s_gpu_hz) {
        rc = clock_set(PcvModuleId_GPU, PcvModule_GPU, s_gpu_hz);
        if (log) fprintf(stderr, "[CLOCKS] GPU %.1f -> %.1f MHz (rc 0x%X)\n", now / 1e6, s_gpu_hz / 1e6, rc);
    }
    if (s_mem_hz && (now = clock_read(PcvModuleId_EMC, PcvModule_EMC)) && now < s_mem_hz) {
        rc = clock_set(PcvModuleId_EMC, PcvModule_EMC, s_mem_hz);
        if (log) fprintf(stderr, "[CLOCKS] memory %.1f -> %.1f MHz (rc 0x%X)\n", now / 1e6, s_mem_hz / 1e6, rc);
    }
}
static void gpu_mem_restore(void)
{
    if (s_gpu_hz && s_gpu_hz0 && s_gpu_hz0 < s_gpu_hz) clock_set(PcvModuleId_GPU, PcvModule_GPU, s_gpu_hz0);
    if (s_mem_hz && s_mem_hz0 && s_mem_hz0 < s_mem_hz) clock_set(PcvModuleId_EMC, PcvModule_EMC, s_mem_hz0);
}
volatile unsigned g_resot_cpu_mhz; /* RE-SoT: shown beside the FPS counter */
static void *gpu_mem_keeper(void *arg)
{
    unsigned told = 0;
    (void)arg;
    for (;;) {
        g_resot_cpu_mhz = clock_read(PcvModuleId_CpuBus, PcvModule_CpuBus) / 1000000u;
        svcSleepThread(5000000000ll);
        gpu_mem_raise(told < 20);
        told++;
    }
    return NULL;
}
static void gpu_mem_start(void)
{
    const char *e = getenv("RESOT_GPU_MHZ");
    unsigned g = e ? (unsigned)atoi(e) : 460, m;
    s_gpu_hz = g == 307 ? 307200000u : g == 384 ? 384000000u : g == 460 ? 460800000u : 0;
    if (g && !s_gpu_hz) fprintf(stderr, "[CLOCKS] RESOT_GPU_MHZ=%s ignored: 0, 307, 384 or 460\n", e);
    e = getenv("RESOT_MEM_MHZ");
    m = e ? (unsigned)atoi(e) : 1600;
    s_mem_hz = m == 1331 ? 1331200000u : m == 1600 ? 1600000000u : 0;
    if (m && !s_mem_hz) fprintf(stderr, "[CLOCKS] RESOT_MEM_MHZ=%s ignored: 0, 1331 or 1600\n", e);
    if (!s_gpu_hz && !s_mem_hz) return;
    s_gpu_hz0 = clock_read(PcvModuleId_GPU, PcvModule_GPU);
    s_mem_hz0 = clock_read(PcvModuleId_EMC, PcvModule_EMC);
    gpu_mem_raise(1);
    atexit(gpu_mem_restore);
    clocks_report("after the GPU/memory profile");
    {
        pthread_t t;
        pthread_create(&t, NULL, gpu_mem_keeper, NULL);
        pthread_detach(t);
    }
}
static void cpu_clock_start(void)
{
    const char *e = getenv("RESOT_CPU_MHZ");
    unsigned mhz = e ? (unsigned)atoi(e) : 0;
    Result rc;
    {
        static int once;
        if (!once++ && R_SUCCEEDED(hosversionAtLeast(8, 0, 0) ? clkrstInitialize() : pcvInitialize())) {
            pthread_t t;
            clocks_report("start");
            gpu_mem_start();
            pthread_create(&t, NULL, clocks_later, NULL);
            pthread_detach(t);
        }
    }
    if (!mhz || mhz == 1020) return;
    if (mhz != 1224 && mhz != 1428 && mhz != 1581 && mhz != 1785) {
        fprintf(stderr, "[CPU] RESOT_CPU_MHZ=%s ignored: 1224, 1428, 1581 or 1785\n", e);
        return;
    }
    rc = hosversionAtLeast(8, 0, 0) ? clkrstInitialize() : pcvInitialize();
    if (R_FAILED(rc)) { fprintf(stderr, "[CPU] clock service unavailable (rc 0x%X): stock clock\n", rc); return; }
    rc = cpu_set_hz(mhz * 1000000u);
    if (R_FAILED(rc)) { fprintf(stderr, "[CPU] could not set %u MHz (rc 0x%X): stock clock\n", mhz, rc); return; }
    s_cpu_hz = mhz * 1000000u;
    atexit(cpu_restore);
    fprintf(stderr, "[CPU] clock %u MHz (now reads %u MHz)\n", mhz, cpu_get_hz() / 1000000u);
    {
        pthread_t t;
        pthread_create(&t, NULL, cpu_clock_main, NULL);
    }
}

int main(int argc, char **argv);
static void *profiler_main(void *arg)
{
    extern char __start__[];
    unsigned first = (unsigned)(uintptr_t)arg, dumps = 0;
    u64 start = armGetSystemTick(), next = start + armNsToTicks((u64)first * 1000000000ull);
    u64 samples = 0;
    const char *all = getenv("RESOT_PROFILE_ALL");
    int prof_all = all && *all == '1';
    for (;;) {
        svcSleepThread(4000000ll);
        unsigned n = __atomic_load_n(&g_resot_thread_count, __ATOMIC_ACQUIRE);
        /* Run 31: only the title (0) and executor (1) threads unless
         * RESOT_PROFILE_ALL=1 -- pausing all ~20 threads each tick cost frame
         * rate. Each sample also counts its return address under thread
         * 100 + i, so hot leaf routines (memcpy, helpers) show their callers. */
        unsigned lim = prof_all ? n : (n < 2 ? n : 2);
        for (unsigned i = 0; i < lim; i++) {
            ThreadContext ctx;
            Handle h = g_resot_threads[i];
            if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) continue;
            Result rc = svcGetThreadContext3(&ctx, h);
            svcSetThreadActivity(h, ThreadActivity_Runnable);
            if (R_SUCCEEDED(rc)) {
                prof_hit(ctx.pc.x - (uintptr_t)__start__, i);
                prof_hit(ctx.lr - (uintptr_t)__start__, 100 + i);
                samples++;
            }
        }
        if (armGetSystemTick() >= next) {
            char path[64];
            snprintf(path, sizeof path, "logs/profile-%u.txt", dumps++);
            FILE *f = fopen(path, "w");
            if (f) {
                /* main's address: the load base is it minus main's nm address. */
                fprintf(f, "# main at %p\n", (void *)&main);
                fprintf(f, "# samples %llu; thread kinds:", (unsigned long long)samples);
                for (unsigned i = 0; i < n; i++) fprintf(f, " %u=%s", i, g_resot_thread_kind[i]);
                fprintf(f, "\n");
                for (unsigned i = 0; i < PROF_SLOTS; i++)
                    if (s_prof[i].count)
                        fprintf(f, "%u %llx %u\n", s_prof[i].thread, (unsigned long long)s_prof[i].pc, s_prof[i].count);
                fclose(f);
                fprintf(stderr, "[PROFILE] %s written (%llu samples)\n", path, (unsigned long long)samples);
            }
            memset(s_prof, 0, sizeof s_prof);
            samples = 0;
            next = armGetSystemTick() + armNsToTicks(20000000000ull);
        }
    }
    return NULL;
}

/* PC and LR of one registered thread, as offsets in the mapping holding its PC. */
static void sample_one_thread(unsigned i)
{
    ThreadContext ctx;
    MemoryInfo mi; u32 pi;
    if (i >= g_resot_thread_count) return;
    Handle h = g_resot_threads[i];
    if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) return;
    Result rc = svcGetThreadContext3(&ctx, h);
    svcSetThreadActivity(h, ThreadActivity_Runnable);
    if (R_FAILED(rc)) return;
    if (R_FAILED(svcQueryMemory(&mi, &pi, ctx.pc.x))) mi.addr = 0;
    fprintf(stderr, "[SAMPLE] thread %u (%s): text+0x%llX lr text+0x%llX\n", i, g_resot_thread_kind[i],
            (unsigned long long)(ctx.pc.x - mi.addr), (unsigned long long)(ctx.lr - mi.addr));
}
static void sample_all_threads(void)
{
    unsigned n = __atomic_load_n(&g_resot_thread_count, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < n; i++) {
        ThreadContext ctx;
        Handle h = g_resot_threads[i];
        if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) continue;
        Result rc = svcGetThreadContext3(&ctx, h);
        svcSetThreadActivity(h, ThreadActivity_Runnable);
        if (R_FAILED(rc)) continue;
        {
            /* The code addresses on its stack: reWW's own text, as offsets
             * from the mapping that holds the PC's caller (LR). */
            MemoryInfo mi; u32 pi;
            char line[600];
            int len = snprintf(line, sizeof line, "[SAMPLE] thread %u (%s): PC 0x%llX LR 0x%llX stack:",
                               i, g_resot_thread_kind[i], (unsigned long long)ctx.pc.x,
                               (unsigned long long)ctx.lr);
            /* reT2T: a thread inside a system call shows no LR in Ryujinx: our own text then */
            if ((R_SUCCEEDED(svcQueryMemory(&mi, &pi, ctx.lr)) && mi.perm == Perm_Rx) ||
                (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&sample_one_thread)) && mi.perm == Perm_Rx)) {
                const u64 *sp = (const u64 *)(uintptr_t)ctx.sp;
                int shown = 0;
                for (int k = 0; k < 512 && shown < 14; k++) {
                    MemoryInfo si;
                    if ((k == 0 || !((uintptr_t)(sp + k) & 0xFFFu)) && (R_FAILED(svcQueryMemory(&si, &pi, (u64)(uintptr_t)(sp + k))) ||
                                        !(si.perm & Perm_R))) break;
                    u64 v = sp[k];
                    if (v >= mi.addr && v < mi.addr + mi.size) {
                        len += snprintf(line + len, sizeof line - (size_t)len, " %llX",
                                        (unsigned long long)(v - mi.addr));
                        shown++;
                    }
                }
            }
            fprintf(stderr, "%s\n", line);
        }
    }
}

#ifdef RESOT_REGS_PINNED   /* reWW: saves x19..x26, sets the memory base (switch_prelude.h) */
extern void * game_main(void *);
RESOT_GUEST_THREAD(game_main, game_main_body);
static __attribute__((used)) void *game_main_body(void *unused)
#else
static void *game_main(void *unused)
#endif
{
    void *xbe_data = NULL;
    size_t xbe_size = 0;
    char why[512], save_dir[700];
    const char *missing;
    (void)unused;
    s_game_thread = threadGetCurHandle();
    {
        extern void resot_nx_thread_spread(const char *who);
        resot_nx_thread_spread("title");
    }

    if ((missing = missing_game_file()) != NULL) {
        snprintf(why, sizeof why, "The folder %s does not contain the %s game files.\n\nMissing: %s",
                 s_game_dir, RESOT_TARGET_ID, missing);
        fail(why);
        s_game_running = 0;
        return NULL;
    }
    if (!load_xbe(&xbe_data, &xbe_size, why, sizeof why)) {
        fail(why);
        s_game_running = 0;
        return NULL;
    }

    printf("=== " RESOT_TARGET_NAME " - static recompilation (Switch) ===\n");
    fprintf(stderr, "[SESSION] target=%s ext-vma=%s xbe=%s\n", RESOT_TARGET_ID,
            getenv("RECOMP_EXT_VMA") ? getenv("RECOMP_EXT_VMA") : "0", RESOT_XBE_SHA256);
    fprintf(stderr, "[BOOT] game folder: %s\n", s_game_dir);

    if (!xbox_MemoryLayoutInit(xbe_data, xbe_size)) {
        fail("Failed to initialize the Xbox memory layout: the 4 GB guest address range "
             "could not be reserved or backed.");
        free(xbe_data);
        s_game_running = 0;
        return NULL;
    }
    s_game_tp = (uintptr_t)__builtin_thread_pointer();
#ifdef RESOT_CALLTREE
    { extern void resot_ct_title(void); resot_ct_title(); }
#endif
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    { extern uintptr_t g_xbox_mem_base_ro; g_xbox_mem_base_ro = (uintptr_t)g_xbox_mem_offset;
#ifdef RESOT_REGS_PINNED
      g_pin_membase = g_xbox_mem_base_ro;   /* reWW: this thread's copy (x26) */
#endif
    }
    printf("Xbox memory mapped. Offset: 0x%llX\n", (unsigned long long)g_xbox_mem_offset);
    if (getenv("RESOT_APERTURE_SELFTEST")) {
        /* Exercise the tiled-aperture emulation (resot_nx_exception): words,
         * bytes, a pair and a Q register through 0xF0000000 against the same
         * bytes at 0x80000000. A broken handler ends the process here. */
        volatile uint8_t *w = (volatile uint8_t *)g_xbox_mem_offset + 0x80100000u;
        volatile uint8_t *a = (volatile uint8_t *)g_xbox_mem_offset + 0xF0100000u;
        int ok = 1;
        *(volatile uint32_t *)w = 0x12345678u;
        ok &= *(volatile uint32_t *)a == 0x12345678u;
        *(volatile uint32_t *)(a + 4) = 0xCAFEF00Du;
        ok &= *(volatile uint32_t *)(w + 4) == 0xCAFEF00Du;
        a[9] = 0x5A; ok &= w[9] == 0x5A;
        {
            uint64_t lo, hi;
            __asm__ volatile("ldp %0, %1, [%2]" : "=r"(lo), "=r"(hi) : "r"(a) : "memory");
            ok &= (uint32_t)lo == 0x12345678u && (uint32_t)(lo >> 32) == 0xCAFEF00Du;
            (void)hi;
        }
        {
            uint64_t q[2];
            __asm__ volatile("ldr q0, [%1]\n str q0, [%0]" :: "r"(q), "r"(a) : "v0", "memory");
            ok &= (uint32_t)q[0] == 0x12345678u;
        }
        memset((void *)w, 0, 16);
        fprintf(stderr, "[MEM] tiled-aperture self-test %s\n", ok ? "passed" : "FAILED");
    }
    resot_nx_memory_report();

    if (getenv("RECOMP_AC97_READY")) {
        g_apu_state = mcpx_apu_init_standalone((uint8_t *)xbox_GetMemoryBase());
        fprintf(stderr, "[BOOT] emulated APU %s\n", g_apu_state ? "up" : "FAILED to initialise");
    }
    xbox_kernel_init();
    snprintf(save_dir, sizeof save_dir, "%s/saves/%s", s_data_dir, RESOT_TARGET_ID);
    xbox_path_init(s_game_dir, save_dir);
    {
        extern void resot_nx_repair_profiles(const char *game_dir, const char *save_dir);
        resot_nx_repair_profiles(s_game_dir, save_dir);   /* reWW: profiles spoilt by version 2.1 and older (saverepair_switch.c) */
    }
    xbox_kernel_bridge_init();
#ifdef RESOT_D3D_DEVICE_GLOBAL
    xbox_Nv2aMirrorFence(RESOT_D3D_DEVICE_GLOBAL, RESOT_D3D_FENCE_ISSUED, RESOT_D3D_FENCE_GPU_PTR);
#endif
#ifdef RESOT_D3D_NOTIFY_EVENT
    xbox_Nv2aNotifyEvent(RESOT_D3D_DEVICE_GLOBAL, RESOT_D3D_NOTIFY_EVENT, RESOT_D3D_FENCE_STATUS_SHIFT);
#endif
#ifdef RESOT_DSOUND_CODE_BEGIN
    xbox_SetApuPhysicalCallers(RESOT_DSOUND_CODE_BEGIN, RESOT_DSOUND_CODE_END);
#endif
    xbox_OhciInit();
    g_esp = XBOX_STACK_TOP;
    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable; indirect calls will use the binary search\n");
    xbox_WatchdogStart();

    printf("\nStarting game...\n");
    fflush(stdout);
    xbe_entry_point();
    printf("\nGame returned.\n");
    fflush(stdout);
    s_game_running = 0;
    return NULL;
}

/* Every way out: the audio service stopped and the GPU given its work back
 * first, so ending reWW never leaves a service mid-transfer (a hard _exit
 * in the middle of live GPU and audio work froze the console). */
extern void xa2_shutdown(void);
extern void resot_nx_gpu_quiesce(void);
static void quit(int code)
{
    fprintf(stderr, "[EXIT] closing cleanly (code %d)\n", code);
    { extern void resot_filler_wait(void); resot_filler_wait(); }
    xa2_shutdown();
    resot_nx_gpu_quiesce();
    fflush(stderr);
    fflush(stdout);
    resot_log_sync();
    _exit(code);
}

/* ── the screen ────────────────────────────────────────────── */

static void screen_size(int *w, int *h)
{
    if (appletGetOperationMode() == AppletOperationMode_Console) { *w = 1920; *h = 1080; }
    else { *w = 1280; *h = 720; }
}

/* ── main ──────────────────────────────────────────────────── */

int main(int argc, char **argv)
{
    extern void resot_nx_set_tp(void);
    resot_nx_set_tp();   /* before any -mtp=el0 code runs on this thread */
    pthread_t thread, flush;
    pthread_attr_t attr;
    int width, height;
    (void)argv;

    mkdir(RESOT_DIR, 0755);
    mkdir(RESOT_DIR "/saves", 0755);
    mkdir(RESOT_DIR "/shadercache", 0755);
    chdir(s_data_dir);
    /* Launched from the Mac with nxlink (port/switch/test.sh, Y in the
     * Homebrew Menu): the log streams back over Wi-Fi and test.sh saves it
     * there, so a test needs no SD card swap. Otherwise the log files. */
    if (__nxlink_host.s_addr != 0 && R_SUCCEEDED(socketInitializeDefault()) && nxlinkStdio() >= 0) {
        fprintf(stderr, "[BOOT] log streaming to the Mac over nxlink\n");
    } else {
        redirect_log(_REENT->_stderr, RESOT_TARGET_ID "-err.txt");
        redirect_log(stdout, RESOT_TARGET_ID "-out.txt");
        resot_log = _REENT->_stderr;   /* every thread's stderr from now on */
    }
    /* Buffered: unbuffered, every log line (thousands of [READ]/[KERNEL]
     * lines while loading) was its own write to the SD card, on the thread
     * that logged it. log_flush_main writes the buffer out every 250 ms, and
     * the crash paths (GpuStalled, the abort wrapper, the exception handler)
     * flush before the process ends, so at most a quarter second is lost to
     * a hard freeze. */
    setvbuf(stdout, NULL, _IOFBF, 16384);
    setvbuf(stderr, NULL, _IOFBF, 65536);
    if (resot_log) log_async_start(resot_log);
    pthread_create(&flush, NULL, log_flush_main, NULL);

    {
        AppletType type = appletGetAppletType();
        u64 total = 0;
        svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        fprintf(stderr, "[BOOT] reWW for Switch, %s; applet type %d, %llu MB of memory\n",
                RESOT_TARGET_ID, (int)type, (unsigned long long)(total >> 20));
        {
            /* RE-SoT: the title ID a clock tool (sys-clk) matches app profiles on:
             * in title mode it is the game reWW was started through. */
            u64 pid = 0;
            svcGetInfo(&pid, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
            fprintf(stderr, "[BOOT] running as program ID %016llX (clock profiles must use this ID)\n",
                    (unsigned long long)pid);
            /* reWW: how it was started (a forwarder brings its own address space and heap). */
            u64 aslr = 0, heap = 0, sysres = 0, cores = 0;
            svcGetInfo(&aslr, InfoType_AslrRegionSize, CUR_PROCESS_HANDLE, 0);
            svcGetInfo(&heap, InfoType_HeapRegionSize, CUR_PROCESS_HANDLE, 0);
            svcGetInfo(&sysres, InfoType_SystemResourceSizeTotal, CUR_PROCESS_HANDLE, 0);
            svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
            fprintf(stderr, "[BOOT] address space %llu MB, heap region %llu MB, system resource %llu MB, cores 0x%llX, %d arguments\n",
                    (unsigned long long)(aslr >> 20), (unsigned long long)(heap >> 20), (unsigned long long)(sysres >> 20),
                    (unsigned long long)cores, argc);
        }
        if (type != AppletType_Application && type != AppletType_SystemApplication) {
            fail("Warrior Within needs title mode: hold R while starting a game and pick Warrior Within in the "
                 "Homebrew Menu (or use a forwarder). Applet mode does not have enough memory.");
            return 1;
        }
    }

    { extern const char *resot_code_blocks_status(void); fprintf(stderr, "%s\n", resot_code_blocks_status()); }

    /* sdmc:/switch/reWW/env.txt: KEY=VALUE lines set before the defaults,
     * so experiments (a renderer off, audio off, a trace on) need no rebuild:
     * the file is edited on the SD card. '#' starts a comment. */
    {
        FILE *env = fopen(RESOT_DIR "/env.txt", "r");
        char line[256];
        while (env && fgets(line, sizeof line, env)) {
            char *eq = strchr(line, '='), *end = line + strlen(line);
            while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) *--end = 0;
            if (line[0] == '!' && line[1] && s_unset_count < 16) {
                snprintf(s_unset[s_unset_count++], sizeof s_unset[0], "%s", line + 1);
                unsetenv(line + 1);
                fprintf(stderr, "[BOOT] env.txt: %s left unset\n", line + 1);
                continue;
            }
            if (line[0] == '#' || !eq) continue;
            *eq = 0;
            setenv(line, eq + 1, 1);
            fprintf(stderr, "[BOOT] env.txt: %s=%s\n", line, eq + 1);
        }
        if (env) fclose(env);
    }

    {   /* Holding the Capture button saves the last 30 seconds as a video. Started through most games that works by itself (the first console run, 25 Dec 2026: nine
         * videos). RESOT_VIDEO=1 asks for it where the host game leaves it to the program; the system then keeps the videos in 96 MB of our memory. */
        const char *e = getenv("RESOT_VIDEO");
        if (e && *e == '1') {
            Result rc = appletInitializeGamePlayRecording();
            fprintf(stderr, "[BOOT] videos with the Capture button: %s (%X)\n", R_SUCCEEDED(rc) ? "on" : "not available", rc);
        }
    }

    {
        cpu_clock_start(); /* RE-SoT: clock log; GPU 460.8 / memory 1600 (run 40); RESOT_CPU_MHZ off by default */
        const char *p = getenv("RESOT_PROFILE");
        if (p && atoi(p) > 0) {
            pthread_t prof;
            pthread_create(&prof, NULL, profiler_main, (void *)(uintptr_t)atoi(p));
        }
    }

    /* The working defaults of the Android host, with its renderer. */
    set_default("RECOMP_PB_EXEC", "1");
    set_default("RECOMP_FB_WINDOW", "1");
    set_default("RECOMP_VBLANK", "1");
    set_default("RECOMP_HW", "1");
    set_default("RECOMP_AC97_READY", "1");
    set_default("RECOMP_APU_DSP_ACK", "gp+0x810");
    set_default("RECOMP_HEAP_RECLAIM", "1");
    set_default("RESOT_RENDERER", "vulkan");   /* the native encoder; deko3d underneath */
    /* One submission ahead of the executor. At the runtime's direct-path
     * default (32) the title reuses pushbuffer memory the executor has not
     * read yet; the console's slower CPU fell behind, read the overwritten
     * words as commands ("[PB] walk left physical memory"), lost flips
     * (73 issued, 43 executed: every frame then waited 100 ms, 9 fps) and
     * leaked direct-draw slots until the save screen deadlocked. Ryujinx:
     * 13 such losses at 32, none at 1 or 4, 60 fps either way. */
    /* 4 (was 2). Console run 16 at 2, first level: title ~14 ms and executor
     * ~14 ms a frame, but frames took ~24 ms: the title waited ~40% of the
     * time for the executor to come within 2 submissions (~5 a frame). Ryujinx:
     * 0 stream losses at 4, 6 and 8; one freeze at 6 (run 78, level-start
     * movie, cause not found in 6 more runs at 6/8). The stall report
     * (no KickOff for 5 s) logs stacks if it happens. */
    /* 8 (was 4) since run 22: with KickOffs completed one at a time, a
     * limit of 4 was about half a frame (~8 KickOffs a frame) and console run
     * 21 still had the title waiting 24% of the time in KickOff while the
     * executor sat idle 35%. The flip limit still holds the title to two
     * frames ahead. */
    set_default("RESOT_KICK_AHEAD", "8");
#if defined(RESOT_DEFAULT_EXT_VMA) && RESOT_DEFAULT_EXT_VMA
    set_default("RECOMP_EXT_VMA", "1");
#endif
#ifdef RESOT_PROJECTED_UI
    set_default("RECOMP_HW_PROJECTED_UI", "1");
#endif
    set_default("RECOMP_HW_ASPECT", "16:9");
    /* No RECOMP_WATCHDOG_SECS default: it is a fixed timer, not a hang
     * detector. It ends the process after N seconds however well the title
     * runs, and that _exit in the middle of live GPU and audio work froze the
     * whole console twice (2026-11-27). Set it by hand only for a known hang. */

    appletSetFocusHandlingMode(AppletFocusHandlingMode_SuspendHomeSleepNotify);
    screen_size(&width, &height);
    fprintf(stderr, "[VIDEO] Switch screen %dx%d (%s)\n", width, height,
            width == 1920 ? "docked" : "handheld");
    xbox_FramebufferAndroidSetWindow(resot_nx_window(width, height));
    xbox_FramebufferSetWowProvider(resot_current_wow);
    resot_options_init();
    resot_nx_input_start();
    {
        extern void resot_nx_splash(void);
        resot_nx_splash();   /* "Ported by Barely A Gamer", ~5 s; before the renderer takes the window */
        extern void resot_nx_prepare_shaders(const char *game_dir);
        resot_nx_prepare_shaders(s_game_dir);   /* reWW: shaders the SD cache lacks, before the game (prepare_switch.c) */
    }

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);
    s_game_running = 1;
    if (pthread_create(&thread, &attr, game_main, NULL) != 0) {
        fail("Could not start the game thread.");
        return 1;
    }
    pthread_attr_destroy(&attr);

    /* The applet's events: focus, docking, exit. */
    while (appletMainLoop()) {
        int w, h, fg;
        resot_nx_input_poll();
        screen_size(&w, &h);
        if (w != width) {
            width = w; height = h;
            fprintf(stderr, "[VIDEO] now %s: %dx%d\n", w == 1920 ? "docked" : "handheld", w, h);
            resot_nx_window_resize(w, h);
        }
        fg = appletGetFocusState() == AppletFocusState_InFocus;
        if (fg != s_foreground) set_foreground(fg);
        if (!s_game_running) break;
        {
            /* The APU's state every 5 s: whether DirectSound's register
             * accesses reach the model and the model answers. */
            static u64 last;
            u64 now = armGetSystemTick();
            if (now - last >= armNsToTicks(5000000000ull)) {
                last = now;
                resot_nx_apu_report(s_apu_traps, s_apu_fails, s_apu_last_va, s_apu_last_write);
                resot_nx_apu_watch();
                report_thread_load();
                resot_nx_aperture_report();
#ifdef RESOT_MEMSTAT
                { extern void resot_memstat_report(void); resot_memstat_report(); }
#endif
                { extern void resot_mmio_report(void); resot_mmio_report(); }
                { extern void resot_pgo_tick(void); resot_pgo_tick(); }
                {
                    /* The title stopped kicking the GPU for a whole 5 s after
                     * it had been drawing (Ryujinx run 78: hung at the level's
                     * opening cutscene): who waits where, once per stall, at
                     * most three times a session. */
                    extern long xbox_Nv2aKickTotal(void);
                    extern void xbox_Nv2aKickReport(void);
                    extern void nv2a_direct_stall_report(void);
                    static long last_kicks = -1;
                    static int armed = 1, stalls;
                    long kicks = xbox_Nv2aKickTotal();
                    { extern void resot_code_blocks_ok(void); if (kicks > 200) resot_code_blocks_ok(); }   /* the game draws */
                    if (kicks != last_kicks) armed = 1;
                    else if (armed && kicks > 2000 && stalls < 3) {
                        armed = 0; stalls++;
                        fprintf(stderr, "[STALL] no KickOff for 5 s (%ld so far); thread stacks follow\n", kicks);
                        xbox_Nv2aKickReport();
                        nv2a_direct_stall_report();
                        for (int k = 0; k < 4; k++) { sample_game_thread(); svcSleepThread(1000000ll); }
                        sample_all_threads();
                        fflush(stderr);
                    }
                    last_kicks = kicks;
                }
                {
                    static int reports;
                    const char *e = getenv("RESOT_SAMPLE_SECS");
                    if (e && ++reports * 5 >= atoi(e)) {
                        for (int k = 0; k < 4; k++) { sample_game_thread(); svcSleepThread(1000000ll); }
                        sample_all_threads();
                    }
                }
            }
        }
        {
            /* A frame running past 50 ms (the [SPIKE] lines say most were the
             * title's own, console run 18): where the title thread is, up to
             * three samples a spike, 200 in all. PCs resolve with nm on the
             * matching reWW.elf. */
            extern volatile uint64_t g_resot_flip_tick;
            static uint64_t sampled_flip;
            static int per_spike, total;
            uint64_t flip = g_resot_flip_tick, now = armGetSystemTick();
                if (flip != sampled_flip) { sampled_flip = flip; per_spike = 0; }
            /* Samples at 50, 120, 250, 500 and 900 ms into a long frame: the
             * title (with its guest stack) and the executor thread each time,
             * every thread once at 250 ms. Run 21 had used the whole budget on
             * loading screens before the stutters that mattered. 600 in all. */
            {
                static const unsigned at_ms[5] = {50, 120, 250, 500, 900};
                uint64_t ms = flip && now > flip ? armTicksToNs(now - flip) / 1000000ull : 0;   /* a flip on the other core after "now" was read is not a long frame */
                if (flip && per_spike < 5 && ms >= at_ms[per_spike] && total < 600) {
                    per_spike++; total++;
                    fprintf(stderr, "[SPIKE-SAMPLE] frame running %llu ms:\n", (unsigned long long)ms);
                    sample_game_thread();
                    sample_one_thread(1);   /* the NV2A executor (nv2a-ack) */
                    static int all_first = -1;   /* reT2T: RESOT_SPIKE_ALL=1: every thread at the first sample too (loading films) */
                    if (all_first < 0) { const char *e = getenv("RESOT_SPIKE_ALL"); all_first = e && *e == '1'; }
                    if ((per_spike == 3 || (all_first && per_spike == 1)) && total < 400) sample_all_threads();
                }
            }
        }
        {
            /* RESOT_CAPTURE_AT=<s>: the Minus + L capture at that second (tests). */
            static long at = -2;
            static u64 boot;
            if (at == -2) { const char *e = getenv("RESOT_CAPTURE_AT"); at = e ? atol(e) : -1; boot = armGetSystemTick(); }
            if (at >= 0 && armTicksToNs(armGetSystemTick() - boot) >= (u64)at * 1000000000ull) {
                extern volatile int g_resot_dump_request;
                g_resot_dump_request = 1;
                at = -1;
            }
        }
        svcSleepThread(8000000ll);
    }
    { extern void resot_pgo_dump(const char *); resot_pgo_dump("exit"); }
    quit(0);
    return 0;
}
