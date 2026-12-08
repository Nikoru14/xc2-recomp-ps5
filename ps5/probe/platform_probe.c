// XC2 Recomp for the PlayStation 5 - the platform probe title (XC2PS5-probe-N with XC2_PS5_PROBE=platform).
//
// Runs runtime/platform/ps5.c and ps5_mem.c through platform.h on the console, the way the runtime calls them, with
// no game code: guest memory as runtime/memory.c mem_init reserves it, commits, decommits (and that recommitted pages
// read zero), protections and the fault hook, the write watch, plat_mem_alloc, guarded reads; threads and their stacks'
// cost in memory; locks, condition variables and events under contention; thread interruption; fibers; the clock and
// sleeps; files; the small things (language, time zone, random); and last a deliberate crash through the crash hook.
// Everything goes to /data/XC2/probe/platform.log.
//
// SPDX-License-Identifier: MIT
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <ps5platform/kernel.h>

#include "../../runtime/platform/platform.h"
#include "../../runtime/platform/ps5.h"

#ifndef XC2_PS5_BUILD_LABEL
#define XC2_PS5_BUILD_LABEL "XC2PS5-probe-dev"
#endif

int sceSystemServiceHideSplashScreen(void);

#define MiB (1ull << 20)
#define GiB (1ull << 30)

static int failures;
static char log_path[256];

__attribute__((format(printf, 1, 2))) static void say(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    fwrite(line, 1, (size_t)n, stderr);
    fflush(stderr);
}

#define CHECK(cond, ...)                                                                                              \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            failures++;                                                                                               \
            say("FAIL " __VA_ARGS__);                                                                                 \
        }                                                                                                             \
    } while (0)

static void mem_line(const char *when) {
    Ps5MemStats s;
    ps5_mem_stats(&s);
    size_t flex = 0;
    sceKernelAvailableFlexibleMemorySize(&flex);
    say("mem [%s]: guest backed %llu MiB, direct free %llu MiB, flexible free %llu MiB, page tables %llu/%llu free, "
        "watch faults %llu, protection calls %llu, pages armed %llu",
        when, (unsigned long long)(s.backed_bytes / MiB), (unsigned long long)(s.direct_free / MiB),
        (unsigned long long)(flex / MiB), (unsigned long long)s.page_tables_cpu_free,
        (unsigned long long)s.page_tables_cpu_total, (unsigned long long)s.watch_faults,
        (unsigned long long)s.protect_calls, (unsigned long long)s.pages_armed);
}

// ---- memory, as runtime/memory.c mem_init and the SVCs use it

#define FIRST_BASE 0x7000000000ull
#define KERNEL_BASE 0x7010000000ull
#define HOSTFN_BASE 0x7020000000ull
#define LOW_SIZE (6 * GiB)
#define HEAP_OFF 0x30000000ull
#define ALIAS_SIZE (64 * GiB)

static uint64_t low, alias;
static volatile int hook_calls;
static int fault_hook(uint64_t addr) {
    hook_calls++;
    // as memory.c's thaw: the page becomes writable again
    return plat_mem_protect(addr & ~0xfffull, 0x1000, PLAT_PROT_RW);
}

static int all_zero(uint64_t a, uint64_t n) {
    for (uint64_t i = 0; i < n; i += 8)
        if (*(volatile uint64_t *)(uintptr_t)(a + i)) return 0;
    return 1;
}

