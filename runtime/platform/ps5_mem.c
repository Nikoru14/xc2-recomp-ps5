// PS5 implementation of platform.h's virtual memory, write watch, faults and crash reports (the rest is ps5.c).
//
// Guest memory is direct memory. A reservation is sceKernelReserveVirtualRange at the exact address (the address is a
// hint the kernel takes only where nothing is mapped). Committing a page backs its 64 KiB unit, if it is not backed
// yet, with direct memory mapped at the unit's address, CPU and GPU read-write, so the Vulkan back end can import any
// guest range at the address the CPU uses (VK_EXT_external_memory_host; RADV's buffer_from_ptr keeps the address).
// Direct memory comes back with whatever its last user left in it (XC2PS5-probe-1), so a unit is cleared when it is
// backed, and guest pages decommitted inside a unit that stays backed are cleared then: committed again, they read
// zero, as platform.h says. A unit whose guest pages are all decommitted gives its direct memory back.
//
// The kernel protects 16 KiB pages; the guest has 4 KiB ones. Each native page gets the most permissive protection of
// its four guest pages (a guest page that is reserved or PLAT_PROT_NONE contributes nothing), so a guest access to a
// page it must not touch only faults when the whole native page forbids it. Every byte of guest state is kept here,
// so plat_mem_state reports what the guest asked for.
//
// Write watch (watched reservations): page protection, as Windows' MEM_WRITE_WATCH does inside the kernel. A native page
// starts untracked, which plat_mem_written reports as written. A query with reset arms the pages it reports: their CPU
// write permission is removed (the GPU keeps its own), so the next CPU write faults; the fault handler marks the page
// dirty and gives the permission back, and the write runs again. A write by the kernel (a read(2) into guest memory)
// does not fault but fails with EFAULT, so ps5.c's plat_file_pread disarms its buffer first (ps5_mem_will_write).
// Measured on the console (XC2PS5-probe-1): ~30 us a protection change whatever its size, ~36 us a write fault.
//
// SPDX-License-Identifier: MIT
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include <ps5platform/kernel.h>

#include "cfg.h"
#include "host.h"
#include "platform.h"
#include "ps5.h"

int sceKernelGetPageTableStats(int *cpu_total, int *cpu_free, int *gpu_total, int *gpu_free);

#define GP 0x1000ull     // guest page
#define NP 0x4000ull     // native page: protection granularity
#define UNIT 0x10000ull  // direct memory unit: backing granularity
#define GIB (1ull << 30)
#define LIMIT (1ull << 39)
#define PROT_GPU (PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE)
#define PROT_CPU_RW (PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE)

enum { PS_FREE, PS_RESERVED, PS_NONE, PS_READ, PS_RW };   // a guest page; PS_NONE.. are committed: PLAT_PROT_* + PS_NONE
enum { W_UNTRACKED, W_ARMED, W_ARMING, W_DIRTY };          // a watched native page
enum { U_RESERVED = 1, U_WATCH = 2, U_STACK = 4 };       // a unit; U_STACK: backed when a fault reaches it

// One GiB of the guest range. Made at the first reservation that touches it, never freed.
typedef struct {
    uint8_t gp[GIB / GP];
    volatile uint8_t np[GIB / NP];
    uint8_t uf[GIB / UNIT];
    int64_t phys[GIB / UNIT];   // the unit's direct memory, -1 when not backed
    volatile uint8_t streak[GIB / NP];   // hot pages (plat_mem_written): HOT_FAULTED, and the arm cycles in a row it faulted
    uint8_t skip[GIB / NP];              // hot pages: queries left before the page is armed again
    uint8_t level[GIB / NP];             // hot pages: how many times in a row the page became hot again
} Chunk;

static Chunk *volatile chunks[LIMIT / GIB];
static PlatMutex vm_lock = PLAT_MUTEX_INIT;
static volatile uint64_t backed_bytes, n_watch_faults, n_protect, n_armed;
static int split_release_ok = 1;   // releasing one unit of a larger allocation works; else allocate unit by unit

static Chunk *chunk_of(uint64_t a) { return a < LIMIT ? chunks[a / GIB] : NULL; }
static uint8_t *gp_of(uint64_t a) { return &chunk_of(a)->gp[(a % GIB) / GP]; }
static uint32_t unit_ix(uint64_t a) { return (uint32_t)((a % GIB) / UNIT); }

static int unit_backed(uint64_t a) {
    Chunk *c = chunk_of(a);
    return c && c->phys[unit_ix(a)] >= 0;
}

static int unit_watched(uint64_t a) {
    Chunk *c = chunk_of(a);
    return c && (c->uf[unit_ix(a)] & U_WATCH);
}

// The kernel protection native page a should have now: the most permissive of its guest pages, the CPU write taken
// away while the page is armed, the GPU's always (a backed unit is GPU-visible).
static int native_prot(uint64_t a) {
    Chunk *c = chunk_of(a);
    const uint8_t *g = &c->gp[(a % GIB) / GP];
    int best = 0;
    for (int i = 0; i < (int)(NP / GP); i++)
        if (g[i] > best) best = g[i];
    int p = best == PS_RW ? PROT_CPU_RW : best == PS_READ ? PS5_KERNEL_PROT_CPU_READ : 0;
    if (c->uf[unit_ix(a)] & U_WATCH) {
        uint8_t w = c->np[(a % GIB) / NP];
        if (w == W_ARMED || w == W_ARMING) p &= ~PS5_KERNEL_PROT_CPU_WRITE;
    }
    return p | PROT_GPU;
}

static int mprotect_n(uint64_t a, uint64_t n, int prot) {
    __atomic_add_fetch(&n_protect, 1, __ATOMIC_RELAXED);
    return sceKernelMprotect((void *)(uintptr_t)a, n, prot) == 0;
}

