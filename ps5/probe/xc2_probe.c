// XC2 Recomp for the PlayStation 5 - the console probe title (XC2PS5-probe-N).
//
// A title with no game code in it that answers what the PS5 port's design depends on, and writes the answers to a
// log the user sends back:
//
//   1. the title: firmware, memory budgets, page-table units, CPUs, where the title's own code, data and heap sit;
//   2. the guest address space: whether XC2's fixed ranges (recomp/layout.py FIRST_BASE, runtime/host.h
//      RT_KERNEL_BASE and RT_HOSTFN_BASE) and the stack/heap and alias blocks runtime/memory.c mem_init searches for
//      can be reserved, before the Vulkan driver starts, the way mem_init reserves them;
//   3. backing guest memory with direct memory at fixed addresses inside those reservations, how much, and what it
//      costs in page-table units;
//   4. a write watch by page protection: what mprotect and a write fault cost, what the fault context says, and
//      whether the kernel's own writes into a protected page fail;
//   5. thread interruption (runtime/kernel.c's asynchronous preemption, platform.h plat_intr_*): whether a signal
//      reaches a thread spinning in user code, and whether its handler can redirect the thread; and fibers
//      (plat_fiber_*, the same stack switch as runtime/platform/linux.c);
//   6. the Vulkan device against runtime/vk_require.h and the optional extensions the runtime uses, where RADV's
//      own memory lands, the display surface's usage flags, importing guest memory as a host pointer, and a few
//      seconds of presented frames.
//
// Everything is written to /data/XC2/probe/probe.log (created fresh), with notifications at the start and the end
// and crash.log if a signal ends it. Nothing here is XC2's: the numbers are copied from the files named above.
//
// SPDX-License-Identifier: MIT

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pthread_np.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <ps5platform/kernel.h>
#include <vulkan/vulkan.h>

#include "../../runtime/vk_require.h"

#ifndef XC2_PS5_BUILD_LABEL
#define XC2_PS5_BUILD_LABEL "XC2PS5-probe-dev"
#endif

// ---- the console's functions the SDK headers do not declare
int sceKernelSendNotificationRequest(int device, void *request, size_t size, int blocking);
int sceKernelUsleep(unsigned int microseconds);
int sceKernelGetPageTableStats(int *cpu_total, int *cpu_free, int *gpu_total, int *gpu_free);
int sceKernelGetCpumode(void);
int sceSystemServiceHideSplashScreen(void);
int sceSystemServiceLoadExec(const char *path, const char *const *argv);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);

// ---- XC2's guest address map (copied; see the file comment)
#define GiB (1ull << 30)
#define MiB (1ull << 20)
#define XC2_FIRST_BASE 0x7000000000ull         // recomp/layout.py FIRST_BASE: main, subsdk*, sdk follow
#define XC2_KERNEL_BASE 0x7010000000ull        // runtime/host.h RT_KERNEL_BASE
#define XC2_KERNEL_SIZE 0x10000000ull          //                RT_KERNEL_SIZE
#define XC2_HOSTFN_BASE 0x7020000000ull        //                RT_HOSTFN_BASE
#define XC2_HOSTFN_SIZE 0x100000ull            //                RT_HOSTFN_SIZE
#define XC2_LOW_SEARCH_FROM 0x100000000ull     // runtime/memory.c LOW_SEARCH_FROM
#define XC2_LOW_SIZE (6 * GiB)                 //                  LOW_SIZE: stacks and heap
#define XC2_STACK_OFF 0x10000000ull            //                  STACK_OFF
#define XC2_HEAP_OFF 0x30000000ull             //                  HEAP_OFF
#define XC2_ALIAS_SIZE (64 * GiB)              //                  ALIAS_SIZE
#define XC2_ALIAS_ALIGN (4 * GiB)              //                  ALIAS_ALIGN
// RADV's places on the console at PS5_Vulkan's Mesa pin (src/amd/vulkan/winsys/ps5/radv_ps5_platform.[ch]).
#define RADV_WINDOW_LO 0x200000000ull          // RADV_PS5_WINDOW_BASE, 4 GiB: 32-bit addressable buffers
#define RADV_WINDOW_HI 0x300000000ull
#define RADV_REGION_LO 0x4000000000ull         // RADV_PS5_REGION_BASE, 256 GiB: device memory, 2 MiB granules
#define RADV_REGION_HI 0x8000000000ull

#define UNIT (64 * 1024ull)                    // direct memory unit
#define NPAGE (16 * 1024ull)                   // native page
#define PROT_CPU_RW (PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE)
#define PROT_ALL_RW (PROT_CPU_RW | PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE)

// ---- the log
static char g_dir[256];
static char g_log_path[300];
static char g_crash_path[300];
static int g_failures;

static uint64_t g_tsc_hz;
static uint64_t now_ns(void) {
    uint64_t t = sceKernelReadTsc();
    return g_tsc_hz ? (uint64_t)((__uint128_t)t * 1000000000u / g_tsc_hz) : 0;
}

static void out_line(const char *path, const char *line, size_t n) {
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        (void)write(fd, line, n);
        close(fd);
    }
    (void)write(2, line, n);
}

__attribute__((format(printf, 1, 2))) static void say(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    if (g_log_path[0]) out_line(g_log_path, line, (size_t)n);
    else (void)write(2, line, (size_t)n);
}

#define CHECK(cond, ...)                                                                                              \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            g_failures++;                                                                                             \
            say("FAIL " __VA_ARGS__);                                                                                 \
        }                                                                                                             \
    } while (0)

struct notify_request {
    char reserved[45];
    char message[3075];
};

__attribute__((format(printf, 1, 2))) static void notify(const char *fmt, ...) {
    struct notify_request r;
    memset(&r, 0, sizeof r);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r.message, sizeof r.message, fmt, ap);
    va_end(ap);
    say("notification: %s", r.message);
    sceKernelSendNotificationRequest(0, &r, sizeof r, 0);
}

static int dir_writable(const char *dir) {
    char p[300];
    mkdir(dir, 0777);
    snprintf(p, sizeof p, "%s.write_test", dir);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return 0;
    int ok = write(fd, "1", 1) == 1;
    ok &= close(fd) == 0;
    unlink(p);
    return ok;
}

static void pick_dir(void) {
    static const char *const parents[] = {"/data/XC2/", "/download0/XC2/"};
    for (size_t i = 0; i < sizeof parents / sizeof *parents; i++) {
        mkdir(parents[i], 0777);
        snprintf(g_dir, sizeof g_dir, "%sprobe/", parents[i]);
        if (dir_writable(g_dir)) return;
    }
    g_dir[0] = 0;
}

static void page_tables(const char *when) {
    int ct = 0, cf = 0, gt = 0, gf = 0;
    int rc = sceKernelGetPageTableStats(&ct, &cf, &gt, &gf);
    size_t flex = 0;
    sceKernelAvailableFlexibleMemorySize(&flex);
    int64_t phys = 0;
    size_t dfree = 0;
    sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), UNIT, &phys, &dfree);
    if (rc == 0)
        say("mem [%s]: page tables cpu %d/%d free, gpu %d/%d free; direct largest free %llu MiB; flexible free %llu MiB",
            when, cf, ct, gf, gt, (unsigned long long)(dfree / MiB), (unsigned long long)(flex / MiB));
    else
        say("mem [%s]: sceKernelGetPageTableStats %#x; direct largest free %llu MiB; flexible free %llu MiB", when,
            (unsigned)rc, (unsigned long long)(dfree / MiB), (unsigned long long)(flex / MiB));
}