static void memory_tests(void) {
    say("== memory");
    CHECK(!plat_mem_reserve(0x240000000ull, 64 * MiB, 1), "a reservation below the floor was accepted");
    CHECK(plat_mem_reserve(FIRST_BASE, KERNEL_BASE - FIRST_BASE, 0), "module window");
    CHECK(plat_mem_reserve(KERNEL_BASE, 0x10000000ull, 0), "kernel region");
    CHECK(plat_mem_reserve(HOSTFN_BASE, 0x100000ull, 0), "host-function window");
    uint64_t t0 = plat_now_ns();
    for (uint64_t at = 0x100000000ull; at + LOW_SIZE <= FIRST_BASE && !low; at += GiB)
        if (plat_mem_reserve(at, LOW_SIZE, 1)) low = at;
    for (uint64_t at = (low + LOW_SIZE + 4 * GiB - 1) & ~(4 * GiB - 1); low && at + ALIAS_SIZE <= FIRST_BASE && !alias;
         at += 4 * GiB)
        if (plat_mem_reserve(at, ALIAS_SIZE, 1)) alias = at;
    say("mem_init's search: stack and heap block at %#llx, alias region at %#llx (%llu us)", (unsigned long long)low,
        (unsigned long long)alias, (unsigned long long)((plat_now_ns() - t0) / 1000));
    CHECK(low && alias, "the searched blocks");
    if (!low) return;
    mem_line("reserved");

    // Commit 512 MiB of heap: zero, then written
    uint64_t heap = low + HEAP_OFF, n = 512 * MiB;
    t0 = plat_now_ns();
    int ok = plat_mem_commit(heap, n);
    uint64_t t1 = plat_now_ns();
    say("commit 512 MiB: %d in %.1f ms", ok, (t1 - t0) / 1e6);
    CHECK(ok && all_zero(heap, n), "a fresh commit reads zero");
    memset((void *)(uintptr_t)heap, 0xa5, n);
    mem_line("512 MiB committed");
    uint64_t end;
    int st = plat_mem_state(heap, heap + n, &end);
    say("state at the heap: %d up to %#llx", st, (unsigned long long)end);
    CHECK(st == PLAT_PROT_RW && end == heap + n, "plat_mem_state of the committed run");

    // One 4 KiB page decommitted inside a unit that stays backed, then committed again: zero, its neighbours kept
    uint64_t mid = heap + 3 * MiB + 0x5000;
    CHECK(plat_mem_decommit(mid, 0x1000), "decommit one page");
    st = plat_mem_state(mid, heap + n, &end);
    CHECK(st == PLAT_MEM_RESERVED && end == mid + 0x1000, "the decommitted page is reserved (%d to %#llx)", st,
          (unsigned long long)end);
    CHECK(plat_mem_commit(mid, 0x1000), "commit it again");
    CHECK(all_zero(mid, 0x1000), "a page decommitted and committed again reads zero");
    CHECK(*(volatile uint8_t *)(uintptr_t)(mid - 1) == 0xa5 && *(volatile uint8_t *)(uintptr_t)(mid + 0x1000) == 0xa5,
          "its neighbours keep their bytes");

    // Whole units inside a larger allocation given back and taken again (one unit of a multi-unit allocation)
    uint64_t hole = heap + 64 * MiB;
    CHECK(plat_mem_decommit(hole, 0x10000), "decommit one unit");
    mem_line("one unit given back");
    CHECK(plat_mem_commit(hole, 0x10000) && all_zero(hole, 0x10000), "the unit committed again reads zero");
    // All of it given back, then 256 MiB committed again over memory the kernel may hand back dirty
    t0 = plat_now_ns();
    CHECK(plat_mem_decommit(heap, n), "decommit 512 MiB");
    say("decommit 512 MiB: %.1f ms", (plat_now_ns() - t0) / 1e6);
    mem_line("given back");
    CHECK(plat_mem_commit(heap, 256 * MiB) && all_zero(heap, 256 * MiB), "a commit after a decommit reads zero");

    // Protections: read-only, then a write goes to the fault hook (memory.c's freeze and thaw)
    plat_mem_fault_hook(fault_hook);
    uint64_t ro = heap + 8 * MiB;
    // A whole 16 KiB native page: one read-only 4 KiB guest page among writable ones stays writable natively
    CHECK(plat_mem_protect(ro, 0x4000, PLAT_PROT_READ), "protect read-only");
    st = plat_mem_state(ro, ro + MiB, &end);
    CHECK(st == PLAT_PROT_READ && end == ro + 0x4000, "plat_mem_state of the read-only page (%d)", st);
    *(volatile uint32_t *)(uintptr_t)(ro + 16) = 0x12345678;
    say("write into a read-only page: hook called %d times, value %#x", hook_calls,
        *(volatile uint32_t *)(uintptr_t)(ro + 16));
    CHECK(hook_calls == 1, "the fault hook ran once");
    // PLAT_PROT_NONE on a whole native page (CPU none, GPU kept)
    CHECK(plat_mem_protect(heap + 16 * MiB, 0x4000, PLAT_PROT_NONE), "protect none");
    uint8_t b = 0;
    CHECK(!plat_mem_read(heap + 16 * MiB, &b, 1), "a guarded read of a PROT_NONE page fails");
    CHECK(plat_mem_read(heap, &b, 1), "a guarded read of a committed page works");
    CHECK(!plat_mem_read(low + 0x10000000ull, &b, 1), "a guarded read of a reserved page fails");
    CHECK(!plat_mem_readable(0x10, 8), "address 0x10 is not readable");
    CHECK(plat_mem_protect(heap + 16 * MiB, 0x4000, PLAT_PROT_RW), "protect back to read-write");

    // The alias region and the module window
    CHECK(plat_mem_commit(alias, 2 * MiB) && all_zero(alias, 2 * MiB), "alias commit");
    CHECK(plat_mem_commit(FIRST_BASE, 4 * MiB), "module window commit");
    CHECK(plat_mem_protect(FIRST_BASE, 4 * MiB, PLAT_PROT_READ), "module window read-only");

    // plat_mem_alloc as dispatch.c uses it: 160 MiB, written, sealed read-only
    t0 = plat_now_ns();
    uint32_t *table = plat_mem_alloc(160 * MiB);
    say("plat_mem_alloc 160 MiB: %p (%.1f ms)", (void *)table, (plat_now_ns() - t0) / 1e6);
    CHECK(table, "plat_mem_alloc");
    if (table) {
        CHECK(all_zero((uint64_t)(uintptr_t)table, 160 * MiB), "plat_mem_alloc memory reads zero");
        table[12345] = 7;
        CHECK(plat_mem_protect((uint64_t)(uintptr_t)table, 160 * MiB, PLAT_PROT_READ), "seal the table");
    }
    mem_line("after the memory tests");
}