// The native pages of [lo, hi) (16 KiB aligned) to the protection they should have; one call per run of equal ones.
static int apply_native(uint64_t lo, uint64_t hi) {
    int ok = 1;
    uint64_t run = 0;
    int run_prot = -1;
    for (uint64_t a = lo; a < hi; a += NP) {
        int p = unit_backed(a) ? native_prot(a) : -1;
        if (p != run_prot) {
            if (run_prot >= 0) ok &= mprotect_n(run, a - run, run_prot);
            run = a, run_prot = p;
        }
    }
    if (run_prot >= 0) ok &= mprotect_n(run, hi - run, run_prot);
    return ok;
}

// Large pages. The CPU finds a page's physical address in its TLB, and a miss walks the page tables. Guest memory
// mapped with 64 KiB alignment gets small pages, so the game's data, spread over gigabytes, misses the TLB often: the
// console's page check (ps5_title.c layout_check) measured 31 ns a load one load per 16 KiB page over 256 MiB, and
// 12 ns over the same memory with physical and virtual addresses aligned to 2 MiB, where the kernel uses 2 MiB pages.
// A write-watch protection change of one 16 KiB page inside such a mapping works and keeps the data (the same check).
// So the 2 MiB-aligned middle of a run is allocated and mapped with 2 MiB alignment; the ends, and everything when
// XC2_LARGE_PAGES=0 (large_pages = 0 in xc2.ini), as before.
static uint64_t down(uint64_t v, uint64_t a) { return v & ~(a - 1); }
static uint64_t up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

#define LARGE 0x200000ull
static volatile uint64_t large_bytes;   // backed with 2 MiB alignment, for the log
static int large_pages_on(void) {
    const char *e = cfg_get("XC2_LARGE_PAGES");   // not kept: memory is backed before xc2.ini is read
    return !(e && !strcmp(e, "0"));
}
static int back_units(uint64_t lo, uint64_t hi);

static int back_large(uint64_t lo, uint64_t hi) {
    uint64_t len = hi - lo;
    int64_t phys = -1;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), len, LARGE, PS5_KERNEL_DIRECT_TYPE_CPU,
                                      &phys))
        return 0;
    void *p = (void *)(uintptr_t)lo;
    int32_t rc = sceKernelMapDirectMemory(&p, len, PROT_CPU_RW | PROT_GPU, PS5_KERNEL_MAP_FIXED, phys, LARGE);
    if (rc || p != (void *)(uintptr_t)lo) {
        if (!rc) sceKernelMunmap(p, len);
        sceKernelReleaseDirectMemory(phys, len);
        return 0;
    }
    memset(p, 0, len);
    for (uint64_t a = lo; a < hi; a += UNIT) chunk_of(a)->phys[unit_ix(a)] = phys + (int64_t)(a - lo);
    __atomic_add_fetch(&backed_bytes, len, __ATOMIC_RELAXED);
    __atomic_add_fetch(&large_bytes, len, __ATOMIC_RELAXED);
    return 1;
}

// Direct memory for the units [lo, hi), none backed yet: one allocation and one mapping for the run where the kernel
// allows, cleared.
static int back_units(uint64_t lo, uint64_t hi) {
    uint64_t len = hi - lo;
    if (len >= LARGE && split_release_ok && large_pages_on()) {
        uint64_t mlo = up(lo, LARGE), mhi = down(hi, LARGE);
        if (mhi > mlo && back_large(mlo, mhi)) {
            if (mlo > lo && !back_units(lo, mlo)) return 0;
            return mhi >= hi || back_units(mhi, hi);
        }
    }
    if (!split_release_ok && len > UNIT) {
        for (uint64_t a = lo; a < hi; a += UNIT)
            if (!back_units(a, a + UNIT)) return 0;
        return 1;
    }
    int64_t phys = -1;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), len, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU,
                                      &phys)) {
        if (len == UNIT) return 0;
        // No contiguous run of that size: unit by unit
        for (uint64_t a = lo; a < hi; a += UNIT)
            if (!back_units(a, a + UNIT)) return 0;
        return 1;
    }
    void *p = (void *)(uintptr_t)lo;
    int32_t rc = sceKernelMapDirectMemory(&p, len, PROT_CPU_RW | PROT_GPU, PS5_KERNEL_MAP_FIXED, phys, UNIT);
    if (rc || p != (void *)(uintptr_t)lo) {
        if (!rc) sceKernelMunmap(p, len);
        sceKernelReleaseDirectMemory(phys, len);
        fprintf(stderr, "platform: mapping %llu KiB of direct memory at %#llx failed (%#x)\n",
                (unsigned long long)(len >> 10), (unsigned long long)lo, (unsigned)rc);
        return 0;
    }
    memset(p, 0, len);   // direct memory keeps what its last user left
    for (uint64_t a = lo; a < hi; a += UNIT) chunk_of(a)->phys[unit_ix(a)] = phys + (int64_t)(a - lo);
    __atomic_add_fetch(&backed_bytes, len, __ATOMIC_RELAXED);
    return 1;
}

// Gives unit a's direct memory back; the address stays reserved.
static void unback_unit(uint64_t a) {
    Chunk *c = chunk_of(a);
    int64_t phys = c->phys[unit_ix(a)];
    if (phys < 0) return;
    void *p = (void *)(uintptr_t)a;
    if (sceKernelReserveVirtualRange(&p, UNIT, PS5_KERNEL_MAP_FIXED, UNIT) || p != (void *)(uintptr_t)a) {
        // Not re-reserved over: unmap, which leaves a hole another mapping could take
        sceKernelMunmap((void *)(uintptr_t)a, UNIT);
        fprintf(stderr, "platform: re-reserving %#llx failed; the unit is unmapped\n", (unsigned long long)a);
    }
    if (sceKernelReleaseDirectMemory(phys, UNIT) && split_release_ok) {
        // One unit of a larger allocation cannot be given back alone: keep allocations to one unit from now on
        split_release_ok = 0;
        fprintf(stderr, "platform: releasing one 64 KiB unit of a larger direct allocation failed; backing unit by "
                        "unit from now on\n");
    }
    c->phys[unit_ix(a)] = -1;
    __atomic_sub_fetch(&backed_bytes, UNIT, __ATOMIC_RELAXED);
    for (uint64_t n = a; n < a + UNIT; n += NP) c->np[(n % GIB) / NP] = W_UNTRACKED;
}

