/* reSOT (Switch): mmap, munmap, mprotect, madvise, memfd_create and
 * sysinfo on libnx, for the runtime's POSIX layer (compat/sys/mman.h).
 *
 * Horizon has no mmap. A PROT_NONE reservation is a range of the address
 * space claimed from libnx's virtual memory manager (virtmem), which the
 * kernel still reports free. Committing pages inside one backs them with heap
 * memory mapped there as code memory (svcCreateCodeMemory, MapOwner, RW), the
 * technique of street2-nx's runtime (sdk/runtime/kernel/memory.cpp). Backing
 * is done 16 MB at a time where possible: each block is a kernel object. A
 * block once backed stays backed; a decommitted page reads as zero when it is
 * committed again.
 *
 * Register traps. The runtime routes the APU and OHCI registers to its device
 * models by making their pages fault (VirtualProtect PAGE_NOACCESS), as on
 * Android. Here a page faults only if nothing is mapped there, so
 * resot_nx_virtual_protect(PROT_NONE) really unmaps those pages: the blocks
 * holding them are split, their other pages mapped again with their contents.
 * The data aborts reach mmio_switch.S, which hands them to the same decoders
 * (platform/mmio_decode.h) and resumes the thread.
 *
 * What Horizon cannot do from a homebrew process:
 *   - a second writable view of the same memory. The first MAP_SHARED view of
 *     a memory file becomes its storage; any further view fails, which the
 *     runtime handles (RAM mirrors are skipped, the tiled aperture is left
 *     unmapped and logged, as street2-nx leaves its write-combined view);
 *   - a write-only trap: PROT_READ leaves pages writable (the AC'97 bus-master
 *     reset is completed by a timer instead, see main_switch.c).
 */
#include <switch.h>

#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sys/mman.h"
#include "sys/sysinfo.h"

#undef close
#undef ftruncate
#include <unistd.h>

#define NX_PAGE     0x1000ull
/* Preferred backing unit: 16 MB. Every block is a kernel code memory object,
 * and Horizon keeps a small fixed pool of those for the whole system (about
 * 64): backing 1 MB at a time ran it out (0xCE01, out of resource) as soon as
 * the game's own allocations began. 16 MB keeps the guest to a few dozen. */
#define NX_GRANULE  0x1000000ull
#define MAX_RESERVATIONS 16
#define MAX_BLOCKS       4096
#define MAX_HEAP_MAPS    256
#define MAX_MEMFD        32
#define MEMFD_BASE       0x7F000000

enum { PG_BACKED = 1, PG_COMMITTED = 2, PG_TRAP = 4 };

typedef struct {
    uintptr_t base;
    size_t size;
    VirtmemReservation *rv;
    uint8_t *page;        /* PG_* per 4 KB page */
} NxReservation;

typedef struct { uintptr_t base; size_t size; Handle h; void *src; } NxBlock;
typedef struct { void *addr; size_t size; } NxHeapMap;
typedef struct { int used; size_t size; uintptr_t view; size_t view_size; } NxMemfd;

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static NxReservation s_res[MAX_RESERVATIONS];
static NxBlock s_blocks[MAX_BLOCKS];
static NxHeapMap s_heap[MAX_HEAP_MAPS];
static NxMemfd s_memfd[MAX_MEMFD];
static unsigned long s_block_count, s_backed_bytes;
/* Trapped ranges, read by the exception handler without the lock. */
#define MAX_TRAPS 16
static volatile uintptr_t s_trap_lo[MAX_TRAPS], s_trap_hi[MAX_TRAPS];

static NxReservation *find_reservation(uintptr_t a, size_t len)
{
    for (int i = 0; i < MAX_RESERVATIONS; i++) {
        NxReservation *r = &s_res[i];
        if (r->size && a >= r->base && len <= r->size && a - r->base <= r->size - len)
            return r;
    }
    return NULL;
}

static uint8_t *page_of(NxReservation *r, uintptr_t p) { return &r->page[(p - r->base) / NX_PAGE]; }