// ---- write watch

static void watch_tests(void) {
    say("== write watch");
    if (!low) return;
    uint64_t a = low + HEAP_OFF + 128 * MiB, n = 64 * MiB, max = n / 0x1000;
    uint64_t *pages = malloc(max * sizeof *pages);
    // Fresh pages count as written until a reset arms them
    uint64_t t0 = plat_now_ns();
    uint64_t got = plat_mem_written(a, n, pages, max, 1);
    uint64_t t1 = plat_now_ns();
    say("first query with reset: %llu pages (want %llu), %.2f ms", (unsigned long long)got, (unsigned long long)max,
        (t1 - t0) / 1e6);
    CHECK(got == max, "every fresh page reported");
    got = plat_mem_written(a, n, pages, max, 1);
    CHECK(got == 0, "nothing written since: %llu reported", (unsigned long long)got);
    // Write into 100 scattered native pages
    Ps5MemStats s0, s1;
    ps5_mem_stats(&s0);
    t0 = plat_now_ns();
    for (int i = 0; i < 100; i++) *(volatile uint8_t *)(uintptr_t)(a + (uint64_t)i * 0x40000 + 0x1234) = 1;
    t1 = plat_now_ns();
    ps5_mem_stats(&s1);
    say("100 writes into armed pages: %llu faults, %.2f us each", (unsigned long long)(s1.watch_faults - s0.watch_faults),
        (t1 - t0) / 1e3 / 100);
    got = plat_mem_written(a, n, pages, max, 0);
    CHECK(got == 400, "100 native pages written: %llu guest pages reported (want 400)", (unsigned long long)got);
    if (got) say("first written page %#llx (want %#llx)", (unsigned long long)pages[0], (unsigned long long)a);
    t0 = plat_now_ns();
    got = plat_mem_written(a, n, pages, max, 1);
    say("query with reset of 100 written pages: %llu, %.2f ms", (unsigned long long)got, (plat_now_ns() - t0) / 1e6);
    // A file read into armed pages (the kernel's write would fail with EFAULT)
    char path[64];
    snprintf(path, sizeof path, "%sprobe/watch_test.bin", ps5_data_dir());
    static uint8_t data[256 * 1024];
    for (size_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)i;
    CHECK(plat_file_write(path, data, sizeof data), "write the test file");
    PlatFile *f = plat_file_open(path);
    int64_t k = f ? plat_file_pread(f, (void *)(uintptr_t)(a + 0x2000), sizeof data, 0) : -9;
    say("pread of 256 KiB into armed pages: %lld", (long long)k);
    CHECK(k == (int64_t)sizeof data && !memcmp((void *)(uintptr_t)(a + 0x2000), data, sizeof data), "pread into armed pages");
    if (f) plat_file_close(f);
    got = plat_mem_written(a, n, pages, max, 1);
    say("after the pread: %llu pages reported written", (unsigned long long)got);
    CHECK(got >= 64, "the pread's pages are reported written");
    // max smaller than what was written
    for (int i = 0; i < 10; i++) *(volatile uint8_t *)(uintptr_t)(a + (uint64_t)i * 0x4000) = 2;
    got = plat_mem_written(a, n, pages, 6, 1);
    CHECK(got == 4, "max 6 gives one whole native page: %llu", (unsigned long long)got);
    got = plat_mem_written(a, n, pages, max, 1);
    CHECK(got == 36, "the other 9 stay reported: %llu", (unsigned long long)got);
    free(pages);
    mem_line("after the write watch tests");
}