// Every guest page of [a, e) reserved by us (state != PS_FREE); with committed, also committed.
static int all_ours(uint64_t a, uint64_t e, int committed) {
    if (e > LIMIT || a >= e) return 0;
    for (uint64_t p = a; p < e; p += GP) {
        if (!chunk_of(p)) return 0;
        uint8_t s = *gp_of(p);
        if (s == PS_FREE || (committed && s < PS_NONE)) return 0;
    }
    return 1;
}


static int reserve_locked(uint64_t addr, uint64_t n, int watch) {
    for (uint64_t g = down(addr, GIB); g < addr + n; g += GIB) {
        Chunk *c = chunks[g / GIB];
        if (c)
            for (uint64_t u = g > addr ? g : addr; u < addr + n && u < g + GIB; u += UNIT)
                if (c->uf[unit_ix(u)] & U_RESERVED) return 0;
    }
    void *p = (void *)(uintptr_t)addr;
    if (sceKernelReserveVirtualRange(&p, n, 0, UNIT)) return 0;
    if (p != (void *)(uintptr_t)addr) {
        sceKernelMunmap(p, n);
        return 0;
    }
    for (uint64_t g = down(addr, GIB); g < addr + n; g += GIB)
        if (!chunks[g / GIB]) {
            Chunk *c = malloc(sizeof *c);
            if (!c) {
                sceKernelMunmap((void *)(uintptr_t)addr, n);
                return 0;
            }
            memset(c->gp, PS_FREE, sizeof c->gp);
            memset((void *)c->np, W_UNTRACKED, sizeof c->np);
            memset(c->uf, 0, sizeof c->uf);
            memset((void *)c->streak, 0, sizeof c->streak);
            memset(c->skip, 0, sizeof c->skip);
            memset(c->level, 0, sizeof c->level);
            for (size_t i = 0; i < sizeof c->phys / sizeof *c->phys; i++) c->phys[i] = -1;
            __atomic_store_n(&chunks[g / GIB], c, __ATOMIC_RELEASE);
        }
    for (uint64_t u = addr; u < addr + n; u += UNIT) chunk_of(u)->uf[unit_ix(u)] = U_RESERVED | (watch ? U_WATCH : 0);
    for (uint64_t g = addr; g < addr + n; g += GP) *gp_of(g) = PS_RESERVED;
    return 1;
}

int plat_mem_reserve(uint64_t addr, uint64_t n, int watch) {
    // Below PS5_GUEST_SEARCH_FLOOR the kernel places what it is given no address for (RADV's 32-bit window among it),
    // the title heap grows and RADV allocates: memory.c's search for the stack and heap block and the alias region
    // goes on upwards until it is above (ps5.h).
    if (!n || (addr | n) % UNIT || addr < PS5_GUEST_SEARCH_FLOOR || addr + n > LIMIT) return 0;
    plat_mutex_lock(&vm_lock);
    int ok = reserve_locked(addr, n, watch);
    plat_mutex_unlock(&vm_lock);
    return ok;
}

static int commit_locked(uint64_t a, uint64_t e) {
    if (!all_ours(a, e, 0)) return 0;
    // Back the units that are not yet, a run at a time
    uint64_t run = 0;
    int in_run = 0;
    for (uint64_t u = down(a, UNIT); u < up(e, UNIT); u += UNIT) {
        int need = !unit_backed(u);
        if (need && !in_run) run = u, in_run = 1;
        if (!need && in_run) {
            if (!back_units(run, u)) return 0;
            in_run = 0;
        }
    }
    if (in_run && !back_units(run, up(e, UNIT))) return 0;
    for (uint64_t p = a; p < e; p += GP) {
        uint8_t *s = gp_of(p);
        if (*s == PS_RESERVED && unit_watched(p)) chunk_of(p)->np[(p % GIB) / NP] = W_UNTRACKED;
        *s = PS_RW;
    }
    return apply_native(down(a, NP), up(e, NP));
}

int plat_mem_commit(uint64_t addr, size_t n) {
    if (!n) return 1;
    uint64_t a = down(addr, GP), e = up(addr + n, GP);
    plat_mutex_lock(&vm_lock);
    int ok = commit_locked(a, e);
    plat_mutex_unlock(&vm_lock);
    return ok;
}

int plat_mem_decommit(uint64_t addr, uint64_t n) {
    if (!n) return 1;
    uint64_t a = down(addr, GP), e = up(addr + n, GP);
    plat_mutex_lock(&vm_lock);
    int ok = all_ours(a, e, 0);
    if (ok) {
        // Clear the committed pages that stay in backed units (whole units go back to the kernel instead)
        for (uint64_t u = down(a, UNIT); u < up(e, UNIT); u += UNIT) {
            if (!unit_backed(u)) continue;
            uint64_t lo = u > a ? u : a, hi = u + UNIT < e ? u + UNIT : e;
            int rest = 0;   // committed pages of the unit outside [a, e)
            for (uint64_t p = u; p < u + UNIT; p += GP)
                if ((p < lo || p >= hi) && *gp_of(p) >= PS_NONE) rest = 1;
            for (uint64_t p = lo; p < hi; p += GP) *gp_of(p) = PS_RESERVED;
            if (!rest) {
                unback_unit(u);
                continue;
            }
            mprotect_n(down(lo, NP), up(hi, NP) - down(lo, NP), PROT_CPU_RW | PROT_GPU);
            memset((void *)(uintptr_t)lo, 0, hi - lo);
        }
        ok = apply_native(down(a, NP), up(e, NP));
    }
    plat_mutex_unlock(&vm_lock);
    return ok;
}