/* reWW (2026-12-16, speed): large pages for the guest's memory. The CPU maps
 * memory through a page table; a 2 MB "block" entry covers what takes 512 small
 * 4 KB entries, and the core's address cache (TLB, ~1000 entries) then covers the
 * whole 64 MB of guest RAM instead of ~4 MB of it. The kernel uses block entries
 * only where the virtual address and the physical memory behind it are both 2 MB
 * aligned. The reservation started at any 4 KB page (console run 12: 0x3789e97000)
 * and the backing came from memalign(4 KB): small pages only, and the lifted code
 * (console run 12: ~70% of its samples on loads and stores of guest memory) missed
 * the TLB on every scattered access. Now the reservation starts on a 32 MB boundary
 * and each block's backing on a 2 MB one. RESOT_MEM_ALIGN=0: as before. */
#define NX_BIG_ALIGN  0x200000ull    /* 2 MB: an L2 block */
#define NX_RES_ALIGN  0x2000000ull   /* 32 MB: room for contiguous blocks */
static int mem_align_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_MEM_ALIGN"); on = !(e && *e == '0'); }
    return on;
}

/* One block of heap memory mapped at [base, base+size). */
static int map_block(NxReservation *r, uintptr_t base, size_t size)
{
    int slot = -1;
    for (int i = 0; i < MAX_BLOCKS; i++)
        if (!s_blocks[i].size) { slot = i; break; }
    if (slot < 0) {
        fprintf(stderr, "[MEM] out of block slots backing %p+0x%zX\n", (void *)base, size);
        return 0;
    }
    size_t al = mem_align_on() && !(base & (NX_BIG_ALIGN - 1)) && size >= NX_BIG_ALIGN ? NX_BIG_ALIGN : NX_PAGE;
    void *src = memalign(al, size);
    if (!src && al != NX_PAGE) src = memalign(al = NX_PAGE, size);
    {
        static unsigned told;
        if (told++ < 8)
            fprintf(stderr, "[MEM] block %p+0x%zX backed from %p (%s)\n", (void *)base, size, src,
                    al == NX_BIG_ALIGN ? "2 MB aligned" : "4 KB pages");
    }
    Handle h = INVALID_HANDLE;
    Result rc = src ? svcCreateCodeMemory(&h, src, size) : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    if (R_SUCCEEDED(rc))
        rc = svcControlCodeMemory(h, CodeMapOperation_MapOwner, (void *)base, size, Perm_Rw);
    if (R_FAILED(rc)) {
        fprintf(stderr, "[MEM] backing %p+0x%zX failed (0x%X; %lu blocks, %lu MB backed)\n",
                (void *)base, size, rc, s_block_count, s_backed_bytes >> 20);
        if (h != INVALID_HANDLE) svcCloseHandle(h);
        free(src);
        return 0;
    }
    memset((void *)base, 0, size);
    s_blocks[slot] = (NxBlock){base, size, h, src};
    for (uintptr_t p = base; p < base + size; p += NX_PAGE) *page_of(r, p) |= PG_BACKED;
    s_block_count++;
    s_backed_bytes += size;
    return 1;
}

static void unmap_block(NxReservation *r, NxBlock *b)
{
    svcControlCodeMemory(b->h, CodeMapOperation_UnmapOwner, (void *)b->base, b->size, Perm_None);
    svcCloseHandle(b->h);
    free(b->src);
    for (uintptr_t p = b->base; p < b->base + b->size; p += NX_PAGE) *page_of(r, p) &= (uint8_t)~PG_BACKED;
    s_block_count--;
    s_backed_bytes -= b->size;
    memset(b, 0, sizeof *b);
}

/* Back the unbacked, untrapped pages of [lo, hi): whole granules around the
 * range where possible, in runs (fewer handles). exact: only the range. */