// ---- crash report
static void crash_line(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    if (g_crash_path[0]) out_line(g_crash_path, line, (size_t)n);
    if (g_log_path[0]) out_line(g_log_path, line, (size_t)n);
}

// ---- the write watch under test (section 4) shares the SIGSEGV handler with the crash report, as the port's will.
static volatile uintptr_t g_watch_lo, g_watch_hi;
static uint8_t *volatile g_watch_dirty;      // one byte per native page
static volatile uint64_t g_watch_faults;
static volatile long g_watch_first_err = -1;
static volatile int g_watch_first_code = -1;
static volatile uintptr_t g_watch_first_addr, g_watch_first_rip;
static volatile int g_watch_prot = PROT_CPU_RW;
// A fault expected by a test (section 3's touch of an unbacked page): the handler jumps back.
static __thread sigjmp_buf *t_expect_fault;
static __thread volatile uintptr_t t_expect_addr;

static void fault_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    uintptr_t a = (uintptr_t)si->si_addr;
    if (sig == SIGSEGV || sig == SIGBUS) {
        if (a >= g_watch_lo && a < g_watch_hi) {
            uintptr_t page = a & ~(NPAGE - 1);
            if (g_watch_faults == 0) {
                g_watch_first_err = (long)uc->uc_mcontext.mc_err;
                g_watch_first_code = si->si_code;
                g_watch_first_addr = a;
                g_watch_first_rip = (uintptr_t)uc->uc_mcontext.mc_rip;
            }
            g_watch_faults++;
            g_watch_dirty[(page - g_watch_lo) / NPAGE] = 1;
            if (sceKernelMprotect((void *)page, NPAGE, g_watch_prot) == 0) return;
        }
        if (t_expect_fault) {
            t_expect_addr = a;
            sigjmp_buf *j = t_expect_fault;
            t_expect_fault = NULL;
            siglongjmp(*j, 1);
        }
    }
    crash_line("XC2 probe crashed: signal %d, code %d, address %p", sig, si ? si->si_code : 0, si ? si->si_addr : NULL);
    crash_line("anchor say = %p", (void *)&say);
    crash_line("rip %#llx rsp %#llx rbp %#llx err %#llx", (unsigned long long)uc->uc_mcontext.mc_rip,
               (unsigned long long)uc->uc_mcontext.mc_rsp, (unsigned long long)uc->uc_mcontext.mc_rbp,
               (unsigned long long)uc->uc_mcontext.mc_err);
    uintptr_t sp = (uintptr_t)uc->uc_mcontext.mc_rsp, fp = (uintptr_t)uc->uc_mcontext.mc_rbp;
    for (int i = 1; i < 32 && fp && !(fp & 7) && fp >= sp && fp - sp < (64u << 20); i++) {
        const uintptr_t *slot = (const uintptr_t *)fp;
        if (!slot[1]) break;
        crash_line("frame %d %#llx", i, (unsigned long long)slot[1]);
        if (slot[0] <= fp) break;
        fp = slot[0];
    }
    crash_line("end");
    struct sigaction dfl = {.sa_handler = SIG_DFL};
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, NULL);
    raise(sig);
}

static void install_fault_handler(void) {
    static char alt[128 * 1024] __attribute__((aligned(16)));
    stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigemptyset(&sa.sa_mask);
    int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP};
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, NULL);
}

// ---- 1. the title
static int g_static_data = 1;

