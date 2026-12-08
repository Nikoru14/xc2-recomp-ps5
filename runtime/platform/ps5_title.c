// The PS5 title's start-up, before the runtime's main (runtime/main.c): the shell's splash dismissed, the data folder
// chosen (where the title may write: /data/XC2/ after a test write there, else the title's own /download0/XC2/), the
// PS5 defaults of the runtime's settings, the start-up notification; and the title's end when main returns, which must
// not be exit() (ps5/native/app_crt.cpp calls catchReturnFromMain).
//
// SPDX-License-Identifier: MIT
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <pthread_np.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ps5platform/kernel.h>

#include "platform.h"
#include "ps5.h"

#ifndef XC2_PS5_BUILD_LABEL
#define XC2_PS5_BUILD_LABEL "XC2PS5-dev"
#endif

int sceSystemServiceHideSplashScreen(void);

// A real write, not a permission check: a title's sandbox may not reach /data at all.
static int writable(const char *dir) {
    mkdir(dir, 0777);
    char probe[256];
    snprintf(probe, sizeof probe, "%s.write_test", dir);
    int fd = open(probe, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return 0;
    int ok = write(fd, "1", 1) == 1;
    ok &= close(fd) == 0;
    unlink(probe);
    return ok;
}

// A crash before the runtime installs its own report (crash.c crash_init, early in main): what and where, into
// logs/crash-early.log.
static void early_crash(const PlatCrash *c) {
    char path[512];
    snprintf(path, sizeof path, "%slogs/crash-early.log", ps5_data_dir());
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "%s (signal %u) at %#llx (eboot.bin+%#llx%s), access %d at %#llx\n", c->what, c->code,
                (unsigned long long)c->rip, (unsigned long long)c->offset, c->module ? ", not in the title" : "",
                c->access, (unsigned long long)c->addr);
        for (int i = 0; i < c->nframes; i++)
            fprintf(f, "  frame %d %#llx (+%#llx)\n", i, (unsigned long long)c->frames[i],
                    (unsigned long long)(c->frames[i] - plat_exe_base()));
        fclose(f);
    }
    fprintf(stderr, "ps5: crashed before the runtime's crash report: %s at %#llx; see %s\n", c->what,
            (unsigned long long)c->rip, path);
    ps5_notify("XC2 Recomp crashed while starting. See logs/crash-early.log");
}

// Before every other constructor: what they read (the data folder, the settings' defaults) is set first.
// ---- stderr through a pipe
// stderr was logs/stderr.log itself, unbuffered, so every fprintf(stderr) was a write to /data on the thread that made
// it, and the console's /data writes can block for 100 ms and more. RADV's winsys prints its submission statistics to
// stderr every 10 s while it holds the submit lock (radv_ps5_cs.c radv_ps5_note_submission): a 130-170 ms frame every
// 10 s. stderr is now a line-buffered stream on a pipe; a thread reads the pipe and hands the bytes to the queued log
// writer (ps5.c ps5_log_write). A title may not dup2 onto descriptor 2 (PS5_PayloadSDK platform/src/klog.c), so the
// stream is replaced, not the descriptor: whatever writes through stderr goes to the pipe. Falls back to the file
// itself when the pipe or the thread cannot be made.
void ps5_log_write(int fd, const void *p, size_t n);   // ps5.c
void ps5_set_stderr_log_fd(int fd);                     // ps5.c
static int stderr_pipe_rd = -1, stderr_file_fd = -1;

static void *stderr_reader(void *arg) {
    (void)arg;
    char buf[16384];
    for (;;) {
        ssize_t k = read(stderr_pipe_rd, buf, sizeof buf);
        if (k > 0) ps5_log_write(stderr_file_fd, buf, (size_t)k);
        else if (k == 0) return NULL;
    }
}