// ---- threads

static volatile int64_t counter;
static PlatMutex mtx = PLAT_MUTEX_INIT;
static void inc_main(void *arg) {
    int n = (int)(intptr_t)arg;
    for (int i = 0; i < n; i++) {
        plat_mutex_lock(&mtx);
        counter++;
        plat_mutex_unlock(&mtx);
    }
}

static volatile int shared_ok = 1;
static void shared_main(void *arg) {
    (void)arg;
    for (int i = 0; i < 200000; i++) {
        plat_mutex_lock_shared(&mtx);
        int64_t v = counter;
        if (counter != v) shared_ok = 0;
        plat_mutex_unlock_shared(&mtx);
    }
}

static PlatCond cond = PLAT_COND_INIT;
static volatile int ping;
static void pong_main(void *arg) {
    (void)arg;
    plat_mutex_lock(&mtx);
    for (int i = 0; i < 10000; i++) {
        while (ping != 1) plat_cond_wait(&cond, &mtx);
        ping = 0;
        plat_cond_broadcast(&cond);
    }
    plat_mutex_unlock(&mtx);
}

static volatile int sleeper_done;
static void sleeper_main(void *arg) {
    (void)arg;
    while (!sleeper_done) plat_sleep_ms(10);
}

static volatile int spin_stop;
static volatile uint64_t spins;
static PlatIntr *volatile spinner_intr;
static volatile int landed;
static void spin_main(void *arg) {
    (void)arg;
    spinner_intr = plat_intr_self();
    while (!spin_stop) spins++;
}

static void landing(void) {
    landed = 1;
    while (!spin_stop) plat_pause();
    for (;;) plat_sleep_ms(1000);   // a redirected thread has no frame to return to: it stays parked
}

// Recursion 8 MiB deep on a 16 MiB stack: the stack grows into units backed by the fault handler
static __attribute__((noinline)) uint64_t deep(int n) {
    volatile uint8_t pad[4096];
    pad[0] = (uint8_t)n;
    return n ? deep(n - 1) + pad[0] : pad[0];
}
static volatile uint64_t deep_sum;
static void deep_main(void *arg) { deep_sum = deep((int)(intptr_t)arg); }

static PlatFiber *fib_main, *fib_other;
static volatile int fib_rounds;
static void fiber_fn(void *arg) {
    (void)arg;
    for (;;) {
        fib_rounds++;
        plat_fiber_switch(fib_main);
    }
}