static void title_facts(void) {
    struct ps5_kernel_sw_version v = {.size = sizeof v};
    if (sceKernelGetSystemSwVersion(&v) == 0) say("firmware %.28s (%#x)", v.text, v.version);
    say("tsc %llu Hz; cpumode %d", (unsigned long long)g_tsc_hz, sceKernelGetCpumode());
    say("direct memory total %llu MiB", (unsigned long long)(sceKernelGetDirectMemorySize() / MiB));
    size_t flex_conf = 0;
    sceKernelConfiguredFlexibleMemorySize(&flex_conf);
    say("flexible memory configured %llu MiB", (unsigned long long)(flex_conf / MiB));
    page_tables("start");

    // The console refuses FreeBSD's 32-byte cpuset_t (ERANGE, mkw-pit-stop docs/ps5/ps5.md); try both sizes.
    uint64_t set16[2] = {0, 0};
    int rc16 = pthread_getaffinity_np(pthread_self(), sizeof set16, (cpuset_t *)(void *)set16);
    cpuset_t set32;
    CPU_ZERO(&set32);
    int rc32 = pthread_getaffinity_np(pthread_self(), sizeof set32, &set32);
    say("affinity: 16-byte set rc=%d mask=%#llx; %zu-byte set rc=%d", rc16, (unsigned long long)set16[0],
        sizeof set32, rc32);
    int prio = 0;
    struct sched_param sp;
    pthread_getschedparam(pthread_self(), &prio, &sp);
    say("main thread: policy %d priority %d; sysconf cpus %ld", prio, sp.sched_priority, sysconf(_SC_NPROCESSORS_ONLN));

    void *heap_small = malloc(64), *heap_big = malloc(64 * MiB);
    void *anon = mmap(NULL, 1 * MiB, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    int local = 0;
    say("where: code %p data %p malloc(64) %p malloc(64M) %p mmap(1M) %p stack %p", (void *)&title_facts,
        (void *)&g_static_data, heap_small, heap_big, anon, (void *)&local);
    free(heap_small);
    free(heap_big);
    if (anon != MAP_FAILED) munmap(anon, 1 * MiB);
}

// ---- 2. the guest address space
struct range {
    const char *name;
    uint64_t base, size;
};
static struct range g_mods = {"module window", XC2_FIRST_BASE, XC2_KERNEL_BASE - XC2_FIRST_BASE};
static struct range g_kernel = {"kernel region", XC2_KERNEL_BASE, XC2_KERNEL_SIZE};
static struct range g_hostfn = {"host-function window", XC2_HOSTFN_BASE, XC2_HOSTFN_SIZE};
static struct range g_low = {"stack and heap block", 0, XC2_LOW_SIZE};
static struct range g_alias = {"alias region", 0, XC2_ALIAS_SIZE};

static const char *where_is(uint64_t a, uint64_t n) {
    if (a < RADV_WINDOW_HI && a + n > RADV_WINDOW_LO) return " (overlaps RADV's 32-bit window)";
    if (a < RADV_REGION_HI && a + n > RADV_REGION_LO) return " (inside RADV's device-memory region)";
    return "";
}

// Reserves [at, at+n) only if it is free: the address is a hint, which the kernel takes only where nothing is
// mapped; anything else it chose is given back. (MAP_FIXED would replace what is there.)
static int reserve_exact(uint64_t at, uint64_t n, int32_t *rc_out) {
    void *p = (void *)(uintptr_t)at;
    int32_t rc = sceKernelReserveVirtualRange(&p, n, 0, UNIT);
    if (rc_out) *rc_out = rc;
    if (rc != 0) return 0;
    if ((uint64_t)(uintptr_t)p == at) return 1;
    sceKernelMunmap(p, n);
    if (rc_out) *rc_out = 1;   // placed elsewhere
    return 0;
}

static void reserve_report(const struct range *r, int ok, int32_t rc) {
    say("reserve %-22s [%#llx, %#llx) %llu MiB: %s%s", r->name, (unsigned long long)r->base,
        (unsigned long long)(r->base + r->size), (unsigned long long)(r->size / MiB),
        ok ? "ok" : rc == 1 ? "taken (kernel chose another address)" : "refused", where_is(r->base, r->size));
    if (!ok && rc != 1) say("  rc %#x", (unsigned)rc);
}

// Where can a range of each size go? Free probes, released at once.
static void survey(const char *when) {
    static const uint64_t hints[] = {0x100000000ull, 0x400000000ull, 0x800000000ull, 0x1000000000ull,
                                     0x2000000000ull, 0x4000000000ull, 0x7000000000ull, 0x8000000000ull};
    for (size_t i = 0; i < sizeof hints / sizeof *hints; i++) {
        uint64_t best = 0;
        for (uint64_t g = 64; g >= 1 && !best; g /= 2) {
            int32_t rc;
            if (reserve_exact(hints[i], g * GiB, &rc)) {
                best = g * GiB;
                sceKernelMunmap((void *)(uintptr_t)hints[i], best);
            }
        }
        say("survey [%s] at %#llx: largest free power-of-two up to 64 GiB = %llu GiB%s", when,
            (unsigned long long)hints[i], (unsigned long long)(best / GiB), where_is(hints[i], best ? best : 1));
    }
}

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

// As runtime/memory.c mem_init: the fixed window first, then the 6 GiB block searched from 4 GiB in 1 GiB steps,
// then the 64 GiB alias region 4 GiB-aligned above it, both below the module window.
static void reserve_guest(void) {
    int32_t rc;
    int ok = reserve_exact(g_mods.base, g_mods.size, &rc);
    reserve_report(&g_mods, ok, rc);
    CHECK(ok, "module window");
    ok = reserve_exact(g_kernel.base, g_kernel.size, &rc);
    reserve_report(&g_kernel, ok, rc);
    CHECK(ok, "kernel region");
    ok = reserve_exact(g_hostfn.base, g_hostfn.size, &rc);
    reserve_report(&g_hostfn, ok, rc);
    CHECK(ok, "host-function window");

    int tried = 0;
    for (uint64_t at = XC2_LOW_SEARCH_FROM; at + XC2_LOW_SIZE <= XC2_FIRST_BASE && !g_low.base; at += GiB, tried++)
        if (reserve_exact(at, XC2_LOW_SIZE, NULL)) g_low.base = at;
    say("stack and heap block: %d candidates tried", tried);
    reserve_report(&g_low, g_low.base != 0, 0);
    CHECK(g_low.base, "no 6 GiB stack and heap block");
    tried = 0;
    if (g_low.base)
        for (uint64_t at = align_up(g_low.base + XC2_LOW_SIZE, XC2_ALIAS_ALIGN);
             at + XC2_ALIAS_SIZE <= XC2_FIRST_BASE && !g_alias.base; at += XC2_ALIAS_ALIGN, tried++)
            if (reserve_exact(at, XC2_ALIAS_SIZE, NULL)) g_alias.base = at;
    say("alias region: %d candidates tried", tried);
    reserve_report(&g_alias, g_alias.base != 0, 0);
    CHECK(g_alias.base, "no 64 GiB alias region");
    page_tables("after reserving the guest");
}

// ---- 3. backing guest memory
struct backing {
    uint64_t va, bytes;
    int64_t phys;
};

// Direct memory mapped at a fixed address inside a reservation (the guest's commit).
static int back(struct backing *b, uint64_t va, uint64_t bytes, int prot) {
    b->va = va, b->bytes = bytes, b->phys = -1;
    int32_t rc = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), bytes, UNIT,
                                               PS5_KERNEL_DIRECT_TYPE_CPU, &b->phys);
    if (rc) {
        say("  allocate %llu MiB direct: %#x", (unsigned long long)(bytes / MiB), (unsigned)rc);
        return 0;
    }
    void *p = (void *)(uintptr_t)va;
    rc = sceKernelMapDirectMemory(&p, bytes, prot, PS5_KERNEL_MAP_FIXED, b->phys, UNIT);
    if (rc || (uint64_t)(uintptr_t)p != va) {
        say("  map %llu MiB at %#llx: rc %#x at %p", (unsigned long long)(bytes / MiB), (unsigned long long)va,
            (unsigned)rc, p);
        if (!rc) sceKernelMunmap(p, bytes);
        sceKernelReleaseDirectMemory(b->phys, bytes);
        b->phys = -1;
        return 0;
    }
    return 1;
}

// Gives the pages back and keeps the range reserved (the guest's decommit).
static void unback(struct backing *b) {
    if (b->phys < 0) return;
    void *p = (void *)(uintptr_t)b->va;
    int32_t rc = sceKernelReserveVirtualRange(&p, b->bytes, PS5_KERNEL_MAP_FIXED, UNIT);
    if (rc || (uint64_t)(uintptr_t)p != b->va) {
        say("  decommit by re-reserving %#llx: rc %#x at %p; unmapping instead", (unsigned long long)b->va, (unsigned)rc, p);
        sceKernelMunmap((void *)(uintptr_t)b->va, b->bytes);
    }
    sceKernelReleaseDirectMemory(b->phys, b->bytes);
    b->phys = -1;
}

static void touch(uint64_t va, uint64_t bytes) {
    for (uint64_t a = va; a < va + bytes; a += NPAGE) *(volatile uint8_t *)(uintptr_t)a = 1;
}

static struct backing g_work;   // 64 MiB at the start of the heap, kept for sections 4 and 6