static int stderr_start(const char *path) {
    stderr_file_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (stderr_file_fd < 0) return 0;
    int ends[2];
    if (pipe(ends)) {
        close(stderr_file_fd);
        return 0;
    }
    stderr_pipe_rd = ends[0];
    pthread_t t;
    FILE *f = NULL;
    if (pthread_create(&t, NULL, stderr_reader, NULL) || !(f = fdopen(ends[1], "w"))) {
        close(ends[0]), close(ends[1]), close(stderr_file_fd);   // a reader started on a closed pipe ends at once
        return 0;
    }
    pthread_detach(t);
    setvbuf(f, NULL, _IOLBF, 0);
    fflush(stderr);
    stderr = f;
    ps5_set_stderr_log_fd(stderr_file_fd);
    return 1;
}

__attribute__((constructor(101))) static void ps5_title_start(void) {
    sceSystemServiceHideSplashScreen();
    const char *dir = writable("/data/XC2/") ? "/data/XC2/" : writable("/download0/XC2/") ? "/download0/XC2/" : NULL;
    if (dir) ps5_set_data_dir(dir);
    char path[512];
    // stderr into logs/stderr.log, new each start: everything rt_log writes, from before the runtime opens its own
    // log (main.c log_open, which still writes logs/xc2.log: plat_stderr_path is not told about this file)
    snprintf(path, sizeof path, "%slogs", ps5_data_dir());
    plat_file_mkdir_p(path);
    snprintf(path, sizeof path, "%slogs/stderr.log", ps5_data_dir());
    if (!stderr_start(path) && freopen(path, "w", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
    fprintf(stderr, "ps5: %s starting, data folder %s\n", XC2_PS5_BUILD_LABEL, ps5_data_dir());
    plat_crash_hook(early_crash);
    // RADV's compiled pipelines between launches (its default, /app0/radv-shader-cache, is read-only)
    snprintf(path, sizeof path, "%sradv-cache", ps5_data_dir());
    setenv("MESA_SHADER_CACHE_DIR", path, 0);
    // Guest memory is imported into Vulkan directly: RADV takes host pointers at the CPU's address, 16 KiB aligned,
    // so the host-visible shadow copies Linux uses are not needed (docs/ps5.md, probe-1)
    setenv("XC2_SHADOW", "0", 0);
    char msg[256];
    snprintf(msg, sizeof msg, dir ? "XC2 Recomp (%s) started" : "XC2 Recomp (%s): no writable data folder (/data/XC2/)",
             XC2_PS5_BUILD_LABEL);
    ps5_notify(msg);
}

int main(int argc, char **argv);                           // runtime/main.c
extern int (*ps5_main_hook)(int argc, char **argv, char **envp);   // ps5/native/app_crt.cpp

// main, or the shader preparation in its place. A title starts without a command line, so main's --prepare-shaders mode
// (tools/prepare_shaders.py) runs when the seed it reads, seed-answers.bin and seed-programs.bin, is in the data folder:
// every seeded shader is translated through the translator xc2.ini names (the PC's, ps5/kit/xlate_server.ps1) under
// this console's own cache keys, then each prepared variant's pipeline library is built once. seed-answers.bin is then
// renamed to seed-answers.done, so the next start plays.
void ps5_host_stacks(void (*out)(void *ctx, const char *line), void *ctx);   // ps5.c

// A sampling profile of the title's own threads, for stalls that no single hang report explains: with a file
// stack-sample.txt in the data folder (its number: the interval in ms, default 1000), a thread writes where every
// thread of ours is (ps5.c ps5_host_stacks: exe offsets, which ~/xc2-ps5/symbols/<label>.elf names) to
// logs/stacks.log at each interval, with the time since the start.
static void sample_line(void *ctx, const char *line) { fprintf(ctx, "%s\n", line); }

static void sampler_main(void *arg) {
    uint32_t ms = (uint32_t)(uintptr_t)arg;
    char path[512];
    snprintf(path, sizeof path, "%slogs/stacks.log", ps5_data_dir());
    FILE *f = fopen(path, "w");
    if (!f) return;
    uint64_t t0 = plat_now_ns();
    for (;;) {
        plat_sleep_ms(ms);
        fprintf(f, "---- %.1f s\n", (double)(plat_now_ns() - t0) / 1e9);
        ps5_host_stacks(sample_line, f);
        fflush(f);
    }
}

static void sampler_start(void) {
    char path[512];
    snprintf(path, sizeof path, "%sstack-sample.txt", ps5_data_dir());
    FILE *f = fopen(path, "r");
    if (!f) return;
    int ms = 0;
    if (fscanf(f, "%d", &ms) != 1 || ms < 50) ms = 1000;
    fclose(f);
    if (plat_thread_new(sampler_main, (void *)(uintptr_t)ms, "stack sampler"))
        fprintf(stderr, "ps5: sampling the title's threads every %d ms into logs/stacks.log\n", ms);
}


#ifdef XC2_PGO_GENERATE
// build_game.py --pgo-generate: the game's code counts its branches and calls (LLVM's profile runtime, built for the
// console by tools/ps5_build.py profile_runtime). A title is closed from the home screen without running atexit, so
// the counters, which only grow, are written to logs/xc2.profraw once a minute and when the title closes (ps5.c
// plat_exit); each write replaces the last. llvm-profdata merge turns the file into the profile build_game.py
// --pgo-use compiles the game's code with (docs/ps5.md, "Profile-guided optimization").
int __llvm_profile_runtime;   // what every instrumented object refers to; the runtime's own is a C++ constructor
void __llvm_profile_set_filename(const char *name);
int __llvm_profile_write_file(void);

void ps5_pgo_write(void) {
    static PlatMutex lock = PLAT_MUTEX_INIT;
    plat_mutex_lock(&lock);
    uint64_t t0 = plat_now_ns();
    int rc = __llvm_profile_write_file();
    fprintf(stderr, "ps5: profile counters written to logs/xc2.profraw in %.0f ms%s\n", (double)(plat_now_ns() - t0) / 1e6,
            rc ? " (failed)" : "");
    plat_mutex_unlock(&lock);
}

static void pgo_main(void *arg) {
    (void)arg;
    for (;;) {
        plat_sleep_ms(60000);
        ps5_pgo_write();
    }
}

static void pgo_start(void) {
    static char path[512];
    snprintf(path, sizeof path, "%slogs/xc2.profraw", ps5_data_dir());
    __llvm_profile_set_filename(path);
    if (plat_thread_new(pgo_main, NULL, "pgo writer"))
        fprintf(stderr, "ps5: profiling build: counters go to logs/xc2.profraw once a minute and at the close\n");
}
#endif

// ---- memory check (mem-check.txt in the data folder): how fast the CPU reads, chases pointers and takes an
// uncontended lock in three kinds of memory, so a slow kind shows. The game's main thread runs its own code nearly all
// the time on the console (stack samples) and enters the SDK's critical section about 19,000 times a frame, an atomic
// compare-exchange each; guest memory is direct memory mapped for the CPU and the GPU (ps5_mem.c back_units), and
// memory the CPU does not cache would make exactly that code slow. Compared: the title's heap (malloc), direct memory
// mapped for the CPU alone, and direct memory mapped as guest memory is.
#define MC_BYTES (16u << 20)

static double mc_ms(uint64_t t0) { return (double)(plat_now_ns() - t0) / 1e6; }

static void mem_check_one(const char *what, uint8_t *p) {
    if (!p) {
        fprintf(stderr, "ps5: memory check: %s: not mapped\n", what);
        return;
    }
    memset(p, 1, MC_BYTES);
    // Sequential reads: 4 passes of 16 MiB
    uint64_t t0 = plat_now_ns(), sum = 0;
    for (int pass = 0; pass < 4; pass++)
        for (uint32_t i = 0; i < MC_BYTES; i += 8) sum += *(volatile uint64_t *)(p + i);
    double rd = mc_ms(t0);
    // Dependent loads: a random cycle through 64-byte slots, 1M steps
    uint32_t n = MC_BYTES / 64, *perm = malloc(n * sizeof *perm);
    double chase = -1;
    if (perm) {
        for (uint32_t i = 0; i < n; i++) perm[i] = i;
        uint64_t r = 0x9E3779B97F4A7C15ull;
        for (uint32_t i = n - 1; i > 0; i--) {
            r ^= r << 13, r ^= r >> 7, r ^= r << 17;
            uint32_t j = (uint32_t)(r % (i + 1)), t = perm[i];
            perm[i] = perm[j], perm[j] = t;
        }
        for (uint32_t i = 0; i < n; i++) *(uint64_t *)(p + (uint64_t)perm[i] * 64) = (uint64_t)perm[(i + 1) % n] * 64;
        free(perm);
        uint64_t at = 0;
        t0 = plat_now_ns();
        for (int i = 0; i < 1000000; i++) at = *(volatile uint64_t *)(p + at);
        chase = mc_ms(t0) * 1e6 / 1000000;
        sum += at;
    }
    // Uncontended lock and unlock: a compare-exchange and a release store on one word, 1M times
    volatile uint32_t *w = (volatile uint32_t *)(p + 4096);
    *w = 0;
    t0 = plat_now_ns();
    for (int i = 0; i < 1000000; i++) {
        uint32_t e = 0;
        __atomic_compare_exchange_n(w, &e, 0x1001u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
        __atomic_store_n(w, 0, __ATOMIC_RELEASE);
    }
    double lk = mc_ms(t0) * 1e6 / 1000000;
    fprintf(stderr, "ps5: memory check: %-34s read %6.2f GB/s, dependent load %7.1f ns, lock+unlock %7.1f ns (%llu)\n",
            what, 4.0 * MC_BYTES / (rd * 1e6), chase, lk, (unsigned long long)(sum & 1));
}

static uint8_t *mc_direct(int prot, int64_t *phys) {
    *phys = -1;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), MC_BYTES, 0x10000, PS5_KERNEL_DIRECT_TYPE_CPU,
                                      phys))
        return NULL;
    void *p = NULL;
    if (sceKernelMapDirectMemory(&p, MC_BYTES, prot, 0, *phys, 0x10000)) {
        sceKernelReleaseDirectMemory(*phys, MC_BYTES);
        *phys = -1;
        return NULL;
    }
    return p;
}