int plat_mem_protect(uint64_t addr, uint64_t n, int prot) {
    if (!n) return 1;
    uint64_t a = down(addr, GP), e = up(addr + n, GP);
    plat_mutex_lock(&vm_lock);
    int ok = all_ours(a, e, 1);
    if (ok) {
        for (uint64_t p = a; p < e; p += GP) *gp_of(p) = (uint8_t)(PS_NONE + prot);
        ok = apply_native(down(a, NP), up(e, NP));
    }
    plat_mutex_unlock(&vm_lock);
    return ok;
}

// Host memory outside the guest's windows: a range of its own above them, backed at once (direct memory is not
// backed lazily), cleared, never given back.
void *plat_mem_alloc(size_t n) {
    static uint64_t next = PS5_HOST_ARENA_LO;
    uint64_t size = up(n ? n : 1, UNIT);
    plat_mutex_lock(&vm_lock);
    void *r = NULL;
    for (uint64_t at = next; at + size <= PS5_HOST_ARENA_HI; at += UNIT)
        if (reserve_locked(at, size, 0)) {
            if (commit_locked(at, at + size)) {
                r = (void *)(uintptr_t)at;
                next = at + size;
            }
            break;
        }
    plat_mutex_unlock(&vm_lock);
    return r;
}

// ---- host thread stacks: a range of their own; freed stacks are kept reserved and handed out again by size.

typedef struct FreeStack { uint64_t base, total; struct FreeStack *next; } FreeStack;
static FreeStack *free_stacks;
static uint64_t next_stack = PS5_STACKS_LO;

void *ps5_stack_alloc(size_t size, size_t *total) {
    uint64_t want = up(size ? size : PLAT_STACK_DEFAULT, UNIT) + UNIT;   // the lowest unit is the guard: never backed
    uint64_t base = 0;
    plat_mutex_lock(&vm_lock);
    for (FreeStack **f = &free_stacks; *f; f = &(*f)->next)
        if ((*f)->total == want) {
            FreeStack *hit = *f;
            *f = hit->next;
            base = hit->base;
            free(hit);
            break;
        }
    if (!base && next_stack + want <= PS5_STACKS_HI && reserve_locked(next_stack, want, 0)) {
        base = next_stack;
        next_stack += want;
    }
    if (base) {
        for (uint64_t u = base + UNIT; u < base + want; u += UNIT) chunk_of(u)->uf[unit_ix(u)] |= U_STACK;
        uint64_t top = base + want, start = up(PS5_STACK_START, UNIT);
        if (!commit_locked(top - start, top)) {
            for (uint64_t u = base; u < top; u += UNIT) unback_unit(u);
            base = 0;   // the range stays reserved, unused
        }
    }
    plat_mutex_unlock(&vm_lock);
    if (base) *total = want;
    return (void *)(uintptr_t)base;
}

void ps5_stack_free(void *p, size_t total) {
    uint64_t base = (uint64_t)(uintptr_t)p;
    FreeStack *f = malloc(sizeof *f);
    plat_mutex_lock(&vm_lock);
    for (uint64_t u = base; u < base + total; u += UNIT) {
        unback_unit(u);
        for (uint64_t g = u; g < u + UNIT; g += GP) *gp_of(g) = PS_RESERVED;
    }
    if (f) f->base = base, f->total = total, f->next = free_stacks, free_stacks = f;
    plat_mutex_unlock(&vm_lock);
}

// A fault in a stack's unbacked unit: back it, so the stack grows. From the fault handler, on the thread's signal
// stack; no lock (only the thread that owns the stack reaches its units).
static int stack_grow(uint64_t addr) {
    Chunk *c = chunk_of(addr);
    uint64_t u = down(addr, UNIT);
    if (!c || !(c->uf[unit_ix(u)] & U_STACK) || c->phys[unit_ix(u)] >= 0) return 0;
    if (!back_units(u, u + UNIT)) return 0;
    for (uint64_t g = u; g < u + UNIT; g += GP) *gp_of(g) = PS_RW;
    return 1;
}

// The title's code is mapped by the loader, not from direct memory: whether it may be made writable is the kernel's
// call. 0 when it refuses (fnhook.c then reports the patch as not applied).
int plat_code_write(void *dst, const void *src, size_t n) {
    uintptr_t lo = (uintptr_t)dst & ~(NP - 1);
    size_t len = up((uintptr_t)dst + n - lo, NP);
    if (sceKernelMprotect((void *)lo, len, PROT_CPU_RW | PS5_KERNEL_PROT_CPU_EXEC)) return 0;
    memcpy(dst, src, n);
    __builtin___clear_cache((char *)dst, (char *)dst + n);
    return !sceKernelMprotect((void *)lo, len, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_EXEC);
}

int plat_mem_state(uint64_t addr, uint64_t limit, uint64_t *end) {
    if (addr >= LIMIT || !chunk_of(addr)) {
        // To the next GiB that has state, or the limit
        uint64_t g = down(addr, GIB) + GIB;
        while (g < limit && g < LIMIT && !chunks[g / GIB]) g += GIB;
        *end = g < limit ? g : limit;
        return PLAT_MEM_FREE;
    }
    uint64_t lim = limit < LIMIT ? limit : LIMIT, p = down(addr, GP);
    uint8_t v = *gp_of(p);
    while (p + GP < lim && chunk_of(p + GP) && *gp_of(p + GP) == v) p += GP;
    *end = p + GP < lim ? p + GP : lim;
    return v == PS_FREE ? PLAT_MEM_FREE : v == PS_RESERVED ? PLAT_MEM_RESERVED : v - PS_NONE;
}

// ---- write watch