static void backing_tests(void) {
    if (!g_low.base) return;
    // A read of a reserved, unbacked guest page: what the fault says (the guest's decommitted pages must read 0 or
    // fault in a way the runtime can tell apart).
    sigjmp_buf j;
    t_expect_fault = &j;
    if (!sigsetjmp(j, 1)) {
        volatile uint8_t v = *(volatile uint8_t *)(uintptr_t)(g_low.base + XC2_HEAP_OFF);
        t_expect_fault = NULL;
        say("read of a reserved, unbacked page returned %u (no fault)", v);
    } else {
        say("read of a reserved, unbacked page faulted at %#llx", (unsigned long long)t_expect_addr);
    }
    t_expect_fault = NULL;

    // One 64 KiB unit at the stack end and one at the heap start, CPU only.
    struct backing s, h;
    uint64_t t0 = now_ns();
    int ok_s = back(&s, g_low.base + XC2_STACK_OFF, UNIT, PROT_CPU_RW);
    uint64_t t1 = now_ns();
    int ok_h = back(&h, g_low.base + XC2_HEAP_OFF, UNIT, PROT_CPU_RW);
    say("back one 64 KiB unit: stack %s (%llu us), heap %s", ok_s ? "ok" : "failed",
        (unsigned long long)((t1 - t0) / 1000), ok_h ? "ok" : "failed");
    CHECK(ok_s && ok_h, "64 KiB backing in the stack and heap block");
    if (ok_s) {
        touch(s.va, s.bytes);
        unback(&s);
    }
    if (ok_h) {
        touch(h.va, h.bytes);
        uint32_t first = *(volatile uint32_t *)(uintptr_t)h.va;
        unback(&h);
        CHECK(back(&h, g_low.base + XC2_HEAP_OFF, UNIT, PROT_CPU_RW), "back again after decommit");
        if (h.phys >= 0) {
            say("after decommit and commit the first word reads %#x (was %#x; the guest wants 0)",
                *(volatile uint32_t *)(uintptr_t)h.va, first);
            unback(&h);
        }
    }
    // Also in the alias region and at the module and kernel bases.
    struct range *more[] = {&g_alias, &g_mods, &g_kernel};
    for (size_t i = 0; i < 3; i++) {
        if (!more[i]->base) continue;
        struct backing b;
        int ok = back(&b, more[i]->base, UNIT, PROT_CPU_RW);
        say("back one 64 KiB unit at the %s base: %s", more[i]->name, ok ? "ok" : "failed");
        CHECK(ok, "backing at the %s", more[i]->name);
        if (ok) {
            touch(b.va, b.bytes);
            unback(&b);
        }
    }

    // How much: 256 MiB steps across the heap until the block is full or the kernel refuses.
    page_tables("before the commit test");
    struct backing *steps = calloc(64, sizeof *steps);
    int n = 0;
    uint64_t heap_room = XC2_LOW_SIZE - XC2_HEAP_OFF, step = 256 * MiB;
    t0 = now_ns();
    while (n < 64 && (uint64_t)(n + 1) * step <= heap_room) {
        if (!back(&steps[n], g_low.base + XC2_HEAP_OFF + (uint64_t)n * step, step, PROT_CPU_RW)) break;
        touch(steps[n].va, steps[n].bytes);
        n++;
        if (n % 4 == 0) page_tables("committing");
    }
    t1 = now_ns();
    say("committed and touched %d x 256 MiB = %llu MiB in the heap (%llu ms)", n,
        (unsigned long long)((uint64_t)n * step / MiB), (unsigned long long)((t1 - t0) / 1000000));
    page_tables("at the most committed");
    for (int i = n - 1; i >= 0; i--) unback(&steps[i]);
    free(steps);
    page_tables("after releasing");

    // The working area for the write watch and the Vulkan import, CPU and GPU access, at the heap start.
    if (!back(&g_work, g_low.base + XC2_HEAP_OFF, 64 * MiB, PROT_ALL_RW)) {
        say("CPU+GPU backing refused; trying CPU only");
        CHECK(back(&g_work, g_low.base + XC2_HEAP_OFF, 64 * MiB, PROT_CPU_RW), "64 MiB working area");
        g_watch_prot = PROT_CPU_RW;
    } else {
        g_watch_prot = PROT_ALL_RW;
        say("working area: 64 MiB at %#llx, CPU and GPU read/write", (unsigned long long)g_work.va);
    }
}

// ---- 4. the write watch
static void write_watch_tests(void) {
    if (g_work.phys < 0) return;
    const uint64_t pages = g_work.bytes / NPAGE;
    g_watch_dirty = calloc(pages, 1);
    int ro = g_watch_prot & ~(PS5_KERNEL_PROT_CPU_WRITE | PS5_KERNEL_PROT_GPU_WRITE);
    ro |= g_watch_prot & PS5_KERNEL_PROT_GPU_WRITE;   // the GPU keeps writing: only the CPU is watched

    // mprotect: one page, then the whole area, each 200 times.
    uint64_t t0 = now_ns();
    for (int i = 0; i < 200; i++) {
        sceKernelMprotect((void *)(uintptr_t)g_work.va, NPAGE, ro);
        sceKernelMprotect((void *)(uintptr_t)g_work.va, NPAGE, g_watch_prot);
    }
    uint64_t t1 = now_ns();
    for (int i = 0; i < 100; i++) {
        sceKernelMprotect((void *)(uintptr_t)g_work.va, g_work.bytes, ro);
        sceKernelMprotect((void *)(uintptr_t)g_work.va, g_work.bytes, g_watch_prot);
    }
    uint64_t t2 = now_ns();
    say("mprotect: one 16 KiB page %.1f us a call; 64 MiB %.1f us a call", (double)(t1 - t0) / 400 / 1000,
        (double)(t2 - t1) / 200 / 1000);
    // The GPU bits survive a CPU-only change? (RADV's host import needs them.)
    void *qs, *qe;
    uint32_t qp = 0;
    sceKernelMprotect((void *)(uintptr_t)g_work.va, NPAGE, ro);
    int32_t qrc = sceKernelQueryMemoryProtection((void *)(uintptr_t)g_work.va, &qs, &qe, &qp);
    say("protection after arming: rc %#x prot %#x (asked %#x)", (unsigned)qrc, qp, ro);
    sceKernelMprotect((void *)(uintptr_t)g_work.va, NPAGE, g_watch_prot);

    // Arm every page, write one byte in each, count the faults.
    g_watch_lo = g_work.va, g_watch_hi = g_work.va + g_work.bytes;
    g_watch_faults = 0;
    int32_t arm_rc = sceKernelMprotect((void *)(uintptr_t)g_work.va, g_work.bytes, ro);
    say("arm 64 MiB read-only (prot %#x): rc %#x", ro, (unsigned)arm_rc);
    t0 = now_ns();
    for (uint64_t p = 0; p < pages; p++) *(volatile uint8_t *)(uintptr_t)(g_work.va + p * NPAGE + 123) = 7;
    t1 = now_ns();
    uint64_t dirty = 0;
    for (uint64_t p = 0; p < pages; p++) dirty += g_watch_dirty[p];
    say("write faults: %llu faults, %llu pages marked, %.2f us a fault (write, mprotect, return)",
        (unsigned long long)g_watch_faults, (unsigned long long)dirty,
        g_watch_faults ? (double)(t1 - t0) / (double)g_watch_faults / 1000 : 0.0);
    say("first fault: mc_err %#lx (bit 1 = write), si_code %d, si_addr %#llx (written %#llx), rip %#llx",
        g_watch_first_err, g_watch_first_code, (unsigned long long)g_watch_first_addr,
        (unsigned long long)(g_work.va + 123), (unsigned long long)g_watch_first_rip);
    CHECK(g_watch_faults == pages && dirty == pages, "write watch counted %llu of %llu pages",
          (unsigned long long)dirty, (unsigned long long)pages);
    // A second pass: no faults now.
    uint64_t before = g_watch_faults;
    for (uint64_t p = 0; p < pages; p++) *(volatile uint8_t *)(uintptr_t)(g_work.va + p * NPAGE + 7) = 1;
    say("second pass over unarmed pages: %llu faults", (unsigned long long)(g_watch_faults - before));

    // The kernel writing into an armed page (read(2) into it): does it fault into us, or fail with EFAULT?
    memset(g_watch_dirty, 0, pages);
    sceKernelMprotect((void *)(uintptr_t)g_work.va, NPAGE, ro);
    before = g_watch_faults;
    int fd = open(g_log_path, O_RDONLY);
    errno = 0;
    ssize_t got = fd >= 0 ? read(fd, (void *)(uintptr_t)g_work.va, 512) : -2;
    int err = errno;
    if (fd >= 0) close(fd);
    say("read(2) into an armed page: returned %zd errno %d, faults taken %llu", got, err,
        (unsigned long long)(g_watch_faults - before));
    sceKernelMprotect((void *)(uintptr_t)g_work.va, g_work.bytes, g_watch_prot);
    g_watch_lo = g_watch_hi = 0;
}

// ---- 5. threads: interruption and fibers
static volatile int g_spin_stop, g_sig_seen, g_redirected;
static volatile uint64_t g_spin_count;
static volatile uintptr_t g_sig_rip;
static volatile uint64_t g_sig_at_ns;
static volatile int g_redirect;

static void landing(void) {
    g_redirected = 1;
    while (!g_spin_stop) __builtin_ia32_pause();
    pthread_exit(NULL);
}