static void thread_tests(void) {
    say("== threads");
    // Stacks: 48 threads with the default 16 MiB stack, parked; memory before and after
    mem_line("before 48 threads");
    PlatThread *th[48];
    int made = 0;
    for (int i = 0; i < 48; i++)
        if ((th[i] = plat_thread_new(sleeper_main, NULL, "sleeper"))) made++;
    plat_sleep_ms(100);
    say("48 threads with 16 MiB stacks: %d started", made);
    mem_line("48 threads parked");
    sleeper_done = 1;
    for (int i = 0; i < 48; i++)
        if (th[i]) plat_thread_join(th[i]);
    mem_line("joined");
    CHECK(made == 48, "threads started");
    PlatThread *d = plat_thread_new(deep_main, (void *)(intptr_t)2000, "deep");
    if (d) plat_thread_join(d);
    say("8 MiB of recursion on a thread: sum %llu", (unsigned long long)deep_sum);
    CHECK(deep_sum, "deep recursion");
    mem_line("after the deep thread");

    // Mutex contention: 8 threads x 200000
    uint64_t t0 = plat_now_ns();
    for (int i = 0; i < 8; i++) th[i] = plat_thread_new(inc_main, (void *)(intptr_t)200000, "inc");
    for (int i = 0; i < 8; i++) plat_thread_join(th[i]);
    say("mutex: 8 x 200000 increments = %lld in %.1f ms", (long long)counter, (plat_now_ns() - t0) / 1e6);
    CHECK(counter == 1600000, "mutex count");
    // Readers against a writer
    for (int i = 0; i < 4; i++) th[i] = plat_thread_new(shared_main, NULL, "reader");
    th[4] = plat_thread_new(inc_main, (void *)(intptr_t)100000, "writer");
    for (int i = 0; i < 5; i++) plat_thread_join(th[i]);
    CHECK(shared_ok && counter == 1700000, "shared lock (%d, %lld)", shared_ok, (long long)counter);
    // Condition variable ping-pong
    PlatThread *p = plat_thread_new(pong_main, NULL, "pong");
    t0 = plat_now_ns();
    plat_mutex_lock(&mtx);
    for (int i = 0; i < 10000; i++) {
        ping = 1;
        plat_cond_broadcast(&cond);
        while (ping != 0) plat_cond_wait(&cond, &mtx);
    }
    plat_mutex_unlock(&mtx);
    plat_thread_join(p);
    say("condition variable: 10000 round trips, %.2f us each", (plat_now_ns() - t0) / 1e3 / 10000);
    // Timed wait
    plat_mutex_lock(&mtx);
    t0 = plat_now_ns();
    int w = plat_cond_wait_ns(&cond, &mtx, 10000000);
    uint64_t waited = plat_now_ns() - t0;
    plat_mutex_unlock(&mtx);
    say("plat_cond_wait_ns(10 ms): returned %d after %.2f ms", w, waited / 1e6);
    CHECK(!w && waited >= 9000000 && waited < 30000000, "timed wait");
    PlatEvent ev;
    plat_event_init(&ev, 0, 0);
    t0 = plat_now_ns();
    w = plat_event_wait_ns(&ev, 5000000);
    say("plat_event_wait_ns(5 ms) unset: %d after %.2f ms", w, (plat_now_ns() - t0) / 1e6);
    plat_event_set(&ev);
    CHECK(plat_event_wait_ns(&ev, 5000000) == 1, "event set");

    // Interruption: stop, read where it is, resume; then redirect
    PlatThread *s = plat_thread_new(spin_main, NULL, "spinner");
    while (!spinner_intr) plat_pause();
    while (spins < 1000000) plat_pause();
    int stopped = 0;
    uint64_t worst = 0, total = 0, rip = 0, rsp = 0;
    for (int i = 0; i < 1000; i++) {
        t0 = plat_now_ns();
        if (plat_intr_stop(spinner_intr, &rip, &rsp)) {
            uint64_t d = plat_now_ns() - t0;
            total += d;
            if (d > worst) worst = d;
            stopped++;
            plat_intr_resume(spinner_intr, 0);
        }
        plat_sleep_ns(100000);
    }
    say("plat_intr_stop on a spinning thread: %d of 1000 stopped, %.1f us on average, %.1f us at worst; rip %#llx "
        "(spin_main %p)", stopped, stopped ? total / 1e3 / stopped : 0.0, worst / 1e3, (unsigned long long)rip,
        (void *)spin_main);
    CHECK(stopped >= 990, "interruptions");
    if (plat_intr_stop(spinner_intr, &rip, &rsp)) {
        plat_intr_resume(spinner_intr, (uint64_t)(uintptr_t)landing);
        t0 = plat_now_ns();
        while (!landed && plat_now_ns() - t0 < 1000000000ull) plat_pause();
    }
    CHECK(landed, "the redirected thread ran at its new address");
    spin_stop = 1;
    plat_thread_detach(s);

    // Fibers
    fib_main = plat_fiber_self();
    fib_other = plat_fiber_new(256 * 1024, fiber_fn, NULL);
    t0 = plat_now_ns();
    for (int i = 0; i < 100000; i++) plat_fiber_switch(fib_other);
    say("fibers: %d round trips, %.1f ns each", fib_rounds, (plat_now_ns() - t0) / 100000.0);
    CHECK(fib_rounds == 100000, "fiber rounds");
    plat_fiber_unself();

    uint64_t all, first;
    int cores = plat_cpu_cores(&all, &first);
    uint64_t prev = plat_thread_affinity(NULL, 0x4);
    uint64_t now = plat_thread_affinity(NULL, prev);
    say("cpus %u, cores %d (all %#llx, first %#llx); affinity was %#llx, set to %#llx", plat_cpu_count(), cores,
        (unsigned long long)all, (unsigned long long)first, (unsigned long long)prev, (unsigned long long)now);
    CHECK(prev && now == 0x4, "plat_thread_affinity");
}