static int in_flight(uint64_t p);   // kernel writes in flight, below

// Hot pages. The render thread writes the same buffers every frame, so most armed pages fault again right after the
// next query; on the console a fault and its protection change cost ~36 us, and stack samples in a town put the render
// thread in mprotect for 30-40 % of its time. A page that faulted in HOT_AFTER arm cycles in a row is left writable and
// reported written for the next HOT_QUERIES queries, then armed again (the same remedy as mkw-pit-stop's MKW_PW_HOT,
// docs/ps5/ps5.md "Write watch"; written here from that description). A page left writable is always reported, so no
// write is missed; what it costs is the copies of pages the game stopped writing, for at most HOT_QUERIES queries.
#define HOT_FAULTED 0x80
#define HOT_AFTER 2
#define HOT_QUERIES 13
#define HOT_LEVELS 4   // a page that becomes hot again right away keeps 13, 26, 52, then 104 and 208 queries
static volatile uint64_t n_hot_kept;

// XC2_WW_EAGER (ww_eager in xc2.ini: 0, 1 or ab): a page becomes hot after one fault instead of HOT_AFTER, and the
// fault-ahead window grows to AHEAD_MAX_EAGER pages. Fewer faults and protection changes for more pages copied while
// they stay writable; which costs less in play is what an A/B run (ab = 20, ww_eager = ab) measures. ww_eager_now is
// what plat_mem_written last decided, for the fault handler, which may not call into the config.
static volatile int ww_eager_now;
static int ww_eager(void) {
    static int mode = -1;
    if (mode < 0) mode = rt_knob("WW_EAGER", "0");
    int on = RT_KNOB_ON(mode);
    __atomic_store_n(&ww_eager_now, on, __ATOMIC_RELAXED);
    return on;
}
static volatile uint64_t n_ahead;   // pages disarmed ahead of a forward run (disarm_ahead, below)
static volatile uint64_t n_ahead_wide;   // faults whose window disarm_ahead widened past AHEAD_PAGES