static int back_range(NxReservation *r, uintptr_t lo, uintptr_t hi, int exact)
{
    uintptr_t g0 = exact ? lo : r->base + ((lo - r->base) & ~(NX_GRANULE - 1));
    uintptr_t g1 = exact ? hi : r->base + ((hi - r->base + NX_GRANULE - 1) & ~(NX_GRANULE - 1));
    if (g1 > r->base + r->size) g1 = r->base + r->size;
    for (uintptr_t p = g0; p < g1;) {
        if (*page_of(r, p) & (PG_BACKED | PG_TRAP)) { p += NX_PAGE; continue; }
        uintptr_t run = p;
        while (run < g1 && !(*page_of(r, run) & (PG_BACKED | PG_TRAP))) run += NX_PAGE;
        if (!map_block(r, p, run - p)) {
            /* A granule-sized run may not fit: fall back to the range alone. */
            if (exact) return 0;
            return back_range(r, lo, hi, 1);
        }
        p = run;
    }
    return 1;
}

static int commit_range(NxReservation *r, uintptr_t a, size_t len, int fresh)
{
    uintptr_t lo = a & ~(uintptr_t)(NX_PAGE - 1);
    uintptr_t hi = (a + len + NX_PAGE - 1) & ~(uintptr_t)(NX_PAGE - 1);
    if (!back_range(r, lo, hi, 0)) return 0;
    for (uintptr_t p = lo; p < hi; p += NX_PAGE) {
        uint8_t *s = page_of(r, p);
        if (*s & PG_TRAP) continue;                        /* stays unmapped */
        if (!(*s & PG_COMMITTED) || fresh) memset((void *)p, 0, NX_PAGE);
        *s |= PG_COMMITTED;
    }
    return 1;
}

static void decommit_range(NxReservation *r, uintptr_t a, size_t len)
{
    uintptr_t lo = a & ~(uintptr_t)(NX_PAGE - 1);
    uintptr_t hi = (a + len + NX_PAGE - 1) & ~(uintptr_t)(NX_PAGE - 1);
    for (uintptr_t p = lo; p < hi; p += NX_PAGE) *page_of(r, p) &= (uint8_t)~PG_COMMITTED;
}

/* Unmap [lo, hi) for real, keeping the other pages of the blocks holding it. */
static int trap_range(NxReservation *r, uintptr_t lo, uintptr_t hi)
{
    for (int i = 0; i < MAX_BLOCKS; i++) {
        NxBlock b = s_blocks[i];
        if (!b.size || b.base >= hi || b.base + b.size <= lo) continue;
        uint8_t *copy = malloc(b.size);
        if (!copy) return 0;
        memcpy(copy, (void *)b.base, b.size);
        unmap_block(r, &s_blocks[i]);
        for (uintptr_t p = lo; p < hi; p += NX_PAGE) *page_of(r, p) |= PG_TRAP;
        int ok = 1;
        if (b.base < lo) ok &= back_range(r, b.base, lo, 1);
        if (b.base + b.size > hi) ok &= back_range(r, hi, b.base + b.size, 1);
        if (b.base < lo) memcpy((void *)b.base, copy, lo - b.base);
        if (b.base + b.size > hi) memcpy((void *)hi, copy + (hi - b.base), b.base + b.size - hi);
        free(copy);
        if (!ok) return 0;
    }
    for (uintptr_t p = lo; p < hi; p += NX_PAGE) *page_of(r, p) |= PG_TRAP;
    for (int i = 0; i < MAX_TRAPS; i++)
        if (!s_trap_hi[i]) { s_trap_lo[i] = lo; s_trap_hi[i] = hi; break; }
    fprintf(stderr, "[MEM] %p+0x%zX unmapped: its accesses fault to the register models\n",
            (void *)lo, (size_t)(hi - lo));
    return 1;
}

static void untrap_range(NxReservation *r, uintptr_t lo, uintptr_t hi)
{
    for (uintptr_t p = lo; p < hi; p += NX_PAGE) *page_of(r, p) &= (uint8_t)~PG_TRAP;
    for (int i = 0; i < MAX_TRAPS; i++)
        if (s_trap_lo[i] == lo && s_trap_hi[i] == hi) { s_trap_hi[i] = 0; s_trap_lo[i] = 0; }
}

/* Is [p, p+n) inside a reservation (guest memory, mapped as code memory)? */
int resot_nx_in_reservation(const void *p, size_t n)
{
    return find_reservation((uintptr_t)p, n ? n : 1) != NULL;
}