static void intr_handler(int sig, siginfo_t *si, void *ctx) {
    (void)sig, (void)si;
    ucontext_t *uc = ctx;
    g_sig_rip = (uintptr_t)uc->uc_mcontext.mc_rip;
    g_sig_at_ns = now_ns();
    if (g_redirect) {
        // As kernel.c does through plat_intr_resume: the thread continues somewhere else. A fresh, aligned spot
        // below the red zone, with a return address pushed as a call would.
        uintptr_t sp = ((uintptr_t)uc->uc_mcontext.mc_rsp - 256) & ~(uintptr_t)15;
        sp -= 8;
        *(uintptr_t *)sp = 0;
        uc->uc_mcontext.mc_rsp = sp;
        uc->uc_mcontext.mc_rip = (uintptr_t)&landing;
    }
    g_sig_seen = 1;
}

static void *spin_pure(void *arg) {
    (void)arg;
    while (!g_spin_stop) g_spin_count++;
    return NULL;
}

static void *spin_syscalls(void *arg) {
    (void)arg;
    while (!g_spin_stop) {
        g_spin_count++;
        if ((g_spin_count & 1023) == 0) (void)getpid();
    }
    return NULL;
}

static void *spin_yield(void *arg) {
    (void)arg;
    while (!g_spin_stop) {
        g_spin_count++;
        sched_yield();
    }
    return NULL;
}

static void signal_case(const char *name, void *(*fn)(void *), int redirect) {
    g_spin_stop = 0, g_sig_seen = 0, g_redirected = 0, g_spin_count = 0, g_sig_rip = 0, g_redirect = redirect;
    pthread_t t;
    if (pthread_create(&t, NULL, fn, NULL)) {
        say("signals [%s]: pthread_create failed", name);
        return;
    }
    while (g_spin_count < 1000000) __builtin_ia32_pause();
    uint64_t t0 = now_ns();
    int rc = pthread_kill(t, SIGUSR1);
    while (!g_sig_seen && now_ns() - t0 < 2000000000ull) __builtin_ia32_pause();
    uint64_t lat = g_sig_seen ? g_sig_at_ns - t0 : 0;
    if (redirect && g_sig_seen) {
        uint64_t t1 = now_ns();
        while (!g_redirected && now_ns() - t1 < 1000000000ull) __builtin_ia32_pause();
    }
    say("signals [%s%s]: pthread_kill rc %d; %s after %llu us; rip %#llx (spin_pure %p)%s", name,
        redirect ? ", redirect" : "", rc, g_sig_seen ? "delivered" : "NOT delivered within 2 s",
        (unsigned long long)(lat / 1000), (unsigned long long)g_sig_rip, (void *)&spin_pure,
        redirect ? (g_redirected ? "; the thread ran at the new rip" : "; the thread did not reach the new rip") : "");
    g_spin_stop = 1;
    pthread_join(t, NULL);   // a signal never delivered is still pending: it runs as the thread enters the kernel
}

// The fiber switch of runtime/platform/linux.c (plat_fiber_swap, plat_fiber_entry), copied with its layout.
void probe_fiber_swap(void **save, void *load);
void probe_fiber_entry(void);
__asm__(".text\n.globl probe_fiber_swap\n.type probe_fiber_swap, @function\n.p2align 4\nprobe_fiber_swap:\n"
        "    pushq %rbp\n    pushq %rbx\n    pushq %r12\n    pushq %r13\n    pushq %r14\n    pushq %r15\n"
        "    subq $16, %rsp\n    stmxcsr 8(%rsp)\n    fnstcw (%rsp)\n    movq %rsp, (%rdi)\n    movq %rsi, %rsp\n"
        "    fldcw (%rsp)\n    ldmxcsr 8(%rsp)\n    addq $16, %rsp\n"
        "    popq %r15\n    popq %r14\n    popq %r13\n    popq %r12\n    popq %rbx\n    popq %rbp\n    ret\n"
        ".size probe_fiber_swap, .-probe_fiber_swap\n"
        ".globl probe_fiber_entry\n.type probe_fiber_entry, @function\n.p2align 4\nprobe_fiber_entry:\n"
        "    movq %r13, %rdi\n    callq *%r12\n    ud2\n.size probe_fiber_entry, .-probe_fiber_entry\n");

static void *g_main_sp, *g_fiber_sp;
static int g_fiber_rounds;
static int g_fiber_misaligned;
static void fiber_fn(void *arg) {
    (void)arg;
    // At entry the stack pointer is 8 below a 16-byte boundary (the call pushed the return address).
    if (((uintptr_t)__builtin_frame_address(0) & 15) != 0) g_fiber_misaligned = 1;
    for (;;) {
        g_fiber_rounds++;
        probe_fiber_swap(&g_fiber_sp, g_main_sp);
    }
}

static void fiber_test(void) {
    size_t size = 256 * 1024;
    uint8_t *stack = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (stack == MAP_FAILED) {
        say("fibers: no stack");
        g_failures++;
        return;
    }
    // As linux.c plat_fiber_new, word for word: fiber_entry starts with the stack pointer 16-aligned, so fn enters
    // as the ABI says.
    uint64_t *top = (uint64_t *)(((uintptr_t)stack + size) & ~(uintptr_t)15);
    uint64_t *sp = top - 11;   // fpu state (2 words), r15, r14, r13, r12, rbx, rbp, return address, 2 words of padding
    sp[0] = 0x037f;
    sp[1] = 0x1f80;
    sp[2] = sp[3] = 0;
    sp[4] = 0;                                        // r13: arg
    sp[5] = (uint64_t)(uintptr_t)&fiber_fn;           // r12
    sp[6] = sp[7] = 0;
    sp[8] = (uint64_t)(uintptr_t)&probe_fiber_entry;
    sp[9] = sp[10] = 0;
    g_fiber_sp = sp;
    uint64_t t0 = now_ns();
    for (int i = 0; i < 100000; i++) probe_fiber_swap(&g_main_sp, g_fiber_sp);
    uint64_t t1 = now_ns();
    say("fibers: %d round trips, %.1f ns each, stack %s", g_fiber_rounds, (double)(t1 - t0) / 100000,
        g_fiber_misaligned ? "MISALIGNED" : "aligned");
    CHECK(!g_fiber_misaligned, "fiber stack alignment");
    CHECK(g_fiber_rounds == 100000, "fiber rounds %d", g_fiber_rounds);
    munmap(stack, size);
}

static void thread_tests(void) {
    struct sigaction sa = {.sa_sigaction = intr_handler, .sa_flags = SA_SIGINFO | SA_RESTART};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    signal_case("a thread spinning in user code", spin_pure, 0);
    signal_case("a thread with a system call every 1024 rounds", spin_syscalls, 0);
    signal_case("a thread yielding every round", spin_yield, 0);
    signal_case("a thread with a system call every 1024 rounds", spin_syscalls, 1);
    fiber_test();
    // CPUs a thread may be put on, one at a time, with the 16-byte set.
    uint64_t ok = 0;
    for (int c = 0; c < 16; c++) {
        uint64_t set[2] = {1ull << c, 0};
        if (pthread_setaffinity_np(pthread_self(), sizeof set, (cpuset_t *)(void *)set) == 0) ok |= 1ull << c;
    }
    uint64_t all[2] = {0x1fff, 0};
    pthread_setaffinity_np(pthread_self(), sizeof all, (cpuset_t *)(void *)all);
    say("affinity: single CPUs accepted %#llx", (unsigned long long)ok);
}

// ---- 6. Vulkan
#define VK_FN(name) PFN_##name name = (PFN_##name)vk_icdGetInstanceProcAddr(inst, #name)