// The CPU's own pace, for comparison with the same lines from a PC: a chain of dependent integer operations (one or
// two cycles each on any x86-64 core, so the time says the clock the title gets), and a thread-local variable read,
// which the console's compiler makes a call of __emutls_get_address instead of one load.
static _Thread_local volatile uint64_t mc_tls;

static __attribute__((noinline)) uint64_t mc_chain(uint64_t x, int n) {
    for (int i = 0; i < n; i++) {
        x = x * 0x9E3779B97F4A7C15ull + 1;
        __asm__ volatile("" : "+r"(x));
    }
    return x;
}

static void cpu_check(void) {
    uint64_t t0 = plat_now_ns();
    uint64_t x = mc_chain(1, 100000000);
    double chain = mc_ms(t0);
    t0 = plat_now_ns();
    for (int i = 0; i < 10000000; i++) mc_tls += (uint64_t)i;
    double tls = mc_ms(t0) * 1e6 / 10000000;
    fprintf(stderr, "ps5: cpu check: 100M dependent multiply-adds in %.0f ms (%.2f ns each, ~4 cycles at 3.5 GHz = "
            "1.14 ns), thread-local read+write %.1f ns (%llu)\n", chain, chain * 1e6 / 100000000, tls,
            (unsigned long long)(x & 1));
}