uint64_t plat_mem_written(uint64_t addr, uint64_t n, uint64_t *pages, uint64_t max, int reset) {
    if (!max || !n) return 0;
    uint64_t a = down(addr, NP), e = up(addr + n, NP);
    if (!unit_watched(a)) return UINT64_MAX;
    uint64_t got = 0;
    const int hot_after = reset && ww_eager() ? 1 : HOT_AFTER;
    plat_mutex_lock(&vm_lock);
    uint64_t arm_lo = 0, arm_hi = 0;   // the run of native pages to arm, flushed as one protection change
    for (uint64_t p = a; p < e; p += NP) {
        Chunk *c = chunk_of(p);
        if (!c || !(c->uf[unit_ix(p)] & U_WATCH) || c->phys[unit_ix(p)] < 0) continue;
        volatile uint8_t *w = &c->np[(p % GIB) / NP];
        uint8_t s = __atomic_load_n(w, __ATOMIC_ACQUIRE);
        int written = s == W_UNTRACKED || s == W_DIRTY;
        int sub = 0;
        if (written) {
            for (uint64_t g = p; g < p + NP; g += GP)
                if (g >= addr && g < addr + n && *gp_of(g) >= PS_NONE) sub++;
            if (!sub) written = 0;
        }
        if (written && got + (uint64_t)sub > max) break;   // a native page is reported whole or not at all
        if (written) {
            for (uint64_t g = p; g < p + NP; g += GP)
                if (g >= addr && g < addr + n && *gp_of(g) >= PS_NONE) pages[got++] = g;
            uint64_t ix = (p % GIB) / NP;
            uint8_t st = c->streak[ix];
            int faults = st & HOT_FAULTED ? (st & 0x7f) + 1 : 0;   // a write that faulted since the last arm
            if (faults > 0x7f) faults = 0x7f;
            int keep = 0;
            if (reset) {
                if (c->skip[ix]) {
                    c->skip[ix]--;
                    keep = 1;
                } else if (faults >= hot_after) {
                    // Written every frame: each time it comes back after its queries, it stays writable twice as long
                    c->skip[ix] = (uint8_t)(HOT_QUERIES << c->level[ix]);
                    if (c->level[ix] < HOT_LEVELS) c->level[ix]++;
                    faults = 0;
                    keep = 1;
                }
                c->streak[ix] = (uint8_t)faults;
                if (keep) __atomic_add_fetch(&n_hot_kept, 1, __ATOMIC_RELAXED);
            }
            if (reset && !keep && !in_flight(p)) {
                // ARMING first: a write between now and the protection change is in what the caller reads next;
                // one after it faults, sets DIRTY, and the switch to ARMED below then fails, keeping it reported
                __atomic_store_n(w, W_ARMING, __ATOMIC_RELEASE);
                if (arm_hi != p) {
                    if (arm_hi > arm_lo) apply_native(arm_lo, arm_hi);
                    arm_lo = p;
                }
                arm_hi = p + NP;
                __atomic_add_fetch(&n_armed, 1, __ATOMIC_RELAXED);
            }
        } else if (reset && s == W_ARMED) {
            c->streak[(p % GIB) / NP] = 0;   // armed and not written since: the run of faults ends
            c->level[(p % GIB) / NP] = 0;
            // Already read-only: protecting it again changes nothing, so a run of pages to arm goes on over it instead
            // of ending here and costing another protection change (~30 us on the console) for the pages after it
            if (arm_hi == p && arm_hi > arm_lo) arm_hi = p + NP;
        }
    }
    if (arm_hi > arm_lo) apply_native(arm_lo, arm_hi);
    if (reset) {   // the watch's cost, into stderr.log once a minute
        static uint64_t next_ns, f0, a0, h0, p0;
        uint64_t now = plat_now_ns();
        if (!next_ns) next_ns = now + 60000000000ull;
        if (now >= next_ns) {
            next_ns = now + 60000000000ull;
            uint64_t f = n_watch_faults, ar = n_armed, h = n_hot_kept, pc = n_protect;
            static uint64_t d0, w0;
            uint64_t d = n_ahead, wd = n_ahead_wide;
            fprintf(stderr, "platform: write watch, last 60 s: %llu faults, %llu pages armed, %llu kept writable as "
                    "hot, %llu disarmed ahead (%llu faults with a widened window), %llu protection changes; guest "
                    "memory %llu MiB backed, %llu MiB with 2 MiB pages since the start\n",
                    (unsigned long long)(f - f0), (unsigned long long)(ar - a0), (unsigned long long)(h - h0),
                    (unsigned long long)(d - d0), (unsigned long long)(wd - w0), (unsigned long long)(pc - p0),
                    (unsigned long long)(backed_bytes >> 20), (unsigned long long)(large_bytes >> 20));
            f0 = f, a0 = ar, h0 = h, p0 = pc, d0 = d, w0 = wd;
        }
    }
    if (reset)
        for (uint64_t p = a; p < e; p += NP) {
            Chunk *c = chunk_of(p);
            if (!c) continue;
            uint8_t want = W_ARMING;
            __atomic_compare_exchange_n(&c->np[(p % GIB) / NP], &want, W_ARMED, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        }
    plat_mutex_unlock(&vm_lock);
    return got;
}

// A CPU write into native page p of a watched unit, from the fault handler or before the kernel writes there: the page
// is dirty and writable again if the guest allows writes. 1 when it is writable now. No lock: the fault may come from
// a thread that holds vm_lock's readers, and the page states are bytes read and written atomically.
static int disarm(uint64_t p) {
    Chunk *c = chunk_of(p);
    if (!c || !(c->uf[unit_ix(p)] & U_WATCH) || c->phys[unit_ix(p)] < 0) return 0;
    __atomic_store_n(&c->np[(p % GIB) / NP], W_DIRTY, __ATOMIC_RELEASE);
    int prot = native_prot(p);
    if (!(prot & PS5_KERNEL_PROT_CPU_WRITE)) return 0;
    return mprotect_n(p, NP, prot);
}

// Kernel writes in flight (ps5_mem_write_begin .. _end): the query below does not arm their pages, or a reset on
// another thread (the renderer's, every submit) would make them read-only while the kernel copies into them, and the
// copy would fail with EFAULT (the game's first boot stopped on a RomFS read refused that way).
#define INFLIGHT 64
static struct { volatile uint64_t lo, hi; } inflight[INFLIGHT];
static PlatMutex inflight_lock = PLAT_MUTEX_INIT;

static int in_flight(uint64_t p) {
    for (int i = 0; i < INFLIGHT; i++) {
        uint64_t lo = __atomic_load_n(&inflight[i].lo, __ATOMIC_ACQUIRE), hi = inflight[i].hi;
        if (lo && lo < p + NP && hi > p) return 1;   // lo 0: a free slot, whose hi is left from its last write
    }
    return 0;
}

void ps5_mem_will_write(uint64_t addr, uint64_t n) {
    for (uint64_t p = down(addr, NP); p < addr + n && p < LIMIT; p += NP) {
        Chunk *c = chunk_of(p);
        if (!c) {
            p = down(p, GIB) + GIB - NP;
            continue;
        }
        uint8_t s = c->np[(p % GIB) / NP];
        if ((s == W_ARMED || s == W_ARMING) && (c->uf[unit_ix(p)] & U_WATCH)) disarm(p);
    }
}

// Registers [addr, addr + n) as a kernel write in flight and disarms its pages; the slot to pass to _end, -1 when the
// table is full (the write then races the query, as before). The slot is taken under vm_lock, which plat_mem_written
// holds from its in_flight check until its pages are armed: registered between the two, a write would find a page not
// yet armed, leave it, and meet it read-only in the kernel (a RomFS read refused on the title screen). Under the lock
// the query either sees the slot or has finished arming, and the disarm below then undoes it.
int ps5_mem_write_begin(uint64_t addr, uint64_t n) {
    int slot = -1;
    plat_mutex_lock(&vm_lock);
    plat_mutex_lock(&inflight_lock);
    for (int i = 0; i < INFLIGHT && slot < 0; i++)
        if (!inflight[i].lo) {
            inflight[i].hi = addr + n;
            __atomic_store_n(&inflight[i].lo, addr ? addr : 1, __ATOMIC_RELEASE);
            slot = i;
        }
    plat_mutex_unlock(&inflight_lock);
    plat_mutex_unlock(&vm_lock);
    ps5_mem_will_write(addr, n);
    return slot;
}

void ps5_mem_write_end(int slot) {
    if (slot >= 0) __atomic_store_n(&inflight[slot].lo, 0, __ATOMIC_RELEASE);
}

// Why the kernel refused to write into [addr, addr + n): each 16 KiB page's guest states, watch state, backing and
// the kernel's own protection, into the log (at most 8 pages).
void ps5_mem_describe(uint64_t addr, uint64_t n) {
    int shown = 0;
    for (uint64_t p = down(addr, NP); p < addr + n && shown < 8; p += NP) {
        Chunk *c = chunk_of(p);
        void *qs, *qe;
        uint32_t prot = 0;
        int32_t qrc = sceKernelQueryMemoryProtection((void *)(uintptr_t)p, &qs, &qe, &prot);
        if (!c) {
            fprintf(stderr, "platform:   page %#llx: not the guest's; kernel prot %#x (rc %#x)\n", (unsigned long long)p,
                    prot, (unsigned)qrc);
            shown++;
            continue;
        }
        const uint8_t *g = &c->gp[(p % GIB) / GP];
        int want = native_prot(p);
        if (qrc == 0 && (int)prot == want && (prot & PS5_KERNEL_PROT_CPU_WRITE)) continue;   // a page that is fine
        fprintf(stderr, "platform:   page %#llx: guest %d%d%d%d, watch %d, unit %s%s, want prot %#x, kernel prot %#x (rc %#x)\n",
                (unsigned long long)p, g[0], g[1], g[2], g[3], c->np[(p % GIB) / NP],
                c->phys[unit_ix(p)] >= 0 ? "backed" : "not backed", (c->uf[unit_ix(p)] & U_WATCH) ? ", watched" : "",
                want, prot, (unsigned)qrc);
        shown++;
    }
}

void ps5_mem_stats(Ps5MemStats *o) {
    memset(o, 0, sizeof *o);
    o->backed_bytes = backed_bytes;
    int64_t phys = 0;
    size_t avail = 0;
    if (!sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), UNIT, &phys, &avail))
        o->direct_free = avail;
    int ct = 0, cf = 0, gt = 0, gf = 0;
    if (!sceKernelGetPageTableStats(&ct, &cf, &gt, &gf)) o->page_tables_cpu_free = (uint64_t)cf, o->page_tables_cpu_total = (uint64_t)ct;
    o->watch_faults = n_watch_faults, o->protect_calls = n_protect, o->pages_armed = n_armed;
}