static const char *const g_optional_ext[] = {
    VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME,
    VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME,
    VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME,
    VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,
    VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
    VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME,
    VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME, VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME,
    VK_EXT_DEVICE_FAULT_EXTENSION_NAME, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME,
    VK_AMD_BUFFER_MARKER_EXTENSION_NAME, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME,
    VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME,
    VK_EXT_SHADER_FLOAT8_EXTENSION_NAME,
};

static void vk_tests(void) {
    VkResult r;
    VkInstance inst = VK_NULL_HANDLE;
    PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)vk_icdGetInstanceProcAddr(NULL, "vkCreateInstance");
    if (!vkCreateInstance) {
        say("vulkan: no vkCreateInstance");
        g_failures++;
        return;
    }
    const char *iext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "XC2 PS5 probe",
                             .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                                .enabledExtensionCount = 2, .ppEnabledExtensionNames = iext};
    uint64_t t0 = now_ns();
    r = vkCreateInstance(&ici, NULL, &inst);
    say("vulkan: vkCreateInstance %d (%llu ms)", r, (unsigned long long)((now_ns() - t0) / 1000000));
    if (r) {
        g_failures++;
        return;
    }
    page_tables("after vkCreateInstance");
    VK_FN(vkEnumeratePhysicalDevices);
    VK_FN(vkGetPhysicalDeviceProperties);
    VK_FN(vkGetPhysicalDeviceProperties2);
    VK_FN(vkEnumerateDeviceExtensionProperties);
    VK_FN(vkGetPhysicalDeviceFeatures2);
    VK_FN(vkGetPhysicalDeviceQueueFamilyProperties);
    VK_FN(vkGetPhysicalDeviceMemoryProperties);
    VK_FN(vkCreateDevice);
    VK_FN(vkGetDeviceProcAddr);
    uint32_t n = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    r = vkEnumeratePhysicalDevices(inst, &n, &pd);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n) {
        say("vulkan: no physical device (%d)", r);
        g_failures++;
        return;
    }
    VkPhysicalDeviceDriverProperties drv = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT hostp = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT, .pNext = &drv};
    VkPhysicalDeviceVulkan12Properties p12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES,
                                              .pNext = &hostp};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12};
    vkGetPhysicalDeviceProperties2(pd, &p2);
    const VkPhysicalDeviceProperties *p = &p2.properties;
    say("vulkan: %s, api %u.%u.%u, driver %s %s, conformance %u.%u.%u.%u, type %d", p->deviceName,
        VK_API_VERSION_MAJOR(p->apiVersion), VK_API_VERSION_MINOR(p->apiVersion), VK_API_VERSION_PATCH(p->apiVersion),
        drv.driverName, drv.driverInfo, drv.conformanceVersion.major, drv.conformanceVersion.minor,
        drv.conformanceVersion.subminor, drv.conformanceVersion.patch, (int)p->deviceType);
    say("vulkan limits: maxImageDimension2D %u, maxPerStageDescriptorSamplers %u, maxDescriptorSetSampledImages %u, "
        "maxPerStageDescriptorUpdateAfterBindSampledImages %u, maxStorageBufferRange %u, minStorageBufferOffsetAlignment "
        "%llu, maxPushConstantsSize %u, timestampPeriod %.3f",
        p->limits.maxImageDimension2D, p->limits.maxPerStageDescriptorSamplers, p->limits.maxDescriptorSetSampledImages,
        p12.maxPerStageDescriptorUpdateAfterBindSampledImages, p->limits.maxStorageBufferRange,
        (unsigned long long)p->limits.minStorageBufferOffsetAlignment, p->limits.maxPushConstantsSize,
        p->limits.timestampPeriod);
    say("vulkan: minImportedHostPointerAlignment %llu", (unsigned long long)hostp.minImportedHostPointerAlignment);

    // runtime/vk_require.h, as the game judges a device.
    VkRequireProcs procs = {vkGetPhysicalDeviceProperties, vkEnumerateDeviceExtensionProperties,
                            vkGetPhysicalDeviceFeatures2, vkGetPhysicalDeviceQueueFamilyProperties};
    VkRequireResult req;
    vk_require_check(&procs, pd, &req);
    say("vk_require: usable %d, host_import %d, missing %d", req.usable, req.host_import, req.n_missing);
    for (int i = 0; i < req.n_missing && i < VK_REQUIRE_MISSING_MAX; i++) say("  missing: %s", req.missing[i]);
    CHECK(req.usable, "the device does not meet runtime/vk_require.h");

    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *e = calloc(ne ? ne : 1, sizeof *e);
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, e);
    for (size_t i = 0; i < sizeof g_optional_ext / sizeof *g_optional_ext; i++)
        say("  optional %-45s %s", g_optional_ext[i], vk_require_has(e, ne, g_optional_ext[i]) ? "yes" : "no");
    say("device extensions (%u):", ne);
    for (uint32_t i = 0; i < ne; i += 4) {
        char line[512];
        int at = 0;
        for (uint32_t k = i; k < ne && k < i + 4; k++)
            at += snprintf(line + at, sizeof line - (size_t)at, " %s", e[k].extensionName);
        say(" %s", line);
    }
    // Feature details worth knowing beyond the required ones.
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .pNext = &f13};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    say("features: textureCompressionASTC_LDR %u, BC %u, ETC2 %u, shaderFloat64 %u, shaderInt16 %u, "
        "descriptorIndexing %u, runtimeDescriptorArray %u, descriptorBindingPartiallyBound %u, "
        "bufferDeviceAddress %u, shaderFloat16 %u, multiDrawIndirect %u, depthClamp %u, fillModeNonSolid %u, "
        "wideLines %u, logicOp %u, dualSrcBlend %u, sampleRateShading %u, vertexPipelineStoresAndAtomics %u",
        f2.features.textureCompressionASTC_LDR, f2.features.textureCompressionBC, f2.features.textureCompressionETC2,
        f2.features.shaderFloat64, f2.features.shaderInt16, f12.descriptorIndexing, f12.runtimeDescriptorArray,
        f12.descriptorBindingPartiallyBound, f12.bufferDeviceAddress, f12.shaderFloat16, f2.features.multiDrawIndirect,
        f2.features.depthClamp, f2.features.fillModeNonSolid, f2.features.wideLines, f2.features.logicOp,
        f2.features.dualSrcBlend, f2.features.sampleRateShading, f2.features.vertexPipelineStoresAndAtomics);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
        say("memory heap %u: %llu MiB flags %#x", i, (unsigned long long)(mp.memoryHeaps[i].size / MiB),
            mp.memoryHeaps[i].flags);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        say("memory type %u: heap %u flags %#x", i, mp.memoryTypes[i].heapIndex, mp.memoryTypes[i].propertyFlags);

    // A device with the required extensions, external memory host and the swapchain.
    int has_host = vk_require_has(e, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    const char *dext[8];
    uint32_t nd = 0;
    for (int i = 0; i < VK_REQUIRE_EXT_COUNT; i++)
        if (vk_require_has(e, ne, vk_require_ext[i])) dext[nd++] = vk_require_ext[i];
    if (has_host) dext[nd++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    free(e);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties qf[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    uint32_t qfam = 0;
    for (uint32_t i = 0; i < nq; i++) {
        say("queue family %u: flags %#x count %u", i, qf[i].queueFlags, qf[i].queueCount);
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !qfam) qfam = i;
    }
    float prio = 1;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qfam,
                                   .queueCount = 1, .pQueuePriorities = &prio};
    VkPhysicalDeviceVulkan13Features e13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE};
    VkPhysicalDeviceVulkan12Features e12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .pNext = &e13, .timelineSemaphore = VK_TRUE};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &e12, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = nd, .ppEnabledExtensionNames = dext};
    VkDevice dev = VK_NULL_HANDLE;
    t0 = now_ns();
    r = vkCreateDevice(pd, &dci, NULL, &dev);
    say("vulkan: vkCreateDevice %d (%llu ms)", r, (unsigned long long)((now_ns() - t0) / 1000000));
    if (r) {
        g_failures++;
        return;
    }
    page_tables("after vkCreateDevice");