// ---- what the console's CPU layout costs, for thread placement and page size (ps5.c XC2_CPU_LAYOUT, ps5_mem.c
// back_units). Page walks: a random walk with one load per 16 KiB page over 256 MiB of guest-style direct memory, mapped
// with 64 KiB alignment as guest memory is now and with 2 MiB alignment, where the kernel may use 2 MiB pages; then a
// protection change of one page inside the 2 MiB mapping, as the write watch makes, and the walk again. Core to core:
// the round trip of a cache line between two threads pinned to two CPUs: one core's two threads, two cores of one
// cluster, two clusters.
#define TLB_BYTES (256u << 20)

static int pin_self(int cpu) {
    uint64_t set[2] = {1ull << cpu, 0};   // the console's affinity calls take 16 bytes (ps5.c)
    return !pthread_setaffinity_np(pthread_self(), sizeof set, (cpuset_t *)(void *)set);
}

static double tlb_walk(uint8_t *p) {
    uint32_t n = TLB_BYTES / 0x4000, *perm = malloc(n * sizeof *perm);
    if (!perm) return -1;
    for (uint32_t i = 0; i < n; i++) perm[i] = i;
    uint64_t r = 0x2545F4914F6CDD1Dull;
    for (uint32_t i = n - 1; i > 0; i--) {
        r ^= r << 13, r ^= r >> 7, r ^= r << 17;
        uint32_t j = (uint32_t)(r % (i + 1)), t = perm[i];
        perm[i] = perm[j], perm[j] = t;
    }
    // Slot i's word holds the next slot's offset; the offset inside the page varies so the walk spreads over the caches
    for (uint32_t i = 0; i < n; i++) {
        uint64_t at = (uint64_t)perm[i] * 0x4000 + (perm[i] % 255) * 64;
        uint64_t nx = (uint64_t)perm[(i + 1) % n] * 0x4000 + (perm[(i + 1) % n] % 255) * 64;
        *(uint64_t *)(p + at) = nx;
    }
    uint64_t at = (uint64_t)perm[0] * 0x4000 + (perm[0] % 255) * 64;
    free(perm);
    for (int i = 0; i < 100000; i++) at = *(volatile uint64_t *)(p + at);   // warm
    uint64_t t0 = plat_now_ns();
    for (int i = 0; i < 2000000; i++) at = *(volatile uint64_t *)(p + at);
    double ns = (double)(plat_now_ns() - t0) / 2000000;
    return at == 1 ? -1 : ns;
}