// ---- time

static void time_tests(void) {
    say("== time");
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    uint64_t n0 = plat_now_ns();
    plat_sleep_ms(1000);
    clock_gettime(CLOCK_MONOTONIC, &b);
    uint64_t n1 = plat_now_ns();
    double mono = (b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec);
    say("plat_now_ns over plat_sleep_ms(1000): %.3f ms; CLOCK_MONOTONIC %.3f ms", (n1 - n0) / 1e6, mono / 1e6);
    CHECK((double)(n1 - n0) / mono > 0.999 && (double)(n1 - n0) / mono < 1.001, "the TSC clock against CLOCK_MONOTONIC");
    uint64_t worst = 0, sum = 0;
    for (int i = 0; i < 100; i++) {
        uint64_t t0 = plat_now_ns();
        plat_sleep_ns(1000000);
        uint64_t d = plat_now_ns() - t0;
        sum += d;
        if (d > worst) worst = d;
    }
    say("plat_sleep_ns(1 ms): %.3f ms on average, %.3f ms at worst", sum / 1e8, worst / 1e6);
    worst = sum = 0;
    for (int i = 0; i < 100; i++) {
        uint64_t t0 = plat_now_ns();
        plat_wait_ns(1000000);
        uint64_t d = plat_now_ns() - t0;
        sum += d;
        if (d > worst) worst = d;
    }
    say("plat_wait_ns(1 ms): %.3f ms on average, %.3f ms at worst", sum / 1e8, worst / 1e6);
    uint64_t t0 = plat_now_ns();
    for (int i = 0; i < 1000000; i++) (void)plat_now_ns();
    say("plat_now_ns: %.1f ns a call", (plat_now_ns() - t0) / 1e6);
    struct tm tm;
    plat_local_time(&tm);
    say("local time %04d-%02d-%02d %02d:%02d, tz west %ld s, unix %llu s, uptime %.1f s, process CPU %.1f ms",
        tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, plat_tz_west(),
        (unsigned long long)(plat_unix_time_ns() / 1000000000u), plat_process_uptime_ns() / 1e9,
        plat_process_cpu_ns() / 1e6);
}

// ---- files and the rest

static void count_fn(void *ctx, uint32_t lo, uint32_t hi) { (void)ctx, (void)lo, (void)hi; }

static int list_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    if (!strcmp(name, "b.txt") && kind == PLAT_FS_FILE) ++*(int *)ctx;
    return 1;
}