#define VKD(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    VKD(vkAllocateMemory);
    VKD(vkFreeMemory);
    VKD(vkMapMemory);
    VKD(vkGetMemoryHostPointerPropertiesEXT);
    VKD(vkCreateBuffer);
    VKD(vkBindBufferMemory);
    VKD(vkDestroyBuffer);
    VKD(vkGetDeviceQueue);
    VKD(vkCreateCommandPool);
    VKD(vkAllocateCommandBuffers);
    VKD(vkBeginCommandBuffer);
    VKD(vkEndCommandBuffer);
    VKD(vkCmdFillBuffer);
    VKD(vkQueueSubmit);
    VKD(vkCmdPipelineBarrier);
    VKD(vkCmdClearColorImage);
    VKD(vkCreateSwapchainKHR);
    VKD(vkGetSwapchainImagesKHR);
    VKD(vkAcquireNextImageKHR);
    VKD(vkQueuePresentKHR);
    VKD(vkCreateSemaphore);
    VKD(vkCreateFence);
    VKD(vkWaitForFences);
    VKD(vkResetFences);
    VKD(vkResetCommandBuffer);
    VkQueue q;
    vkGetDeviceQueue(dev, qfam, 0, &q);

    // Where RADV's own memory lands: eight 256 MiB device-local allocations.
    VkDeviceMemory big[8] = {0};
    uint32_t dl_type = 0;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) ==
            (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            dl_type = i;
            break;
        }
    for (int i = 0; i < 8; i++) {
        VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 256 * MiB,
                                    .memoryTypeIndex = dl_type};
        r = vkAllocateMemory(dev, &mai, NULL, &big[i]);
        void *m = NULL;
        if (!r) vkMapMemory(dev, big[i], 0, VK_WHOLE_SIZE, 0, &m);
        say("RADV allocation %d (256 MiB, type %u): %d, mapped at %p%s", i, dl_type, r, m,
            where_is((uint64_t)(uintptr_t)m, 256 * MiB));
        if (m) {
            uint64_t a = (uint64_t)(uintptr_t)m;
            struct range *gr[] = {&g_mods, &g_kernel, &g_hostfn, &g_low, &g_alias};
            for (int k = 0; k < 5; k++)
                if (gr[k]->base && a < gr[k]->base + gr[k]->size && a + 256 * MiB > gr[k]->base) {
                    say("  OVERLAPS the guest's %s", gr[k]->name);
                    g_failures++;
                }
        }
    }
    page_tables("after 2 GiB of RADV allocations");
    for (int i = 0; i < 8; i++)
        if (big[i]) vkFreeMemory(dev, big[i], NULL);

    VkCommandPool pool;
    VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfam};
    vkCreateCommandPool(dev, &cpi, NULL, &pool);
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    vkAllocateCommandBuffers(dev, &cai, &cb);
    VkFence fence;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(dev, &fci, NULL, &fence);

    // Guest memory imported as a host pointer, the GPU filling it, the CPU reading it back at the same address.
    if (has_host && g_work.phys >= 0 && vkGetMemoryHostPointerPropertiesEXT) {
        void *gp = (void *)(uintptr_t)g_work.va;
        VkMemoryHostPointerPropertiesEXT hpp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        r = vkGetMemoryHostPointerPropertiesEXT(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, gp, &hpp);
        say("host pointer %p: properties %d, memoryTypeBits %#x", gp, r, hpp.memoryTypeBits);
        uint32_t ti = 0;
        while (ti < 32 && !(hpp.memoryTypeBits & (1u << ti))) ti++;
        VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                .pHostPointer = gp};
        VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
                                    .allocationSize = 16 * MiB, .memoryTypeIndex = ti};
        VkDeviceMemory gm = VK_NULL_HANDLE;
        r = ti < 32 ? vkAllocateMemory(dev, &mai, NULL, &gm) : VK_ERROR_INVALID_EXTERNAL_HANDLE;
        say("import 16 MiB of guest memory at %p (type %u): %d", gp, ti, r);
        CHECK(r == VK_SUCCESS, "host pointer import of guest memory");
        if (!r) {
            VkExternalMemoryBufferCreateInfo ebi = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                                    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
            VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ebi, .size = 16 * MiB,
                                      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
            VkBuffer buf;
            vkCreateBuffer(dev, &bci, NULL, &buf);
            vkBindBufferMemory(dev, buf, gm, 0);
            memset(gp, 0, 16 * MiB);
            VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            vkBeginCommandBuffer(cb, &bi);
            vkCmdFillBuffer(cb, buf, 4 * MiB, 4 * MiB, 0xc2c2c2c2u);
            VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                  .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0,
                                 NULL);
            vkEndCommandBuffer(cb);
            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
            vkQueueSubmit(q, 1, &si, fence);
            vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull);
            vkResetFences(dev, 1, &fence);
            const uint32_t *w = gp;
            uint64_t good = 0, bad = 0;
            for (uint64_t i = 0; i < 16 * MiB / 4; i++) {
                uint32_t want = (i >= MiB && i < 2 * MiB) ? 0xc2c2c2c2u : 0;
                if (w[i] == want) good++;
                else bad++;
            }
            say("GPU fill of imported guest memory, read by the CPU at the guest address: %llu words right, %llu wrong",
                (unsigned long long)good, (unsigned long long)bad);
            CHECK(bad == 0, "GPU writes into imported guest memory");
            // The CPU write watch on imported memory: arm the area, let the GPU write, then the CPU.
            vkDestroyBuffer(dev, buf, NULL);
            vkFreeMemory(dev, gm, NULL);
            vkResetCommandBuffer(cb, 0);
        }
    } else {
        say("host pointer import skipped (extension %d, working area %d)", has_host, g_work.phys >= 0);
    }

    // The display: surface capabilities, XC2's swapchain usage, and a few seconds of frames.
    VK_FN(vkGetPhysicalDeviceDisplayPropertiesKHR);
    VK_FN(vkGetDisplayModePropertiesKHR);
    VK_FN(vkCreateDisplayPlaneSurfaceKHR);
    VK_FN(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    VK_FN(vkGetPhysicalDeviceSurfaceFormatsKHR);
    VK_FN(vkGetPhysicalDeviceSurfacePresentModesKHR);
    uint32_t ndisp = 1;
    VkDisplayPropertiesKHR disp;
    r = vkGetPhysicalDeviceDisplayPropertiesKHR(pd, &ndisp, &disp);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !ndisp) {
        say("display: none (%d)", r);
        g_failures++;
        return;
    }
    uint32_t nm = 0;
    vkGetDisplayModePropertiesKHR(pd, disp.display, &nm, NULL);
    VkDisplayModePropertiesKHR modes[32];
    if (nm > 32) nm = 32;
    vkGetDisplayModePropertiesKHR(pd, disp.display, &nm, modes);
    uint32_t best = 0;
    for (uint32_t i = 0; i < nm; i++) {
        say("display mode %u: %ux%u @ %.2f Hz", i, modes[i].parameters.visibleRegion.width,
            modes[i].parameters.visibleRegion.height, modes[i].parameters.refreshRate / 1000.0);
        if (modes[i].parameters.visibleRegion.width * modes[i].parameters.visibleRegion.height >
            modes[best].parameters.visibleRegion.width * modes[best].parameters.visibleRegion.height)
            best = i;
    }
    VkDisplaySurfaceCreateInfoKHR dsi = {.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR,
                                         .displayMode = modes[best].displayMode,
                                         .transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                         .globalAlpha = 1.0f,
                                         .alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR,
                                         .imageExtent = modes[best].parameters.visibleRegion};
    VkSurfaceKHR surf;
    r = vkCreateDisplayPlaneSurfaceKHR(inst, &dsi, NULL, &surf);
    say("display surface %ux%u: %d", dsi.imageExtent.width, dsi.imageExtent.height, r);
    if (r) {
        g_failures++;
        return;
    }
    VkSurfaceCapabilitiesKHR sc;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &sc);
    say("surface: images %u..%u, supportedUsageFlags %#x (TRANSFER_SRC %d, TRANSFER_DST %d, COLOR %d, STORAGE %d)",
        sc.minImageCount, sc.maxImageCount, sc.supportedUsageFlags,
        !!(sc.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT),
        !!(sc.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT),
        !!(sc.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
        !!(sc.supportedUsageFlags & VK_IMAGE_USAGE_STORAGE_BIT));
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nf, NULL);
    VkSurfaceFormatKHR fmts[32];
    if (nf > 32) nf = 32;
    vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nf, fmts);
    for (uint32_t i = 0; i < nf; i++) say("surface format %u: format %d colorspace %d", i, fmts[i].format, fmts[i].colorSpace);
    uint32_t npm = 0;
    VkPresentModeKHR pms[8];
    vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surf, &npm, NULL);
    if (npm > 8) npm = 8;
    vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surf, &npm, pms);
    for (uint32_t i = 0; i < npm; i++) say("present mode %u: %d", i, pms[i]);

    // runtime/gfx_present.c asks for TRANSFER_DST | TRANSFER_SRC | COLOR_ATTACHMENT; take what the surface allows.
    VkImageUsageFlags want = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkImageUsageFlags use = want & sc.supportedUsageFlags;
    if (use != want) say("swapchain: XC2's usage %#x is not all supported; using %#x", want, use);
    VkSwapchainCreateInfoKHR sci = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surf,
                                    .minImageCount = sc.minImageCount < 3 && (sc.maxImageCount == 0 || sc.maxImageCount >= 3) ? 3 : sc.minImageCount,
                                    .imageFormat = fmts[0].format, .imageColorSpace = fmts[0].colorSpace,
                                    .imageExtent = sc.currentExtent.width != UINT32_MAX ? sc.currentExtent : dsi.imageExtent,
                                    .imageArrayLayers = 1, .imageUsage = use,
                                    .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                    .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                    .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                                    .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE};
    VkSwapchainKHR sw;
    r = vkCreateSwapchainKHR(dev, &sci, NULL, &sw);
    say("swapchain %ux%u, %u images, usage %#x: %d", sci.imageExtent.width, sci.imageExtent.height, sci.minImageCount,
        use, r);
    if (r) {
        g_failures++;
        return;
    }
    page_tables("after the swapchain");
    uint32_t ni = 0;
    vkGetSwapchainImagesKHR(dev, sw, &ni, NULL);
    VkImage imgs[8];
    if (ni > 8) ni = 8;
    vkGetSwapchainImagesKHR(dev, sw, &ni, imgs);
    VkSemaphore acq;
    VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(dev, &sem, NULL, &acq);
    VkSemaphore done[8];
    for (uint32_t i = 0; i < ni; i++) vkCreateSemaphore(dev, &sem, NULL, &done[i]);
    if (!(use & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        say("present test skipped: no TRANSFER_DST to clear with");
        return;
    }
    uint64_t start = now_ns(), last = start, worst = 0;
    int frames = 0;
    while (now_ns() - start < 5000000000ull) {
        uint32_t idx;
        r = vkAcquireNextImageKHR(dev, sw, 1000000000ull, acq, VK_NULL_HANDLE, &idx);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            say("acquire: %d", r);
            g_failures++;
            break;
        }
        float t = (float)((now_ns() - start) / 1e9);
        VkClearColorValue c = {.float32 = {0.05f, 0.25f + 0.2f * (t / 5), 0.5f, 1}};
        VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                       .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkResetCommandBuffer(cb, 0);
        vkBeginCommandBuffer(cb, &bi);
        VkImageMemoryBarrier b1 = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = imgs[idx], .subresourceRange = sr};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
        vkCmdClearColorImage(cb, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &sr);
        VkImageMemoryBarrier b2 = b1;
        b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, b2.dstAccessMask = 0;
        b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b2);
        vkEndCommandBuffer(cb);
        VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acq,
                           .pWaitDstStageMask = &ws, .commandBufferCount = 1, .pCommandBuffers = &cb,
                           .signalSemaphoreCount = 1, .pSignalSemaphores = &done[idx]};
        vkQueueSubmit(q, 1, &si, fence);
        VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                               .pWaitSemaphores = &done[idx], .swapchainCount = 1, .pSwapchains = &sw, .pImageIndices = &idx};
        r = vkQueuePresentKHR(q, &pi);
        vkWaitForFences(dev, 1, &fence, VK_TRUE, 1000000000ull);
        vkResetFences(dev, 1, &fence);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            say("present: %d", r);
            g_failures++;
            break;
        }
        uint64_t now = now_ns();
        if (frames && now - last > worst) worst = now - last;
        last = now;
        frames++;
    }
    say("presented %d frames in 5 s (FIFO), worst frame %.2f ms", frames, worst / 1e6);
    page_tables("end of the Vulkan tests");
}