static void tlb_check_one(const char *what, size_t align, int prot) {
    int64_t phys = -1;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), TLB_BYTES, align, PS5_KERNEL_DIRECT_TYPE_CPU,
                                      &phys)) {
        fprintf(stderr, "ps5: page check: %s: no direct memory\n", what);
        return;
    }
    void *v = NULL;
    int rc = sceKernelMapDirectMemory(&v, TLB_BYTES, prot, 0, phys, align);
    if (rc) {
        fprintf(stderr, "ps5: page check: %s: mapping failed (%#x)\n", what, (unsigned)rc);
        sceKernelReleaseDirectMemory(phys, TLB_BYTES);
        return;
    }
    uint8_t *p = v;
    memset(p, 0, TLB_BYTES);
    double walk = tlb_walk(p), after = -1;
    int prot_rc = -1, kept = 0;
    if (align > 0x10000) {
        // One 16 KiB page in the middle made read-only and writable again, as the write watch does
        uint8_t *q = p + TLB_BYTES / 2 + 0x4000;
        uint64_t before = *(volatile uint64_t *)q;
        prot_rc = sceKernelMprotect(q, 0x4000, prot & ~PS5_KERNEL_PROT_CPU_WRITE);
        if (!prot_rc) prot_rc = sceKernelMprotect(q, 0x4000, prot);
        kept = *(volatile uint64_t *)q == before;
        after = tlb_walk(p);
    }
    fprintf(stderr, "ps5: page check: %-36s at %p: %.1f ns a load, one page per 16 KiB over 256 MiB", what, v, walk);
    if (align > 0x10000)
        fprintf(stderr, "; one page's protection changed and back: %s, data %s, then %.1f ns a load", prot_rc ? "failed"
                : "ok", kept ? "kept" : "CHANGED", after);
    fprintf(stderr, "\n");
    sceKernelMunmap(v, TLB_BYTES);
    sceKernelReleaseDirectMemory(phys, TLB_BYTES);
}