int resot_nx_is_trapped(uintptr_t address)
{
    for (int i = 0; i < MAX_TRAPS; i++)
        if (address >= s_trap_lo[i] && address < s_trap_hi[i]) return 1;
    return 0;
}

static void *reserve(size_t len)
{
    len = (len + NX_PAGE - 1) & ~(size_t)(NX_PAGE - 1);
    for (int i = 0; i < MAX_RESERVATIONS; i++) {
        NxReservation *r = &s_res[i];
        if (r->size) continue;
        virtmemLock();
        size_t extra = mem_align_on() ? NX_RES_ALIGN : 0;   /* reWW: see map_block */
        void *at = virtmemFindAslr(len + extra, 0x10000);
        if (at && extra) at = (void *)(((uintptr_t)at + NX_RES_ALIGN - 1) & ~(uintptr_t)(NX_RES_ALIGN - 1));
        VirtmemReservation *rv = at ? virtmemAddReservation(at, len) : NULL;
        virtmemUnlock();
        if (!rv) {
            fprintf(stderr, "[MEM] no %zu MB of address space to reserve\n", len >> 20);
            return MAP_FAILED;
        }
        r->page = calloc(len / NX_PAGE, 1);
        if (!r->page) {
            virtmemLock(); virtmemRemoveReservation(rv); virtmemUnlock();
            return MAP_FAILED;
        }
        r->base = (uintptr_t)at;
        r->size = len;
        r->rv = rv;
        fprintf(stderr, "[MEM] reserved %zu MB of address space at %p\n", len >> 20, at);
        return at;
    }
    return MAP_FAILED;
}

/* reWW: does the guest RAM get large pages? Times reads one cache line per page
 * over 3072 pages (192 KB of lines: cache hits; 12 MB of pages: past a 4 KB TLB's
 * reach) in the guest RAM, then in a test block mapped on purpose with 4 KB pages
 * (not 2 MB aligned) far above it, and unmapped again. Read only: the RAM is fresh
 * zeros at this point. Similar numbers: no large pages. RESOT_MEM_PROBE=0: skipped. */
enum { PROBE_LINES = 4096 };
static double probe_ns(uintptr_t base, uint32_t pages)
{
    /* PROBE_LINES cache lines (256 KB: in the L2 cache, not in the L1) spread over
     * `pages` 4 KB pages, read in a random order, each read waiting for the one
     * before. Few pages: no TLB misses with any page size. Many pages: TLB misses
     * with small pages only. The difference is the cost of small pages. */
    static uint32_t off[PROBE_LINES];
    uint32_t x = 0x12345u, v = 0, per = PROBE_LINES / pages;
    for (uint32_t i = 0; i < PROBE_LINES; i++) {
        uint32_t pg = i % pages, k = i / pages;
        /* (reT2T: the line inside the page from a hash. pg * 7 put 4096 lines on 64 of the L2 cache's 2048 sets, so the many
         * pages always missed the cache, 150 ns with any page size, and the test said nothing.) */
        off[i] = pg * (uint32_t)NX_PAGE + (((pg * 2654435761u >> 26) + k * (64u / per)) % 64u) * 64u;
    }
    for (uint32_t i = PROBE_LINES - 1; i > 0; i--) {
        x = x * 1103515245u + 12345u;
        uint32_t j = (x >> 8) % (i + 1), t = off[i]; off[i] = off[j]; off[j] = t;
    }
    double best = 1e9;
    for (int pass = 0; pass < 6; pass++) {
        uint64_t t0 = armGetSystemTick();
        for (uint32_t i = 0; i < PROBE_LINES; i++)
            v = *(volatile uint32_t *)(base + off[i] + (v >> 31));
        double ns = (double)armTicksToNs(armGetSystemTick() - t0) / PROBE_LINES;
        if (pass && ns < best) best = ns;
    }
    return best;
}