// ---- the title
static void leave(int status) {
    say("leaving (status %d)", status);
    (void)sceSystemServiceLoadExec("exit", NULL);   // never exit(): the shell closes the title
    for (;;) sceKernelUsleep(100000);
}

int main(void) {
    g_tsc_hz = sceKernelGetTscFrequency();
    sceSystemServiceHideSplashScreen();
    pick_dir();
    if (g_dir[0]) {
        snprintf(g_log_path, sizeof g_log_path, "%sprobe.log", g_dir);
        snprintf(g_crash_path, sizeof g_crash_path, "%scrash.log", g_dir);
        unlink(g_log_path);
        unlink(g_crash_path);
    }
    install_fault_handler();
    notify("%s started", XC2_PS5_BUILD_LABEL);
    say("%s: log %s", XC2_PS5_BUILD_LABEL, g_log_path[0] ? g_log_path : "(no writable folder: stderr only)");

    say("== 1. the title");
    title_facts();
    say("== 2. the guest address space, before the Vulkan driver");
    survey("before Vulkan");
    reserve_guest();
    say("== 3. backing guest memory");
    backing_tests();
    say("== 4. write watch");
    write_watch_tests();
    say("== 5. threads");
    thread_tests();
    say("== 6. Vulkan");
    vk_tests();
    say("== 2b. the address space after the Vulkan driver");
    survey("after Vulkan");

    say("== done: %d failures", g_failures);
    notify("%s finished: %d failures. Send %sprobe.log", XC2_PS5_BUILD_LABEL, g_failures, g_dir);
    leave(0);
}