static struct {
    volatile uint64_t line __attribute__((aligned(64)));
    volatile int cpu, ready, stop;
} pp;

static void *pp_partner(void *arg) {
    (void)arg;
    if (!pin_self(pp.cpu)) {
        pp.ready = -1;
        return NULL;
    }
    pp.ready = 1;
    uint64_t seen = 0;
    while (!pp.stop) {
        uint64_t v = pp.line;
        if (v != seen && (v & 1)) pp.line = v + 1, seen = v + 1;
    }
    return NULL;
}

// Round trip in ns between CPU a (this thread) and CPU b; -1 when b could not be had
static double ping_pong(int a, int b) {
    pp.line = 0, pp.cpu = b, pp.ready = 0, pp.stop = 0;
    pthread_t t;
    if (pthread_create(&t, NULL, pp_partner, NULL)) return -1;
    int ok = pin_self(a);
    uint64_t end = plat_now_ns() + 1000000000ull;
    while (!pp.ready && plat_now_ns() < end) sched_yield();
    double rt = -1;
    if (ok && pp.ready == 1) {
        const int n = 200000;
        uint64_t t0 = plat_now_ns(), v = 0;
        int done = 0;
        for (; done < n; done++) {
            pp.line = v + 1;
            uint64_t spin = 0;
            while (pp.line != v + 2)
                if (!(++spin & 0xffff) && plat_now_ns() > t0 + 2000000000ull) goto out;
            v += 2;
        }
    out:
        if (done) rt = (double)(plat_now_ns() - t0) / done;
    }
    pp.stop = 1;
    pthread_join(t, NULL);
    return rt;
}

static void *layout_check_main(void *arg) {
    (void)arg;
    static const int pairs[][2] = {{0, 1}, {0, 2}, {0, 6}, {0, 8}, {0, 12}, {2, 10}};
    char line[512];
    int k = snprintf(line, sizeof line, "ps5: core check: cache line round trip");
    for (size_t i = 0; i < sizeof pairs / sizeof *pairs; i++)
        k += snprintf(line + k, sizeof line - (size_t)k, "%s CPUs %d-%d %.0f ns", i ? "," : "", pairs[i][0],
                      pairs[i][1], ping_pong(pairs[i][0], pairs[i][1]));
    fprintf(stderr, "%s (one core's two threads; one cluster; two clusters)\n", line);
    uint64_t all[2] = {0x1fff, 0};
    pthread_setaffinity_np(pthread_self(), sizeof all, (cpuset_t *)(void *)all);
    return NULL;
}

// What one write-watch protection change costs (ps5_mem.c mprotect_n): a 16 KiB page made read-only and writable
// again, 1000 times, in direct memory mapped for the CPU alone and for the CPU and the GPU as guest memory is. If the
// GPU mapping is what makes a change cost ~30 us, the two differ.
static void protect_check_one(const char *what, int prot) {
    int64_t phys = -1;
    void *v = NULL;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), 0x100000, 0x10000, PS5_KERNEL_DIRECT_TYPE_CPU,
                                      &phys))
        return;
    if (sceKernelMapDirectMemory(&v, 0x100000, prot, 0, phys, 0x10000)) {
        sceKernelReleaseDirectMemory(phys, 0x100000);
        return;
    }
    uint8_t *q = (uint8_t *)v + 0x40000;
    *(volatile uint8_t *)q = 1;
    int fails = 0;
    uint64_t t0 = plat_now_ns();
    for (int i = 0; i < 1000; i++) {
        fails += sceKernelMprotect(q, 0x4000, prot & ~PS5_KERNEL_PROT_CPU_WRITE) != 0;
        fails += sceKernelMprotect(q, 0x4000, prot) != 0;
    }
    double us = (double)(plat_now_ns() - t0) / 2000 / 1000;
    fprintf(stderr, "ps5: protect check: %-34s %.1f us a protection change (%d failed)\n", what, us, fails);
    sceKernelMunmap(v, 0x100000);
    sceKernelReleaseDirectMemory(phys, 0x100000);
}