static void probe_large_pages(NxReservation *r, uintptr_t ram, size_t len)
{
    static int done;
    const char *e = getenv("RESOT_MEM_PROBE");
    if (done++ || (e && *e == '0') || len < 0x1000000) return;
    double few = probe_ns(ram, 64), many = probe_ns(ram, 4096), tf = -1, tm = -1;
    uintptr_t t = r->base + 0x60001000ull;         /* far above the RAM, off any 2 MB line */
    const size_t tl = 0x1000000;
    int free_there = t + tl <= r->base + r->size;
    for (uintptr_t p = t; free_there && p < t + tl; p += NX_PAGE) if (*page_of(r, p)) free_there = 0;
    if (free_there && map_block(r, t, tl)) {
        tf = probe_ns(t, 64); tm = probe_ns(t, 4096);
        for (int i = 0; i < MAX_BLOCKS; i++)
            if (s_blocks[i].base == t && s_blocks[i].size == tl) { unmap_block(r, &s_blocks[i]); break; }
    }
    fprintf(stderr, "[MEM] page test (ns/read, 64 pages -> 4096 pages): guest RAM %.1f -> %.1f, misaligned block %.1f -> %.1f\n",
            few, many, tf, tm);
}

static NxMemfd *memfd_of(int fd)
{
    int i = fd - MEMFD_BASE;
    return i >= 0 && i < MAX_MEMFD && s_memfd[i].used ? &s_memfd[i] : NULL;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    void *result = MAP_FAILED;
    if (!len) { errno = EINVAL; return MAP_FAILED; }
    pthread_mutex_lock(&s_lock);
    if (!(flags & MAP_ANONYMOUS)) {
        /* A view of a memory file: the first is its storage, inside a
         * reservation; Horizon gives no second writable view of it. */
        NxMemfd *m = memfd_of(fd);
        NxReservation *r = addr ? find_reservation((uintptr_t)addr, len) : NULL;
        if (!m || !r || off < 0 || (size_t)off + len > m->size) {
            errno = EINVAL;
        } else if (m->view) {
            fprintf(stderr, "[MEM] second view of a %zu MB memory file at %p refused: Horizon"
                    " has no aliased mappings (first view at %p)\n", m->size >> 20, addr, (void *)m->view);
            errno = ENOTSUP;
        } else if (off != 0) {
            errno = ENOTSUP;
        } else if (commit_range(r, (uintptr_t)addr, len, 1)) {
            m->view = (uintptr_t)addr;
            m->view_size = len;
            result = addr;
            probe_large_pages(r, (uintptr_t)addr, len);   /* reWW */
        } else {
            errno = ENOMEM;
        }
    } else if (!addr && prot == PROT_NONE) {
        result = reserve(len);
    } else if (!addr) {
        /* Ordinary anonymous memory: the heap. */
        for (int i = 0; i < MAX_HEAP_MAPS; i++) {
            if (s_heap[i].addr) continue;
            void *p = memalign(NX_PAGE, len);
            if (p) {
                memset(p, 0, len);
                s_heap[i].addr = p;
                s_heap[i].size = len;
                result = p;
            } else {
                errno = ENOMEM;
            }
            break;
        }
    } else {
        NxReservation *r = find_reservation((uintptr_t)addr, len);
        if (!r) {
            /* Only reservations are ours to place pages in. */
            errno = ENOMEM;
        } else if (prot == PROT_NONE) {
            decommit_range(r, (uintptr_t)addr, len);   /* back to reserved */
            result = addr;
        } else if (commit_range(r, (uintptr_t)addr, len, 1)) {
            result = addr;
        } else {
            errno = ENOMEM;
        }
    }
    pthread_mutex_unlock(&s_lock);
    return result;
}

int munmap(void *addr, size_t len)
{
    int rc = -1;
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < MAX_HEAP_MAPS; i++)
        if (s_heap[i].addr == addr) {
            free(addr);
            s_heap[i].addr = NULL;
            rc = 0;
            break;
        }
    if (rc != 0) {
        NxReservation *r = find_reservation((uintptr_t)addr, len);
        if (r) {
            decommit_range(r, (uintptr_t)addr, len);
            for (int i = 0; i < MAX_MEMFD; i++)
                if (s_memfd[i].used && s_memfd[i].view == (uintptr_t)addr) s_memfd[i].view = 0;
            rc = 0;
        } else {
            errno = EINVAL;
        }
    }
    pthread_mutex_unlock(&s_lock);
    return rc;
}