static void file_tests(void) {
    say("== files");
    // A run before this one left its files: start from none
    static const char *const old_files[] = {"a.txt", "b.txt", "c.txt", "d.bin", "e.log"};
    for (size_t i = 0; i < sizeof old_files / sizeof *old_files; i++) {
        char p[64];
        snprintf(p, sizeof p, "probe/files/%s", old_files[i]);
        plat_file_delete(p);
    }
    plat_file_mkdir_p("probe/files/sub");
    CHECK(plat_dir_exists("probe/files/sub"), "a relative mkdir_p lands under the data folder");
    CHECK(plat_file_write_atomic("probe/files/a.txt", "hello", 5), "write_atomic");
    uint64_t size = 0;
    uint8_t *d = plat_file_read("probe/files/a.txt", &size);
    CHECK(d && size == 5 && !memcmp(d, "hello", 5), "read back");
    free(d);
    char abs[256];
    plat_full_path("probe/files/a.txt", abs, sizeof abs);
    say("plat_full_path: %s", abs);
    CHECK(plat_fs_rename("probe/files/a.txt", "probe/files/b.txt", 1) == PLAT_FS_OK, "rename");
    CHECK(plat_file_write("probe/files/a.txt", "x", 1), "write");
    CHECK(plat_fs_rename("probe/files/a.txt", "probe/files/b.txt", 0) == PLAT_FS_EXISTS, "rename does not replace");
    int seen = 0;
    CHECK(plat_fs_list("probe/files", list_cb, &seen) == PLAT_FS_OK && seen == 1, "plat_fs_list");
    int link = plat_fs_link("probe/files/b.txt", "probe/files/c.txt");
    say("hard link: %d, links %d", link, plat_fs_links("probe/files/b.txt"));
    int err = 0;
    PlatFile *f = plat_fs_create("probe/files/d.bin", &err);
    CHECK(f, "create (%d)", err);
    if (f) {
        CHECK(plat_file_pwrite(f, "abcdef", 6, 10) == 6 && plat_file_set_size(f, 4096) == PLAT_FS_OK &&
                  plat_file_fsync(f), "pwrite, set_size, fsync");
        plat_file_close(f);
    }
    CHECK(plat_file_size("probe/files/d.bin") == 4096, "size");
    PlatAppend *ap = plat_append_open("probe/files/e.log");
    CHECK(ap && plat_append_write(ap, "line\n", 5), "append");
    char tmp[256];
    plat_temp_dir(tmp, sizeof tmp);
    say("temp dir %s; exe %s", tmp, plat_exe_path(abs, sizeof abs) ? abs : "?");

    say("== the rest");
    char os[128] = "";
    plat_os_version(os, sizeof os);
    say("os version done");
    uint8_t r[100];
    int rnd = plat_random(r, sizeof r);
    say("random done: %d (%02x%02x%02x%02x)", rnd, r[0], r[1], r[2], r[3]);
    float used, total, proc;
    plat_mem_info(&used, &total, &proc);
    say("memory info done");
    say("os \"%s\", language \"%s\", random %d (%02x%02x%02x%02x), memory %.0f/%.0f MiB, pid %u, tid %u", os,
        plat_ui_language(), rnd, r[0], r[1], r[2], r[3], used, total, plat_process_id(), plat_thread_id());
    CHECK(rnd, "plat_random");
    uintptr_t bt[16];
    int nb = plat_backtrace(bt, 16);
    char mod[64] = "";
    uintptr_t base = 0;
    plat_module_at(bt[0], mod, sizeof mod, &base);
    say("backtrace: %d frames, first %#llx in %s at base %#llx (plat_exe_base %#llx)", nb, (unsigned long long)bt[0],
        mod, (unsigned long long)base, (unsigned long long)plat_exe_base());
    CHECK(nb >= 2 && base == plat_exe_base(), "backtrace");
    size_t nf = plat_exe_functions(count_fn, NULL);
    say("unwind table: %zu functions", nf);
}

// ---- the crash hook, last

static void on_crash(const PlatCrash *c) {
    say("crash hook: %s, signal %u, rip %#llx (offset %#llx, %s), access %d at %#llx, %d frames", c->what, c->code,
        (unsigned long long)c->rip, (unsigned long long)c->offset, c->module ? c->module : "eboot.bin", c->access,
        (unsigned long long)c->addr, c->nframes);
    for (int i = 0; i < c->nframes && i < 8; i++) say("  frame %d %#llx", i, (unsigned long long)c->frames[i]);
    say("== done: %d failures", failures);
    char msg[160];
    snprintf(msg, sizeof msg, "%s finished: %d failures. Send %s", XC2_PS5_BUILD_LABEL, failures, log_path);
    ps5_notify(msg);
    plat_exit(0);
}

__attribute__((noinline)) static void crash_now(void) { *(volatile int *)(uintptr_t)0x10 = 1; }

int main(void) {
    sceSystemServiceHideSplashScreen();
    plat_file_mkdir_p("/data/XC2/probe");
    snprintf(log_path, sizeof log_path, "%sprobe/platform.log", ps5_data_dir());
    unlink(log_path);
    if (!freopen(log_path, "a", stderr)) log_path[0] = 0;
    ps5_set_stderr_path(log_path);
    char msg[160];
    snprintf(msg, sizeof msg, "%s started", XC2_PS5_BUILD_LABEL);
    ps5_notify(msg);
    say("%s: platform probe, log %s", XC2_PS5_BUILD_LABEL, log_path);
    memory_tests();
    watch_tests();
    thread_tests();
    time_tests();
    file_tests();
    say("== crash hook (the title ends here)");
    plat_crash_hook(on_crash);
    crash_now();
    return 0;
}