// ---- faults and crashes

static int (*fault_hook)(uint64_t addr);
static void (*crash_fn)(const PlatCrash *c);
static __thread sigjmp_buf *guard;   // plat_mem_read's copy in progress on this thread

extern char __xc2_image_start[], __xc2_image_end[];   // ps5/native/ps5-pie.ld

static int in_image(uintptr_t a) { return a >= (uintptr_t)__xc2_image_start && a < (uintptr_t)__xc2_image_end; }

// The frame-pointer chain from fp (the title is built with frame pointers), kept to frames that lie above sp and grow
// upwards, so a broken chain ends the walk.
static int walk_frames(uintptr_t fp, uintptr_t sp, uintptr_t *out, int max) {
    int k = 0;
    while (k < max && fp && !(fp & 7) && fp >= sp && fp - sp < (256u << 20)) {
        const uintptr_t *slot = (const uintptr_t *)fp;
        if (!slot[1]) break;
        out[k++] = slot[1];
        if (slot[0] <= fp) break;
        fp = slot[0];
    }
    return k;
}

int plat_backtrace(uintptr_t *out, int max) {
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
    return walk_frames(fp, fp, out, max);   // without plat_backtrace itself: the walk starts at its caller's return
}

int plat_module_at(uintptr_t addr, char *name, size_t cap, uintptr_t *base) {
    if (!in_image(addr)) return 0;
    if (cap) snprintf(name, cap, "eboot.bin");
    if (base) *base = (uintptr_t)__xc2_image_start;
    return 1;
}

int plat_module_of(uintptr_t addr, char *name, size_t cap, uintptr_t *base) {
    if (!in_image(addr)) return 0;
    *base = (uintptr_t)__xc2_image_start;
    return snprintf(name, cap, "eboot.bin") < (int)cap;
}

uintptr_t plat_exe_base(void) { return (uintptr_t)__xc2_image_start; }

extern const uint8_t __eh_frame_hdr_start[];   // ps5/native/ps5-pie.ld

size_t plat_exe_functions(void (*fn)(void *ctx, uint32_t lo, uint32_t hi), void *ctx) {
    return plat_eh_frame_functions(__eh_frame_hdr_start, plat_exe_base(), fn, ctx);
}

int plat_crash_dump(const char *path, const PlatCrash *c, const uint64_t (*ranges)[2], int nranges) {
    (void)path, (void)c, (void)ranges, (void)nranges;
    return 0;
}

// Fault-ahead. Much of what the render thread writes each frame is new: ring buffers it fills forward, so a page is
// rarely written two frames in a row and never becomes hot, and each 16 KiB page took a fault of its own (700k-1M
// faults a minute in a town after the hot pages). A fault on a page whose predecessor was written since its last arm
// is a forward run: the next armed pages, up to AHEAD_PAGES of them with the same protection, are disarmed with the
// same single protection change, and reported written at the next query. A page disarmed that way and not written is
// copied once for nothing; a page the run then writes costs no fault.
//
// The window grows with the run, as a file read-ahead does: a run already longer than AHEAD_PAGES behind the fault
// gets as many pages ahead as it has behind, up to AHEAD_MAX. In Torigoth Market up to 60 % of the faults still came
// from forward runs past a window of 7 (stderr.log: ~600k pages disarmed ahead, ~145k faults a minute). A
// fault and its protection change cost ~36 us and a page copied for nothing ~1.5 us, so a wider window pays while
// more than one page in twenty of it gets written.
#define AHEAD_PAGES 7
#define AHEAD_MAX 31
#define AHEAD_MAX_EAGER 63   // with XC2_WW_EAGER (above)

static void disarm_ahead(uint64_t p) {
    Chunk *c = chunk_of(p);
    if (!c || p < NP || down(p - NP, GIB) != down(p, GIB)) return;
    if (c->np[((p - NP) % GIB) / NP] != W_DIRTY) return;   // not a forward run
    const int ahead_max = __atomic_load_n(&ww_eager_now, __ATOMIC_RELAXED) ? AHEAD_MAX_EAGER : AHEAD_MAX;
    int behind = 1;   // written pages right behind the fault, in the same GiB
    for (uint64_t b = p - 2 * NP; behind < ahead_max && b >= NP && down(b, GIB) == down(p, GIB); b -= NP, behind++)
        if (c->np[(b % GIB) / NP] != W_DIRTY) break;
    int window = behind > AHEAD_PAGES ? behind : AHEAD_PAGES;
    if (window > AHEAD_PAGES) __atomic_add_fetch(&n_ahead_wide, 1, __ATOMIC_RELAXED);
    int prot = native_prot(p);
    uint64_t q = p + NP, end = q;
    for (int i = 0; i < window && down(q, GIB) == down(p, GIB); i++, q += NP) {
        if (!(c->uf[unit_ix(q)] & U_WATCH) || c->phys[unit_ix(q)] < 0) break;
        volatile uint8_t *w = &c->np[(q % GIB) / NP];
        if (*w != W_ARMED) break;
        __atomic_store_n(w, W_DIRTY, __ATOMIC_RELEASE);
        if (native_prot(q) != prot) {   // a page the guest protects differently: left as it was
            __atomic_store_n(w, W_ARMED, __ATOMIC_RELEASE);
            break;
        }
        end = q + NP;
    }
    if (end > p + NP && mprotect_n(p + NP, end - (p + NP), prot))
        __atomic_add_fetch(&n_ahead, (end - (p + NP)) / NP, __ATOMIC_RELAXED);
}