/* mprotect as VirtualFree(MEM_DECOMMIT) and MEM_COMMIT use it: PROT_NONE
 * decommits, anything else commits and keeps what the pages hold. */
int mprotect(void *addr, size_t len, int prot)
{
    int rc = 0;
    pthread_mutex_lock(&s_lock);
    NxReservation *r = find_reservation((uintptr_t)addr, len);
    if (r) {
        if (prot == PROT_NONE) decommit_range(r, (uintptr_t)addr, len);
        else if (!commit_range(r, (uintptr_t)addr, len, 0)) { errno = ENOMEM; rc = -1; }
    } else if (prot == PROT_NONE) {
        errno = ENOTSUP;
        rc = -1;
    }
    pthread_mutex_unlock(&s_lock);
    return rc;
}

/* VirtualProtect: PROT_NONE inside a reservation makes the pages fault
 * (trap_range); PROT_READ cannot be enforced and leaves them writable. */
int resot_nx_virtual_protect(void *addr, size_t len, int prot)
{
    int rc = 0;
    uintptr_t lo = (uintptr_t)addr & ~(uintptr_t)(NX_PAGE - 1);
    uintptr_t hi = ((uintptr_t)addr + len + NX_PAGE - 1) & ~(uintptr_t)(NX_PAGE - 1);
    pthread_mutex_lock(&s_lock);
    NxReservation *r = find_reservation(lo, hi - lo);
    if (!r) {
        rc = prot == PROT_NONE ? -1 : 0;
    } else if (prot == PROT_NONE) {
        rc = trap_range(r, lo, hi) ? 0 : -1;
    } else if (*page_of(r, lo) & PG_TRAP) {
        untrap_range(r, lo, hi);
        rc = commit_range(r, lo, hi - lo, 0) ? 0 : -1;
    }
    pthread_mutex_unlock(&s_lock);
    if (rc) errno = ENOTSUP;
    return rc;
}

int madvise(void *addr, size_t len, int advice)
{
    if (advice == MADV_DONTNEED) {
        pthread_mutex_lock(&s_lock);
        NxReservation *r = find_reservation((uintptr_t)addr, len);
        if (r) decommit_range(r, (uintptr_t)addr, len);
        pthread_mutex_unlock(&s_lock);
    }
    return 0;
}

int memfd_create(const char *name, unsigned int flags)
{
    (void)name; (void)flags;
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < MAX_MEMFD; i++)
        if (!s_memfd[i].used) {
            memset(&s_memfd[i], 0, sizeof s_memfd[i]);
            s_memfd[i].used = 1;
            pthread_mutex_unlock(&s_lock);
            return MEMFD_BASE + i;
        }
    pthread_mutex_unlock(&s_lock);
    errno = EMFILE;
    return -1;
}

int resot_nx_ftruncate(int fd, off_t size)
{
    NxMemfd *m = memfd_of(fd);
    if (!m) return ftruncate(fd, size);
    m->size = (size_t)size;
    return 0;
}

int resot_nx_close(int fd)
{
    NxMemfd *m = memfd_of(fd);
    if (!m) return close(fd);
    m->used = 0;
    return 0;
}

int sysinfo(struct sysinfo *info)
{
    u64 total = 0, used = 0;
    memset(info, 0, sizeof *info);
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    info->totalram = (unsigned long)total;
    info->freeram = (unsigned long)(total > used ? total - used : 0);
    info->mem_unit = 1;
    info->procs = 1;
    return 0;
}

void resot_nx_memory_report(void)
{
    u64 total = 0, used = 0;
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    fprintf(stderr, "[MEM] process %llu/%llu MB used; guest backing %lu MB in %lu blocks\n",
            (unsigned long long)(used >> 20), (unsigned long long)(total >> 20),
            s_backed_bytes >> 20, s_block_count);
}