static void layout_check(void) {
    const int guest = PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE | PS5_KERNEL_PROT_GPU_READ |
                      PS5_KERNEL_PROT_GPU_WRITE;
    protect_check_one("direct memory, CPU only", PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE);
    protect_check_one("direct memory, CPU+GPU (guest memory)", guest);
    tlb_check_one("64 KiB alignment (guest memory now)", 0x10000, guest);
    tlb_check_one("2 MiB alignment", 0x200000, guest);
    pthread_t t;   // a thread of its own, so the title's main thread keeps its own affinity
    if (!pthread_create(&t, NULL, layout_check_main, NULL)) pthread_join(t, NULL);
}

static void mem_check(void) {
    char path[512];
    snprintf(path, sizeof path, "%smem-check.txt", ps5_data_dir());
    if (access(path, F_OK)) return;
    cpu_check();
    const int cpu = PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE;
    const int gpu = PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE;
    uint8_t *heap = malloc(MC_BYTES);
    mem_check_one("title heap (malloc)", heap);
    free(heap);
    int64_t phys;
    uint8_t *d = mc_direct(cpu, &phys);
    mem_check_one("direct memory, CPU only", d);
    if (d) sceKernelMunmap(d, MC_BYTES), sceKernelReleaseDirectMemory(phys, MC_BYTES);
    d = mc_direct(cpu | gpu, &phys);
    mem_check_one("direct memory, CPU+GPU (guest memory)", d);
    if (d) sceKernelMunmap(d, MC_BYTES), sceKernelReleaseDirectMemory(phys, MC_BYTES);
    layout_check();
}

static int title_main(int argc, char **argv, char **envp) {
    (void)envp;
    sampler_start();
#ifdef XC2_PGO_GENERATE
    pgo_start();
#endif
    mem_check();
    char answers[512], programs[512], done[512];
    snprintf(answers, sizeof answers, "%sseed-answers.bin", ps5_data_dir());
    snprintf(programs, sizeof programs, "%sseed-programs.bin", ps5_data_dir());
    if (!plat_file_exists(answers) || !plat_file_exists(programs)) return main(argc, argv);
    fprintf(stderr, "ps5: %s and %s found: preparing shaders instead of starting the game\n", answers, programs);
    ps5_notify("XC2 Recomp: preparing shaders. Keep the PC's translator server running; the title closes when done");
    char *args[] = {argc > 0 && argv && argv[0] ? argv[0] : (char *)"eboot.bin", (char *)"--prepare-shaders", NULL};
    int rc = main(2, args);
    snprintf(done, sizeof done, "%sseed-answers.done", ps5_data_dir());
    if (!rc && rename(answers, done) == 0)
        ps5_notify("XC2 Recomp: shaders prepared. Start the title again to play");
    else
        ps5_notify("XC2 Recomp: shader preparation failed. See logs/stderr.log");
    fprintf(stderr, "ps5: shader preparation ended with status %d\n", rc);
    return rc;
}

// After the other constructors (the default priority runs last): main is next.
__attribute__((constructor)) static void ps5_title_constructed(void) {
    ps5_main_hook = title_main;
    fprintf(stderr, "ps5: static constructors done; main is next\n");
}

void catchReturnFromMain(int status) {
    if (status) {
        char msg[256];
        snprintf(msg, sizeof msg, "XC2 Recomp stopped (status %d). See %slogs/xc2.log", status, ps5_data_dir());
        ps5_notify(msg);
    }
    plat_exit(status);
}