static void fault_handler(int sig, siginfo_t *si, void *uc) {
    ucontext_t *u = uc;
    const mcontext_t *m = &u->uc_mcontext;
    long err = (long)m->mc_err;   // the page fault's error code: bit 1 write, bit 4 instruction fetch
    uint64_t addr = (uint64_t)(uintptr_t)si->si_addr;
    if ((sig == SIGSEGV || sig == SIGBUS) && stack_grow(addr)) return;
    if (guard && (sig == SIGSEGV || sig == SIGBUS)) {
        sigjmp_buf *j = guard;
        guard = NULL;
        siglongjmp(*j, 1);
    }
    if ((sig == SIGSEGV || sig == SIGBUS) && (err & 2)) {
        if (disarm(down(addr, NP))) {
            Chunk *hc = chunk_of(down(addr, NP));
            if (hc) hc->streak[(down(addr, NP) % GIB) / NP] |= HOT_FAULTED;   // a byte store, as the page states
            disarm_ahead(down(addr, NP));
            __atomic_add_fetch(&n_watch_faults, 1, __ATOMIC_RELAXED);
            return;
        }
        if (fault_hook && fault_hook(addr)) return;
    }
    uintptr_t rip = (uintptr_t)m->mc_rip;
    if (crash_fn) {
        PlatCrash c = {sig == SIGSEGV ? "access violation" : sig == SIGBUS ? "bus error"
                       : sig == SIGILL ? "illegal instruction" : "arithmetic exception",
                       (uint32_t)sig, rip, 0, -1, 0};
        if (in_image(rip)) c.offset = rip - (uintptr_t)__xc2_image_start;
        else c.module = "no module";   // a system module (libkernel, libc.prx, ...)
        if (sig == SIGSEGV || sig == SIGBUS) c.access = (err & 16) ? 8 : (err & 2) ? 1 : 0, c.addr = addr;
        const uint64_t r[17] = {m->mc_rax, m->mc_rcx, m->mc_rdx, m->mc_rbx, m->mc_rsp, m->mc_rbp,
                                m->mc_rsi, m->mc_rdi, m->mc_r8,  m->mc_r9,  m->mc_r10, m->mc_r11,
                                m->mc_r12, m->mc_r13, m->mc_r14, m->mc_r15, m->mc_rflags};
        for (int i = 0; i < 17; i++) c.regs[i] = r[i];
        c.has_regs = 1;
        c.frames[0] = rip;
        c.nframes = 1 + walk_frames((uintptr_t)m->mc_rbp, (uintptr_t)m->mc_rsp, c.frames + 1, PLAT_CRASH_FRAMES - 1);
        crash_fn(&c);
    }
    signal(sig, SIG_DFL);   // returns into the faulting instruction, which faults again with the default action
}

static void abort_handler(int sig) {
    (void)sig;
    PlatCrash c = {"abort", 0, 0, 0, -1, 0};
    c.nframes = plat_backtrace(c.frames, PLAT_CRASH_FRAMES);
    if (crash_fn) crash_fn(&c);
    signal(SIGABRT, SIG_DFL);
}

// A signal stack for the calling thread, so the handlers still run when its own stack is exhausted. ps5.c's threads
// call it as they start. Never freed.
void ps5_alt_stack(void) {
    stack_t cur;
    if (!sigaltstack(NULL, &cur) && !(cur.ss_flags & SS_DISABLE)) return;
    size_t size = 64 << 10;
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return;
    stack_t ss = {.ss_sp = p, .ss_size = size};
    sigaltstack(&ss, NULL);
}

static void fault_install(void) {
    static int done;
    if (done) return;
    done = 1;
    ps5_alt_stack();
    struct sigaction sa = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}

void plat_mem_fault_hook(int (*fn)(uint64_t addr)) {
    fault_hook = fn;
    fault_install();
}

void plat_crash_hook(void (*fn)(const PlatCrash *c)) {
    crash_fn = fn;
    fault_install();
    signal(SIGABRT, abort_handler);
}

// A copy that answers 0 instead of faulting: the fault handler jumps back here while guard is set.
int plat_mem_read(uint64_t addr, void *out, size_t n) {
    fault_install();
    sigjmp_buf j;
    if (sigsetjmp(j, 1)) return 0;
    guard = &j;
    memcpy(out, (const void *)(uintptr_t)addr, n);
    guard = NULL;
    return 1;
}

int plat_mem_readable(uint64_t addr, uint64_t n) {
    uint8_t b;
    uint64_t end = addr + (n ? n : 1);
    for (uint64_t a = addr; a < end; a = (a | (GP - 1)) + 1)
        if (!plat_mem_read(a, &b, 1)) return 0;
    return 1;
}

// The title's heap (the payload SDK's, in direct memory) aligns as asked.
void *plat_aligned_alloc(size_t size, size_t align) {
    void *p = NULL;
    return posix_memalign(&p, align < sizeof(void *) ? sizeof(void *) : align, size) ? NULL : p;
}

void plat_aligned_free(void *p) { free(p); }
