// PS5 implementation of platform.h (memory, write watch and crashes are in ps5_mem.c). The console's kernel is FreeBSD's:
// pthreads, signals with FreeBSD's machine context, pthread-parked word waits in place of Linux's futex, POSIX files. What a title
// cannot do: start processes (no child processes, no restart), load libraries (RADV is linked in), use /proc. The
// clock is the TSC: a clock_gettime per call cost the PS2 ports ~15 ms a frame.
//
// Measured on the console (XC2PS5-probe-1, firmware 13.59): a signal reaches a thread spinning in user code in ~13 us
// and its handler can redirect it, so thread interruption works as on Linux; linux.c's fiber switch works unchanged; the
// title may use CPUs 0-12 and the affinity calls take a 16-byte set (FreeBSD's 32-byte cpuset_t gives ERANGE).
//
// SPDX-License-Identifier: MIT
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pthread_np.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/umtx.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <ps5platform/kernel.h>

#include "cfg.h"
#include "host.h"
#include "platform.h"
#include "ps5.h"

void ps5_alt_stack(void);                                // ps5_mem.c
int ps5_mem_write_begin(uint64_t addr, uint64_t n);     // ps5_mem.c
void ps5_mem_will_write(uint64_t addr, uint64_t n);     // ps5_mem.c
void ps5_mem_write_end(int slot);
void ps5_mem_describe(uint64_t addr, uint64_t n);
int sceKernelSendNotificationRequest(int device, void *request, size_t size, int blocking);
int sceKernelUsleep(unsigned int microseconds);
int sceSystemServiceLoadExec(const char *path, const char *const *argv);
int sceSystemServiceParamGetInt(int id, int *value);
int pthread_getname_np(pthread_t thread, char *name, size_t len);   // libkernel exports it; the SDK headers lack it

// ---- the title's folders and notifications

static char data_dir[256] = "/data/XC2/";
static char stderr_file[PLAT_PATH_MAX];

void ps5_set_data_dir(const char *dir) {
    size_t n = strlen(dir);
    snprintf(data_dir, sizeof data_dir, "%s%s", dir, n && dir[n - 1] == '/' ? "" : "/");
}

const char *ps5_data_dir(void) { return data_dir; }
void ps5_set_stderr_path(const char *path) { snprintf(stderr_file, sizeof stderr_file, "%s", path); }

void ps5_notify(const char *utf8) {
    struct { char reserved[45]; char message[3075]; } r;   // the layout of the payload SDK's notification samples
    memset(&r, 0, sizeof r);
    snprintf(r.message, sizeof r.message, "%s", utf8);
    sceKernelSendNotificationRequest(0, &r, sizeof r, 0);
}

// ---- threads

#define TITLE_CPUS 0x1fffull   // CPUs 0-12: six cores and one half of the seventh (its sibling, 13, is the system's)

struct PlatThread {
    pthread_t t;
    PlatThreadFn fn;
    void *arg;
    char name[32];
    int prio;
    void *stack;               // ps5_stack_alloc's, given back when the thread is joined
    size_t stack_total;
    struct PlatThread *next;   // the live threads, for plat_process_affinity
};

static PlatMutex live_lock = PLAT_MUTEX_INIT;
static PlatThread *live;
static pthread_t main_thread;
static uint64_t start_tsc;

static void live_add(PlatThread *t) {
    plat_mutex_lock(&live_lock);
    t->next = live, live = t;
    plat_mutex_unlock(&live_lock);
}

static void live_remove(PlatThread *t) {
    plat_mutex_lock(&live_lock);
    for (PlatThread **p = &live; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            break;
        }
    plat_mutex_unlock(&live_lock);
}

static void layout_start(PlatThread *t);   // thread placement, below

static void *thread_main(void *p) {
    PlatThread *t = p;
    ps5_alt_stack();
    if (t->name[0]) pthread_set_name_np(pthread_self(), t->name);
    layout_start(t);
    t->fn(t->arg);
    return NULL;
}

PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name) { return plat_thread_new_ex(fn, arg, name, 0); }

PlatThread *plat_thread_new_ex(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fn = fn, t->arg = arg;
    if (name) snprintf(t->name, sizeof t->name, "%s", name);
    // Our own stack from direct memory, backed as it grows: pthread's comes from flexible memory, all committed
    t->stack = ps5_stack_alloc(stack ? stack : PLAT_STACK_DEFAULT, &t->stack_total);
    if (!t->stack) {
        free(t);
        return NULL;
    }
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstack(&a, t->stack, t->stack_total);
    live_add(t);
    int e = pthread_create(&t->t, &a, thread_main, t);
    pthread_attr_destroy(&a);
    if (e) {
        live_remove(t);
        ps5_stack_free(t->stack, t->stack_total);
        free(t);
        return NULL;
    }
    return t;
}

int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *t = plat_thread_new_ex(fn, arg, name, stack);
    if (t) plat_thread_detach(t);
    return t != NULL;
}

void plat_thread_join(PlatThread *t) {
    pthread_join(t->t, NULL);
    live_remove(t);
    ps5_stack_free(t->stack, t->stack_total);
    free(t);
}

int plat_thread_join_ns(PlatThread *t, uint64_t ns) {
    struct timespec at;
    clock_gettime(CLOCK_REALTIME, &at);   // pthread_timedjoin_np takes a CLOCK_REALTIME deadline
    uint64_t end = (uint64_t)at.tv_sec * 1000000000u + (uint64_t)at.tv_nsec + ns;
    at.tv_sec = (time_t)(end / 1000000000u), at.tv_nsec = (long)(end % 1000000000u);
    if (pthread_timedjoin_np(t->t, NULL, &at)) return 0;
    live_remove(t);
    ps5_stack_free(t->stack, t->stack_total);
    free(t);
    return 1;
}

// The thread keeps using t->fn and t->arg, so the struct stays allocated (and listed: plat_process_affinity may set
// the mask of a thread that ended, which the kernel refuses harmlessly). Its stack is not given back: nothing tells
// when the thread is off it. Detached threads are few (helpers that run once).
void plat_thread_detach(PlatThread *t) { pthread_detach(t->t); }

// The console's affinity calls take 16 bytes: one 64-bit mask and padding.
static uint64_t affinity_get(pthread_t th) {
    uint64_t set[2] = {0, 0};
    return pthread_getaffinity_np(th, sizeof set, (cpuset_t *)(void *)set) ? 0 : set[0];
}

static int affinity_set(pthread_t th, uint64_t mask) {
    uint64_t set[2] = {mask & TITLE_CPUS, 0};
    return set[0] && !pthread_setaffinity_np(th, sizeof set, (cpuset_t *)(void *)set);
}

uint64_t plat_thread_affinity(PlatThread *t, uint64_t mask) {
    pthread_t th = t ? t->t : pthread_self();
    uint64_t prev = affinity_get(th);
    return prev && affinity_set(th, mask) ? prev : 0;
}

uint32_t plat_cpu_count(void) { return (uint32_t)__builtin_popcountll(TITLE_CPUS); }

// CPUs 2k and 2k+1 are one core's two threads.
int plat_cpu_cores(uint64_t *all, uint64_t *first) {
    *all = TITLE_CPUS;
    *first = TITLE_CPUS & 0x5555555555555555ull;
    return __builtin_popcountll(*first);
}

int plat_process_affinity(uint64_t mask) {
    int ok = affinity_set(main_thread, mask);
    plat_mutex_lock(&live_lock);
    for (PlatThread *t = live; t; t = t->next) affinity_set(t->t, mask);
    plat_mutex_unlock(&live_lock);
    return ok;
}

// ---- thread placement (XC2_CPU_LAYOUT, cpu_layout in xc2.ini). The console's CPU is two clusters of four Zen 2
// cores with two threads each: CPUs 0-7 share one 4 MiB L3 and CPUs 8-15 another, and CPUs 2k and 2k+1 are one core's
// two threads. A cache line moving between the clusters goes through the memory fabric, several times slower than
// inside one. The title has CPUs 0-12; the kernel places its threads freely.
//   off  the kernel places every thread (the default).
//   ccx  the game's threads, the replay and every thread not listed as background keep to the first cluster, where
//        the main and render threads, the job workers and the replay hand their data over through one L3; the
//        background threads (shader translation, pipeline builds, preloads, diagnostics) keep to the second.
//   pin  as ccx, and the render, main and replay threads get a core each (CPUs 0, 2 and 4), whose second threads
//        (1, 3, 5) only the light threads (presentation, completion, copy helpers, audio) share; the other game
//        threads get core 3 (CPUs 6, 7) and the second cluster.
// With XC2_AB set (ab in xc2.ini) the layout holds in the B blocks only, so one run compares it with the kernel's
// placement (tools/ab_summary.py). perf.c cpu_placement calls ps5_cpu_layout_frame on every present, on the render
// thread, which is how the render thread is known.
enum { LAYOUT_OFF, LAYOUT_CCX, LAYOUT_PIN };
#define CPUS_CCX0 0xffull
#define CPUS_CCX1 (TITLE_CPUS & ~CPUS_CCX0)
static int layout_mode = -1, layout_applied = -1;
static pthread_t render_thread;
static volatile int have_render;

static int background_name(const char *n) {
    static const char *const bg[] = {"xlate", "pipe worker", "pipe prewarm", "pipe autosave", "lib prebuild",
                                     "lib warm", "prewarm", "shader prewarm", "shader prepare", "use preload",
                                     "perfmon", "hang_watch", "stack sampler", "save commit", "screenshot",
                                     "flight dump", "callcap", "writer", "reap"};
    for (size_t i = 0; i < sizeof bg / sizeof *bg; i++)
        if (!strcmp(n, bg[i])) return 1;
    return 0;
}

// The CPUs a thread named n may use under layout m; render says it is the render thread.
static uint64_t layout_mask(int m, const char *n, int render) {
    if (m == LAYOUT_OFF) return TITLE_CPUS;
    if (background_name(n)) return CPUS_CCX1;
    if (m == LAYOUT_CCX) return CPUS_CCX0;
    if (render) return 1ull << 0;
    if (!strcmp(n, "guest main")) return 1ull << 2;
    if (!strcmp(n, "vk replay")) return 1ull << 4;
    if (!strncmp(n, "guest ", 6)) return 0xc0ull | CPUS_CCX1;
    return 0x2aull | 0xc0ull;   // light threads: the hot cores' second threads and core 3
}

static void layout_place(PlatThread *t, int m) {
    int render = __atomic_load_n(&have_render, __ATOMIC_ACQUIRE) && pthread_equal(t->t, render_thread);
    affinity_set(t->t, layout_mask(m, t->name, render));
}

void ps5_cpu_layout_frame(int b) {
    if (layout_mode < 0) {
        const char *e = cfg_get("XC2_CPU_LAYOUT");
        layout_mode = !e || !*e || !strcmp(e, "off") ? LAYOUT_OFF : !strcmp(e, "pin") ? LAYOUT_PIN
                    : !strcmp(e, "ccx") ? LAYOUT_CCX : LAYOUT_OFF;
        if (e && *e && strcmp(e, "off") && layout_mode == LAYOUT_OFF)
            fprintf(stderr, "platform: cpu_layout '%s' unknown (off, ccx, pin): off\n", e);
        else if (layout_mode != LAYOUT_OFF)
            rt_log("cpu: layout %s%s (XC2_CPU_LAYOUT)", layout_mode == LAYOUT_PIN ? "pin" : "ccx",
                   cfg_get("XC2_AB") && *cfg_get("XC2_AB") ? ", in the A/B test's B blocks only" : "");
    }
    if (layout_mode == LAYOUT_OFF) return;
    if (!__atomic_load_n(&have_render, __ATOMIC_ACQUIRE)) {
        render_thread = pthread_self();
        __atomic_store_n(&have_render, 1, __ATOMIC_RELEASE);
    }
    const char *ab = cfg_get("XC2_AB");
    int m = ab && *ab && !b ? LAYOUT_OFF : layout_mode;
    if (m == layout_applied) return;
    plat_mutex_lock(&live_lock);
    __atomic_store_n(&layout_applied, m, __ATOMIC_RELEASE);
    for (PlatThread *t = live; t; t = t->next) layout_place(t, m);
    plat_mutex_unlock(&live_lock);
}

// A thread that starts after the layout was applied takes its place itself.
static void layout_start(PlatThread *t) {
    int m = __atomic_load_n(&layout_applied, __ATOMIC_ACQUIRE);
    if (m > LAYOUT_OFF) layout_place(t, m);
}

// The console answers pthread_getcpuclockid with the caller's clock for every thread (mkw-pit-stop docs/ps5/ps5.md),
// so another thread's CPU time is not known here.
uint64_t plat_thread_cpu_ns(uint32_t tid) {
    (void)tid;
    return 0;
}

PlatThreadQ *plat_thread_q_self(void) { return NULL; }
uint64_t plat_thread_q_ns(PlatThreadQ *q) {
    (void)q;
    return 0;
}

// Priorities are kept but not applied: every thread runs at the title's priority (700). mkw-pit-stop measured its
// threads at the priorities they ask for slower than at the title's (docs/ps5/ps5.md, MKW_THREAD_PRIO); measure ours
// before turning this on.
static __thread int my_prio;
void plat_thread_priority(int prio) { my_prio = prio; }
void plat_thread_set_priority(PlatThread *t, int prio) { t->prio = prio; }
int plat_thread_priority_get(void) { return my_prio; }
void plat_yield(void) { sched_yield(); }

void plat_thread_name(char *out, size_t cap) {
    if (!cap) return;
    out[0] = 0;
    char b[32];
    if (!pthread_getname_np(pthread_self(), b, sizeof b)) snprintf(out, cap, "%s", b);
}

uint32_t plat_thread_id(void) {
    static __thread uint32_t tid;
    if (!tid) tid = (uint32_t)pthread_getthreadid_np();
    return tid;
}

// ---- host stacks for a hang report (crash.c crash_hang_report): each live thread of ours, in turn, runs a signal
// handler that records where it is and follows its frame pointers (every title object is built with them) while they
// stay inside the thread's own stack, so a frame of a system library without them ends the walk instead of misleading
// it. The Windows build unwinds suspended threads (kernel.c dump_host_stack); a title cannot suspend a thread, and the
// guest thread list alone does not show where the renderer's own threads wait.
#define STACK_SIG SIGUSR2
#define STACK_FRAMES 16

static struct {
    uint64_t lo, hi;                       // the target's stack, set before the signal
    uint64_t pc[STACK_FRAMES];
    volatile int32_t n, done;
} stack_snap;

static void stack_handler(int sig, siginfo_t *si, void *uc) {
    (void)sig, (void)si;
    ucontext_t *u = uc;
    int n = 0;
    stack_snap.pc[n++] = (uint64_t)u->uc_mcontext.mc_rip;
    uint64_t fp = (uint64_t)u->uc_mcontext.mc_rbp;
    while (n < STACK_FRAMES && !(fp & 7) && fp >= stack_snap.lo && fp + 16 <= stack_snap.hi) {
        uint64_t next = ((const uint64_t *)(uintptr_t)fp)[0], ret = ((const uint64_t *)(uintptr_t)fp)[1];
        if (!ret) break;
        stack_snap.pc[n++] = ret;
        if (next <= fp) break;
        fp = next;
    }
    stack_snap.n = n;
    __atomic_store_n(&stack_snap.done, 1, __ATOMIC_RELEASE);
}

void ps5_host_stacks(void (*out)(void *ctx, const char *line), void *ctx) {
    static int installed;
    if (!installed) {
        struct sigaction sa = {.sa_sigaction = stack_handler, .sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK};
        sigemptyset(&sa.sa_mask);
        if (sigaction(STACK_SIG, &sa, NULL)) {
            out(ctx, "no host stacks: the signal handler could not be installed");
            return;
        }
        installed = 1;
    }
    uint64_t base = (uint64_t)plat_exe_base();
    char line[640];
    // No lock: a hung thread may hold live_lock's neighbours, and the list only grows at its head (a thread joined
    // meanwhile is a risk a hang report takes)
    for (PlatThread *t = __atomic_load_n(&live, __ATOMIC_ACQUIRE); t; t = t->next) {
        if (pthread_equal(t->t, pthread_self())) continue;
        stack_snap.lo = (uint64_t)(uintptr_t)t->stack;
        stack_snap.hi = t->stack ? stack_snap.lo + t->stack_total : 0;
        stack_snap.n = 0;
        __atomic_store_n(&stack_snap.done, 0, __ATOMIC_RELEASE);
        int k = snprintf(line, sizeof line, "%s:", t->name[0] ? t->name : "(unnamed)");
        if (pthread_kill(t->t, STACK_SIG)) {
            snprintf(line + k, sizeof line - (size_t)k, " not signalled");
            out(ctx, line);
            continue;
        }
        uint64_t end = plat_now_ns() + 100000000ull;   // 100 ms: a thread in the kernel takes the signal when it returns
        while (!__atomic_load_n(&stack_snap.done, __ATOMIC_ACQUIRE) && plat_now_ns() < end) plat_sleep_ms(1);
        if (!__atomic_load_n(&stack_snap.done, __ATOMIC_ACQUIRE)) {
            snprintf(line + k, sizeof line - (size_t)k, " did not answer in 100 ms");
            out(ctx, line);
            __atomic_store_n(&stack_snap.done, 1, __ATOMIC_RELEASE);   // a late answer writes into a finished entry
            continue;
        }
        for (int i = 0; i < stack_snap.n && k < (int)sizeof line - 32; i++) {
            uint64_t a = stack_snap.pc[i];
            k += a >= base && a - base < (1ull << 32) ? snprintf(line + k, sizeof line - (size_t)k, " +%#llx", (unsigned long long)(a - base))
                                                      : snprintf(line + k, sizeof line - (size_t)k, " %#llx", (unsigned long long)a);
        }
        out(ctx, line);
    }
}

// ---- thread interruption: linux.c's signal handshake, with FreeBSD's machine context. SIGUSR1 is the signal the
// console probe measured.

enum { INTR_IDLE, INTR_REQ, INTR_STOPPED, INTR_GO };
#define INTR_WAIT_NS 200000u
#define INTR_SIG SIGUSR1

struct PlatIntr {
    pthread_t pt;
    volatile int32_t state;
    uint64_t rip, rsp, to;
};

static __thread PlatIntr *intr_me;
static volatile int intr_ready;

static void intr_handler(int sig, siginfo_t *si, void *uc) {
    (void)sig, (void)si;
    PlatIntr *t = intr_me;
    ucontext_t *u = uc;
    if (!t) return;
    t->rip = (uint64_t)u->uc_mcontext.mc_rip;
    t->rsp = (uint64_t)u->uc_mcontext.mc_rsp;
    int32_t req = INTR_REQ;
    if (!__atomic_compare_exchange_n(&t->state, &req, INTR_STOPPED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != INTR_GO) plat_pause();
    if (t->to) u->uc_mcontext.mc_rip = (register_t)t->to;
    __atomic_store_n(&t->state, INTR_IDLE, __ATOMIC_RELEASE);
}

PlatIntr *plat_intr_self(void) {
    static PlatMutex install = PLAT_MUTEX_INIT;
    if (!__atomic_load_n(&intr_ready, __ATOMIC_ACQUIRE)) {
        plat_mutex_lock(&install);
        if (!intr_ready) {
            struct sigaction sa = {.sa_sigaction = intr_handler, .sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK};
            sigemptyset(&sa.sa_mask);
            if (!sigaction(INTR_SIG, &sa, NULL)) __atomic_store_n(&intr_ready, 1, __ATOMIC_RELEASE);
        }
        plat_mutex_unlock(&install);
    }
    if (!intr_ready) return NULL;
    PlatIntr *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->pt = pthread_self();
    intr_me = t;
    return t;
}

void plat_intr_free(PlatIntr *t) {
    if (!t) return;
    if (intr_me == t) intr_me = NULL;
    free(t);
}

int plat_intr_stop(PlatIntr *t, uint64_t *rip, uint64_t *rsp) {
    int32_t idle = INTR_IDLE;
    if (!__atomic_compare_exchange_n(&t->state, &idle, INTR_REQ, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    if (pthread_kill(t->pt, INTR_SIG)) {
        __atomic_store_n(&t->state, INTR_IDLE, __ATOMIC_RELEASE);
        return 0;
    }
    uint64_t end = plat_now_ns() + INTR_WAIT_NS;
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != INTR_STOPPED) {
        if (plat_now_ns() < end) {
            plat_pause();
            continue;
        }
        int32_t req = INTR_REQ;
        if (__atomic_compare_exchange_n(&t->state, &req, INTR_IDLE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    }
    *rip = t->rip;
    *rsp = t->rsp;
    return 1;
}

int plat_intr_resume(PlatIntr *t, uint64_t to) {
    t->to = to;
    __atomic_store_n(&t->state, INTR_GO, __ATOMIC_RELEASE);
    return 1;
}

// ---- fibers: linux.c's stack switch, unchanged (pure x86-64; checked on the console by XC2PS5-probe-1).

struct PlatFiber {
    void *sp;
    void *stack;
    size_t size;
};

void plat_fiber_swap(void **save, void *load);
void plat_fiber_entry(void);
__asm__(".text\n"
        ".globl plat_fiber_swap\n"
        ".type plat_fiber_swap, @function\n"
        ".p2align 4\n"
        "plat_fiber_swap:\n"
        "    .cfi_startproc\n"
        "    pushq %rbp\n"
        "    pushq %rbx\n"
        "    pushq %r12\n"
        "    pushq %r13\n"
        "    pushq %r14\n"
        "    pushq %r15\n"
        "    subq $16, %rsp\n"
        "    stmxcsr 8(%rsp)\n"
        "    fnstcw (%rsp)\n"
        "    movq %rsp, (%rdi)\n"
        "    movq %rsi, %rsp\n"
        "    fldcw (%rsp)\n"
        "    ldmxcsr 8(%rsp)\n"
        "    addq $16, %rsp\n"
        "    popq %r15\n"
        "    popq %r14\n"
        "    popq %r13\n"
        "    popq %r12\n"
        "    popq %rbx\n"
        "    popq %rbp\n"
        "    ret\n"
        "    .cfi_endproc\n"
        ".size plat_fiber_swap, .-plat_fiber_swap\n"
        ".globl plat_fiber_entry\n"
        ".type plat_fiber_entry, @function\n"
        ".p2align 4\n"
        "plat_fiber_entry:\n"
        "    movq %r13, %rdi\n"
        "    callq *%r12\n"
        "    ud2\n"
        ".size plat_fiber_entry, .-plat_fiber_entry\n");

static __thread PlatFiber *fiber_cur;
static __thread PlatFiber fiber_own;

PlatFiber *plat_fiber_self(void) {
    if (!fiber_cur) fiber_cur = &fiber_own;
    return fiber_cur;
}

void plat_fiber_unself(void) { fiber_cur = NULL; }

// A fiber's stack comes from ps5_stack_alloc, as a thread's: direct memory that grows on demand. An mmap'd stack is
// flexible memory, committed whole, and the 256 MiB the kernel asks for (kernel.c HOST_STACK) left no room for a second
// fiber (XC2PS5-test-bridge2: "cannot create a host fiber" at frame 37). The reservation is capped at PS5_FIBER_STACK:
// the stack range holds 16 GiB, shared with the threads.
#define PS5_FIBER_STACK (32ull << 20)

PlatFiber *plat_fiber_new(size_t stack, void (*fn)(void *arg), void *arg) {
    PlatFiber *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    size_t total = 0;
    void *m = ps5_stack_alloc(stack < PS5_FIBER_STACK ? stack : PS5_FIBER_STACK, &total);
    if (!m) {
        fprintf(stderr, "platform: no stack for a fiber (%zu MiB asked)\n", stack >> 20);
        free(f);
        return NULL;
    }
    stack = total;   // the guard unit at the bottom is never backed, so an overflow faults
    f->stack = m, f->size = stack;
    uint64_t *top = (uint64_t *)(((uintptr_t)m + stack) & ~(uintptr_t)15);
    uint64_t *sp = top - 11;   // as linux.c: fpu state, r15, r14, r13, r12, rbx, rbp, return address, 2 words of padding
    sp[0] = 0x037f;
    sp[1] = 0x1f80;
    sp[2] = sp[3] = 0;
    sp[4] = (uint64_t)(uintptr_t)arg;
    sp[5] = (uint64_t)(uintptr_t)fn;
    sp[6] = sp[7] = 0;
    sp[8] = (uint64_t)(uintptr_t)plat_fiber_entry;
    sp[9] = sp[10] = 0;
    f->sp = sp;
    return f;
}

void plat_fiber_switch(PlatFiber *to) {
    PlatFiber *from = fiber_cur;
    fiber_cur = to;
    plat_fiber_swap(&from->sp, to->sp);
}

void plat_fiber_free(PlatFiber *f) {
    if (!f) return;
    if (f->stack) ps5_stack_free(f->stack, f->size);
    free(f);
}

// ---- time: the TSC, at sceKernelGetTscFrequency (1.596 GHz on the console)

static PlatScale tsc_ns;
static uint64_t tsc_hz;

// At the first constructor priority, and on demand: other constructors read the clock (main.c tick_scale_init divides
// by plat_counter_hz), and constructors of one priority run in no fixed order. The first start of the runtime title
// stopped on a division by zero there (XC2PS5-probe-4c).
static void time_init(void) {
    if (__atomic_load_n(&tsc_hz, __ATOMIC_ACQUIRE)) return;
    uint64_t hz = sceKernelGetTscFrequency();
    if (!hz) hz = 1000000000u;
    tsc_ns = plat_scale(1000000000u, hz);
    start_tsc = __builtin_ia32_rdtsc();
    main_thread = pthread_self();
    __atomic_store_n(&tsc_hz, hz, __ATOMIC_RELEASE);
}

__attribute__((constructor(101))) static void time_init_early(void) { time_init(); }

uint64_t plat_now_ns(void) { return plat_scaled(tsc_ns, __builtin_ia32_rdtsc()); }
uint64_t plat_counter(void) { return __builtin_ia32_rdtsc(); }

uint64_t plat_counter_hz(void) {
    time_init();
    return tsc_hz;
}
void plat_timer_1ms(void) {}
int plat_no_power_throttling(void) { return 0; }

#define PLAT_SPIN_NS 100000u

static void nap_ns(uint64_t ns) {
    struct timespec ts = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

void plat_sleep_ns(uint64_t ns) {
    uint64_t end = plat_now_ns() + ns;
    if (ns > PLAT_SPIN_NS) nap_ns(ns - PLAT_SPIN_NS);
    while (plat_now_ns() < end) sched_yield();
}

void plat_wait_ns(uint64_t ns) { nap_ns(ns); }
void plat_sleep_ms(uint32_t ms) { nap_ns((uint64_t)ms * 1000000u); }

// ---- locks: linux.c's reader-writer word and sequence-number condition variable, on waits for a 32-bit word to change
// (what Linux's futex gives), here parked on pthread condition variables (word_wait).

#define LK_W 0x80000000u
#define LK_S 0x40000000u
#define LK_R 0x3fffffffu
#define LK_SPINS 64

// Sleeps while *w == val, at most ns (0: no limit); 0 on timeout. Not _umtx_op: on the console its private waits lost
// wakes (XC2PS5-test-wake logged hundreds a minute, recovered by the bounded sleeps below), so a waiter parks on a
// pthread condition variable of a bucket chosen by the word's address. It looks at the word under the bucket's mutex,
// and a waker takes that mutex after changing the word, so no wake falls between the look and the sleep. A waker wakes
// the whole bucket: the others find their words unchanged and sleep again.
#define PARK_N 64
static struct { pthread_mutex_t m; pthread_cond_t c; } park[PARK_N];
static pthread_once_t park_once = PTHREAD_ONCE_INIT;

static void park_init(void) {
    for (int i = 0; i < PARK_N; i++) {
        pthread_mutex_init(&park[i].m, NULL);
        pthread_cond_init(&park[i].c, NULL);
    }
}

static inline int park_of(volatile uint32_t *w) { return (int)(((uintptr_t)w >> 4) * 0x9E3779B1u >> 26) & (PARK_N - 1); }

static int word_wait(volatile uint32_t *w, uint32_t val, uint64_t ns) {
    pthread_once(&park_once, park_init);
    int b = park_of(w), woken = 1;
    pthread_mutex_lock(&park[b].m);
    if (__atomic_load_n(w, __ATOMIC_ACQUIRE) == val) {
        if (!ns) {
            pthread_cond_wait(&park[b].c, &park[b].m);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t t = (uint64_t)ts.tv_nsec + ns % 1000000000u;
            ts.tv_sec += (time_t)(ns / 1000000000u + t / 1000000000u);
            ts.tv_nsec = (long)(t % 1000000000u);
            woken = pthread_cond_timedwait(&park[b].c, &park[b].m, &ts) != ETIMEDOUT;
        }
    }
    pthread_mutex_unlock(&park[b].m);
    return woken;
}

static void word_wake(volatile uint32_t *w, int n) {
    (void)n;   // a bucket holds the waiters of other words too: all of them wake and look again
    pthread_once(&park_once, park_init);
    int b = park_of(w);
    pthread_mutex_lock(&park[b].m);
    pthread_cond_broadcast(&park[b].c);
    pthread_mutex_unlock(&park[b].m);
}

// The waits of the locks and condition variables below never sleep unbounded: each sleeps at most BOUNDED_NS and is
// then taken as woken (the callers look at the word again, as after any wake). XC2PS5-test-hang's hang report found the
// renderer's replay and present threads both asleep on the same lock (runtime/vk_backend.c, vk_present_drain and
// present_main) with no thread inside it, and play went on when the report's signal broke their sleep: a wake was lost
// on the console. A bounded sleep that ends with the word changed is such a lost wake: counted, the first ones logged.
#define BOUNDED_NS 20000000ull
static volatile int32_t lost_wakes;

static void word_wait_bounded(volatile uint32_t *w, uint32_t val) {
    if (word_wait(w, val, BOUNDED_NS) || __atomic_load_n(w, __ATOMIC_RELAXED) == val) return;
    int32_t n = __atomic_add_fetch(&lost_wakes, 1, __ATOMIC_RELAXED);
    if (n <= 8 || !(n & (n - 1)))
        fprintf(stderr, "platform: a wait on %p outlived a change of its word (%d so far): a lost wake, recovered\n",
                (void *)w, n);
}

static inline volatile uint32_t *lk(PlatMutex *m) { return (volatile uint32_t *)&m->p; }

static void lk_sleep(volatile uint32_t *w, uint32_t s) {
    if (!(s & LK_S) && !__atomic_compare_exchange_n(w, &s, s | LK_S, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    word_wait_bounded(w, s | LK_S);
}

static void lk_wake(volatile uint32_t *w) {
    __atomic_fetch_and(w, ~LK_S, __ATOMIC_RELAXED);
    word_wake(w, 0x7fffffff);
}

void plat_mutex_init(PlatMutex *m) { m->p = 0; }

int plat_mutex_trylock(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
    while (!(s & (LK_W | LK_R)))
        if (__atomic_compare_exchange_n(w, &s, s | LK_W, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
    return 0;
}

void plat_mutex_lock(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    for (int spin = 0;; spin++) {
        uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
        if (!(s & (LK_W | LK_R))) {
            if (__atomic_compare_exchange_n(w, &s, s | LK_W, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
            continue;
        }
        if (spin < LK_SPINS) plat_pause();
        else lk_sleep(w, s);
    }
}

void plat_mutex_unlock(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_fetch_and(w, ~LK_W, __ATOMIC_RELEASE);
    if (s & LK_S) lk_wake(w);
}

int plat_mutex_trylock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
    while (!(s & (LK_W | LK_S)))
        if (__atomic_compare_exchange_n(w, &s, s + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
    return 0;
}

void plat_mutex_lock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    for (int spin = 0;; spin++) {
        uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
        if (!(s & (LK_W | LK_S))) {
            if (__atomic_compare_exchange_n(w, &s, s + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
            continue;
        }
        if (spin < LK_SPINS) plat_pause();
        else lk_sleep(w, s);
    }
}

void plat_mutex_unlock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_sub_fetch(w, 1, __ATOMIC_RELEASE);
    if (!(s & LK_R) && (s & LK_S)) lk_wake(w);
}

static inline volatile uint32_t *cv(PlatCond *c) { return (volatile uint32_t *)&c->p; }

void plat_cond_init(PlatCond *c) { c->p = 0; }

void plat_cond_wait(PlatCond *c, PlatMutex *m) {
    uint32_t seq = __atomic_load_n(cv(c), __ATOMIC_RELAXED);
    plat_mutex_unlock(m);
    word_wait_bounded(cv(c), seq);
    plat_mutex_lock(m);
}

int plat_cond_wait_ns(PlatCond *c, PlatMutex *m, uint64_t ns) {
    uint32_t seq = __atomic_load_n(cv(c), __ATOMIC_RELAXED);
    plat_mutex_unlock(m);
    int woken = ns ? word_wait(cv(c), seq, ns) : 0;
    plat_mutex_lock(m);
    return woken;
}

void plat_cond_signal(PlatCond *c) {
    __atomic_add_fetch(cv(c), 1, __ATOMIC_RELEASE);
    word_wake(cv(c), 1);
}

void plat_cond_broadcast(PlatCond *c) {
    __atomic_add_fetch(cv(c), 1, __ATOMIC_RELEASE);
    word_wake(cv(c), 0x7fffffff);
}

// ---- files. A title has no working directory: relative paths are under the data folder.

static int remote_program(const char *exe);   // child processes, below

// path, made absolute against the data folder when it is relative, in buf.
static const char *abs_path(const char *path, char *buf, size_t cap) {
    if (path[0] == '/') return path;
    snprintf(buf, cap, "%s%s", data_dir, path);
    return buf;
}
#define ABS(p) char p##_abs[PLAT_PATH_MAX]; p = abs_path(p, p##_abs, sizeof p##_abs)

int plat_file_exists(const char *path) {
    if (remote_program(path)) return 1;   // a translation server (plat_child_start) stands in for the program
    ABS(path);
    struct stat st;
    return !stat(path, &st) && !S_ISDIR(st.st_mode);
}

int plat_dir_exists(const char *path) {
    ABS(path);
    struct stat st;
    return !stat(path, &st) && S_ISDIR(st.st_mode);
}

int plat_full_path(const char *path, char *out, size_t cap) {
    if (path[0] == '/') return snprintf(out, cap, "%s", path) < (int)cap;
    return snprintf(out, cap, "%s%s", data_dir, path) < (int)cap;
}

void plat_file_mkdir_p(const char *path) {
    char tmp[PLAT_PATH_MAX];
    ABS(path);
    if (snprintf(tmp, sizeof tmp, "%s", path) >= (int)sizeof tmp) return;
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/' || *p == '\\') {
            char c = *p;
            *p = 0;
            mkdir(tmp, 0755);
            *p = c;
        }
    mkdir(tmp, 0755);
}

static int write_all(int fd, const void *data, size_t n) {
    const uint8_t *p = data;
    while (n) {
        ssize_t k = write(fd, p, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        p += k, n -= (size_t)k;
    }
    return 1;
}

uint8_t *plat_file_read(const char *path, uint64_t *size) {
    ABS(path);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    uint8_t *buf = NULL;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < (1ll << 30)) {
        buf = malloc((size_t)st.st_size + 1);
        size_t got = 0;
        while (buf && got < (size_t)st.st_size) {
            ssize_t k = read(fd, buf + got, (size_t)st.st_size - got);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            got += (size_t)k;
        }
        if (buf && got != (size_t)st.st_size) free(buf), buf = NULL;
        if (buf) buf[st.st_size] = 0, *size = (uint64_t)st.st_size;
    }
    close(fd);
    return buf;
}

int plat_file_write(const char *path, const void *data, size_t n) {
    ABS(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return 0;
    int ok = write_all(fd, data, n);
    return close(fd) == 0 && ok;
}

// ---- log writes off the calling thread
// A write to /data can block for many milliseconds, and the log is written from every thread, the render thread and
// threads holding the kernel's lock among them (stack samples: the render thread inside rt_log for 38 % of a run). The
// log file (plat_append_write) and main.c's stderr copy (ps5_log_write) go into a 4 MiB queue of records, fd + length
// + bytes, that one thread writes out in order. A record that does not fit is written by the caller, as before. The
// queue is drained before the title closes (plat_exit).
#define LOGQ_BYTES (4u << 20)
static uint8_t *logq_buf;
static size_t logq_head, logq_tail;   // bytes queued: tail - head (both run on; index modulo LOGQ_BYTES)
static volatile int logq_busy;         // the writer holds records taken from the queue
static pthread_mutex_t logq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t logq_cond = PTHREAD_COND_INITIALIZER;
static pthread_once_t logq_once = PTHREAD_ONCE_INIT;
static int logq_on;

static void logq_copy_in(const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n;) {
        size_t pos = (logq_tail + i) % LOGQ_BYTES, k = n - i < LOGQ_BYTES - pos ? n - i : LOGQ_BYTES - pos;
        memcpy(logq_buf + pos, b + i, k);
        i += k;
    }
    logq_tail += n;
}

static void logq_copy_out(void *p, size_t n) {
    uint8_t *b = p;
    for (size_t i = 0; i < n;) {
        size_t pos = (logq_head + i) % LOGQ_BYTES, k = n - i < LOGQ_BYTES - pos ? n - i : LOGQ_BYTES - pos;
        memcpy(b + i, logq_buf + pos, k);
        i += k;
    }
    logq_head += n;
}

static void *logq_main(void *arg) {
    (void)arg;
    pthread_set_name_np(pthread_self(), "log writer");
    static uint8_t batch[256 << 10];
    for (;;) {
        pthread_mutex_lock(&logq_lock);
        while (logq_tail == logq_head) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50000000;   // a bounded wait: a lost wake costs 50 ms of latency, not the log
            if (ts.tv_nsec >= 1000000000) ts.tv_sec++, ts.tv_nsec -= 1000000000;
            pthread_cond_timedwait(&logq_cond, &logq_lock, &ts);
        }
        // Whole records, up to the batch's size (a record larger than it was written by its caller)
        size_t got = 0;
        while (logq_tail - logq_head >= 8) {
            uint32_t hdr[2];
            size_t h0 = logq_head;
            logq_copy_out(hdr, 8);
            if (got + 8 + hdr[1] > sizeof batch) {
                logq_head = h0;
                break;
            }
            memcpy(batch + got, hdr, 8);
            logq_copy_out(batch + got + 8, hdr[1]);
            got += 8 + hdr[1];
        }
        logq_busy = 1;
        pthread_mutex_unlock(&logq_lock);
        for (size_t i = 0; i < got;) {
            uint32_t hdr[2];
            memcpy(hdr, batch + i, 8);
            write_all((int)hdr[0], batch + i + 8, hdr[1]);
            i += 8 + hdr[1];
        }
        logq_busy = 0;
    }
    return NULL;
}

static void logq_start(void) {
    logq_buf = malloc(LOGQ_BYTES);
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    logq_on = logq_buf && !pthread_create(&t, &a, logq_main, NULL);
    pthread_attr_destroy(&a);
}

void ps5_log_write(int fd, const void *p, size_t n) {
    if (!n) return;
    pthread_once(&logq_once, logq_start);
    if (logq_on && n <= (64u << 10)) {
        pthread_mutex_lock(&logq_lock);
        if (LOGQ_BYTES - (logq_tail - logq_head) >= 8 + n) {
            uint32_t hdr[2] = {(uint32_t)fd, (uint32_t)n};
            logq_copy_in(hdr, 8);
            logq_copy_in(p, n);
            pthread_cond_signal(&logq_cond);
            pthread_mutex_unlock(&logq_lock);
            return;
        }
        pthread_mutex_unlock(&logq_lock);
    }
    write_all(fd, p, n);   // no writer, a record too large, or a full queue
}

// The stderr log file (ps5_title.c stderr_start), for main.c's copy of the log; -1 while stderr is the file itself.
static int stderr_log_fd = -1;
void ps5_set_stderr_log_fd(int fd) { stderr_log_fd = fd; }

void ps5_log_stderr(const void *p, size_t n) {
    if (stderr_log_fd >= 0) ps5_log_write(stderr_log_fd, p, n);
    else fwrite(p, 1, n, stderr);
}

// Waits until the writer has written everything queued, for at most 2 s.
static void logq_drain(void) {
    if (!logq_on) return;
    for (int i = 0; i < 2000; i++) {
        pthread_mutex_lock(&logq_lock);
        int empty = logq_tail == logq_head;
        pthread_cond_signal(&logq_cond);
        pthread_mutex_unlock(&logq_lock);
        if (empty && !logq_busy) return;
        usleep(1000);
    }
}

PlatAppend *plat_append_open(const char *path) {
    ABS(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
    return fd < 0 ? NULL : (PlatAppend *)(intptr_t)(fd + 1);
}

int plat_append_write(PlatAppend *f, const void *data, size_t n) {
    ps5_log_write((int)(intptr_t)f - 1, data, n);
    return 1;
}

static void sync_dir_of(const char *path) {
    char dir[PLAT_PATH_MAX];
    if (snprintf(dir, sizeof dir, "%s", path) >= (int)sizeof dir) return;
    char *slash = strrchr(dir, '/');
    if (!slash) return;
    if (slash == dir) slash[1] = 0;
    else *slash = 0;
    int fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
}

int plat_file_replace(const char *from, const char *to) {
    ABS(from);
    ABS(to);
    if (rename(from, to)) return 0;
    sync_dir_of(to);
    return 1;
}

int plat_file_write_atomic(const char *path, const void *data, size_t n) {
    ABS(path);
    if (access(path, W_OK) && errno != ENOENT) return 0;
    char tmp[PLAT_PATH_MAX + 48];
    int len = snprintf(tmp, sizeof tmp, "%s.%u.%u.tmp", path, plat_process_id(), plat_thread_id());
    if (len < 0 || len >= (int)sizeof tmp) return 0;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return 0;
    int ok = write_all(fd, data, n) && fsync(fd) == 0;
    ok = close(fd) == 0 && ok;
    if (ok && !rename(tmp, path)) {
        sync_dir_of(path);
        return 1;
    }
    unlink(tmp);
    return 0;
}

int plat_file_flush(const char *path) {
    ABS(path);
    int fd = open(path, O_WRONLY);
    if (fd < 0) return 0;
    int ok = fsync(fd) == 0;
    close(fd);
    return ok;
}

int plat_file_sync(FILE *f) { return !fflush(f) && !fsync(fileno(f)); }

void plat_file_delete(const char *path) {
    ABS(path);
    unlink(path);
}

int plat_file_truncate(const char *path, uint64_t size) {
    ABS(path);
    int fd = open(path, O_WRONLY);
    if (fd < 0) return 0;
    int ok = ftruncate(fd, (off_t)size) == 0;
    close(fd);
    return ok;
}

int64_t plat_file_size(const char *path) {
    ABS(path);
    struct stat st;
    return stat(path, &st) ? -1 : (int64_t)st.st_size;
}

int plat_file_set_readonly(const char *path, int on) {
    ABS(path);
    struct stat st;
    if (stat(path, &st)) return 0;
    mode_t m = on ? st.st_mode & ~(mode_t)0222 : st.st_mode | S_IWUSR;
    return chmod(path, m & 07777) == 0;
}

int plat_file_list(const char *dir, const char *ext, int (*cb)(const char *name, void *ctx), void *ctx) {
    ABS(dir);
    DIR *d = opendir(dir);
    if (!d) return 0;
    size_t el = strlen(ext);
    for (struct dirent *e; (e = readdir(d));) {
        size_t n = strlen(e->d_name);
        if (n < el || strcmp(e->d_name + n - el, ext) || e->d_name[0] == '.') continue;
        if (!cb(e->d_name, ctx)) break;
    }
    closedir(d);
    return 1;
}

// A PlatFile is the descriptor + 1, so descriptor 0 is not NULL.
static int fd_of(PlatFile *f) { return (int)(intptr_t)f - 1; }
static PlatFile *file_of(int fd) { return fd < 0 ? NULL : (PlatFile *)(intptr_t)(fd + 1); }

PlatFile *plat_file_open(const char *path) {
    ABS(path);
    return file_of(open(path, O_RDONLY));
}

PlatFile *plat_file_open_unbuffered(const char *path) {
    ABS(path);
    return file_of(open(path, O_RDONLY | O_DIRECT));
}

void plat_file_close(PlatFile *f) {
    if (f) close(fd_of(f));
}

// The kernel's write into an armed (write-watched) guest page fails with EFAULT instead of faulting: the buffer is
// disarmed first, as a CPU write would, and kept from being armed again until the read is done.
int64_t plat_file_pread(PlatFile *f, void *buf, uint32_t n, uint64_t off) {
    int slot = ps5_mem_write_begin((uint64_t)(uintptr_t)buf, n);
    ssize_t k;
    int e = 0;
    // EFAULT: a page of the buffer was made read-only after the disarm (a slot-less write when the table was full, or
    // a protection change elsewhere); disarm again and retry a few times before reporting it
    for (int tries = 0;; tries++) {
        do k = pread(fd_of(f), buf, n, (off_t)off);
        while (k < 0 && errno == EINTR);
        e = errno;
        if (k >= 0 || e != EFAULT || tries == 3) break;
        ps5_mem_will_write((uint64_t)(uintptr_t)buf, n);
    }
    if (k < 0 && e == EFAULT) {
        static volatile int32_t told;
        if (plat_inc32(&told) <= 4) {
            fprintf(stderr, "platform: the kernel could not write %u bytes into %p:\n", n, buf);
            ps5_mem_describe((uint64_t)(uintptr_t)buf, n);
        }
    }
    ps5_mem_write_end(slot);
    return k >= 0 ? k : e == EFAULT ? -2 : -1;
}

int plat_file_id(PlatFile *f, PlatFileId *out) {
    struct stat st;
    if (fstat(fd_of(f), &st)) return 0;
    *out = (PlatFileId){(uint64_t)st.st_dev, (uint64_t)st.st_ino, (uint64_t)st.st_size,
                        (uint64_t)st.st_mtim.tv_sec * 1000000000u + (uint64_t)st.st_mtim.tv_nsec,
                        (uint64_t)st.st_ctim.tv_sec * 1000000000u + (uint64_t)st.st_ctim.tv_nsec};
    return 1;
}

// Not mapped: what a file mapping costs the title's small flexible memory is not known yet (romfs.c falls back to
// positional reads).
const void *plat_file_map(PlatFile *f) {
    (void)f;
    return NULL;
}

static int fs_err(int e) {
    switch (e) {
    case ENOENT: case ENOTDIR: return PLAT_FS_NOT_FOUND;
    case EEXIST: return PLAT_FS_EXISTS;
    case ENOTEMPTY: return PLAT_FS_NOT_EMPTY;
    case EBUSY: case ETXTBSY: return PLAT_FS_BUSY;
    default: return PLAT_FS_ERROR;
    }
}

int plat_fs_kind(const char *path) {
    ABS(path);
    struct stat st;
    if (lstat(path, &st)) return PLAT_FS_MISSING;
    return S_ISLNK(st.st_mode) ? PLAT_FS_LINK : S_ISDIR(st.st_mode) ? PLAT_FS_DIR : PLAT_FS_FILE;
}

int plat_fs_mkdir(const char *path) {
    ABS(path);
    return mkdir(path, 0755) ? fs_err(errno) : PLAT_FS_OK;
}

int plat_fs_rmdir(const char *path) {
    ABS(path);
    return rmdir(path) ? fs_err(errno) : PLAT_FS_OK;
}

int plat_fs_unlink(const char *path) {
    ABS(path);
    return unlink(path) ? fs_err(errno) : PLAT_FS_OK;
}

// No renameat2 here: the check before the rename could race another process, but nothing else writes the title's
// save folder.
int plat_fs_rename(const char *from, const char *to, int durable) {
    ABS(from);
    ABS(to);
    struct stat st;
    if (!lstat(to, &st)) return PLAT_FS_EXISTS;
    if (rename(from, to)) return fs_err(errno);
    if (durable) {
        sync_dir_of(from);
        sync_dir_of(to);
    }
    return PLAT_FS_OK;
}

// No module a title loads exports link(); fs_host.c copies the file when the link fails.
int plat_fs_link(const char *existing, const char *path) {
    (void)existing, (void)path;
    return PLAT_FS_ERROR;
}

int plat_fs_links(const char *path) {
    ABS(path);
    struct stat st;
    return stat(path, &st) ? 0 : (int)st.st_nlink;
}

void plat_fs_sync_dir(const char *path) {
    ABS(path);
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
}

int plat_fs_list(const char *dir, int (*cb)(const char *name, int kind, uint64_t size, void *ctx), void *ctx) {
    ABS(dir);
    DIR *d = opendir(dir);
    if (!d) return fs_err(errno);
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[PLAT_PATH_MAX];
        if (snprintf(full, sizeof full, "%s/%s", dir, e->d_name) >= (int)sizeof full) continue;
        struct stat st;
        if (lstat(full, &st)) continue;
        int kind = S_ISLNK(st.st_mode) ? PLAT_FS_LINK : S_ISDIR(st.st_mode) ? PLAT_FS_DIR : PLAT_FS_FILE;
        if (!cb(e->d_name, kind, kind == PLAT_FS_FILE ? (uint64_t)st.st_size : 0, ctx)) break;
    }
    closedir(d);
    return PLAT_FS_OK;
}

PlatFile *plat_fs_open(const char *path, int write, int *err) {
    ABS(path);
    struct stat st;
    int fd = open(path, write ? O_RDWR : O_RDONLY);
    if (fd >= 0 && (fstat(fd, &st) || !S_ISREG(st.st_mode))) {
        close(fd);
        fd = -1, errno = ENOENT;
    }
    if (fd < 0 && err) *err = fs_err(errno);
    return file_of(fd);
}

PlatFile *plat_fs_create(const char *path, int *err) {
    ABS(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0 && err) *err = fs_err(errno);
    return file_of(fd);
}

int64_t plat_file_pwrite(PlatFile *f, const void *buf, uint32_t n, uint64_t off) {
    ssize_t k;
    do k = pwrite(fd_of(f), buf, n, (off_t)off);
    while (k < 0 && errno == EINTR);
    return k;
}

int plat_file_set_size(PlatFile *f, uint64_t size) { return ftruncate(fd_of(f), (off_t)size) ? fs_err(errno) : 0; }
int plat_file_fsync(PlatFile *f) { return fsync(fd_of(f)) == 0; }

int plat_temp_dir(char *out, size_t cap) {
    char dir[PLAT_PATH_MAX];
    snprintf(dir, sizeof dir, "%stmp", data_dir);
    mkdir(dir, 0755);
    return snprintf(out, cap, "%s", dir) < (int)cap;
}

// The title's own folder (/app0) is read-only, and the runtime keeps what it writes beside its executable (xc2.ini,
// logs/, shader-cache/, crash reports) and reads what the build made for this install there (romfs-index.bin,
// romfs-patches/, prompts/): the executable is reported in the data folder, where all of that lives.
int plat_exe_path(char *out, size_t cap) { return snprintf(out, cap, "%seboot.bin", data_dir) < (int)cap; }

size_t plat_getenv(const char *name, char *out, size_t cap) {
    const char *v = getenv(name);
    size_t n = v ? strlen(v) : 0;
    if (!n || n >= cap) return 0;
    memcpy(out, v, n + 1);
    return n;
}

// The system language setting (SCE_SYSTEM_SERVICE_PARAM_ID_LANG), in the console's numbering.
static const char *const lang_tags[] = {
    "ja-JP", "en-US", "fr-FR", "es-ES", "de-DE", "it-IT", "nl-NL", "pt-PT", "ru-RU", "ko-KR", "zh-TW", "zh-CN",
    "fi-FI", "sv-SE", "da-DK", "nb-NO", "pl-PL", "pt-BR", "en-GB", "tr-TR", "es-419", "ar-AE", "fr-CA", "cs-CZ",
    "hu-HU", "el-GR", "ro-RO", "th-TH", "vi-VN", "id-ID", "uk-UA",
};

const char *plat_ui_language(void) {
    static const char *tag;
    if (!tag) {
        int v = -1;
        tag = !sceSystemServiceParamGetInt(1, &v) && v >= 0 && v < (int)(sizeof lang_tags / sizeof *lang_tags)
                  ? lang_tags[v] : "";
    }
    return tag;
}

const char *plat_user_locale(void) { return plat_ui_language(); }

// The console's own fonts are not known to be readable by a title; the menu falls back to its built-in font.
int plat_font_path(const char *lang, char *out, size_t cap, int *face) {
    (void)lang, (void)out, (void)cap;
    *face = 0;
    return 0;
}

int plat_os_version(char *out, size_t cap) {
    struct ps5_kernel_sw_version v = {.size = sizeof v};
    if (sceKernelGetSystemSwVersion(&v)) return snprintf(out, cap, "PlayStation 5") < (int)cap;
    return snprintf(out, cap, "PlayStation 5 (system software %.28s)", v.text) < (int)cap;
}

int plat_stderr_console(void) { return 0; }

int plat_stderr_path(char *out, size_t cap) {
    if (!stderr_file[0]) return 0;
    return snprintf(out, cap, "%s", stderr_file) < (int)cap;
}

// ---- process

// A title must not exit(): the shell closes it (SIGSYS dialog otherwise, as the PS2 ports found).
void plat_exit(int code) {
    logq_drain();
    fprintf(stderr, "platform: closing the title (status %d)\n", code);
    fflush(stdout);
    fflush(stderr);
    sceSystemServiceLoadExec("exit", NULL);
    for (;;) sceKernelUsleep(100000);
}

void plat_reexec(void) {
    fprintf(stderr, "FATAL: the guest address space could not be reserved, and a title cannot start itself again\n");
    ps5_notify("XC2 could not reserve its memory. Restart the game.");
    plat_exit(70);
}

int plat_setenv(const char *name, const char *value) {
    return (value ? setenv(name, value, 1) : unsetenv(name)) == 0;
}

uint32_t plat_process_id(void) { return (uint32_t)getpid(); }

uint64_t plat_process_cpu_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

uint64_t plat_process_uptime_ns(void) { return plat_scaled(tsc_ns, __builtin_ia32_rdtsc() - start_tsc); }

uint64_t plat_unix_time_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

void plat_local_time(struct tm *out) {
    time_t t = time(NULL);
    localtime_r(&t, out);
}

#define PLAT_TIME_MAX 32535215999ll   // the Windows CRT's range, as linux.c

int plat_localtime(int64_t unix_s, struct tm *out) {
    time_t t = (time_t)unix_s;
    return unix_s >= 0 && unix_s <= PLAT_TIME_MAX && localtime_r(&t, out) != NULL;
}

int plat_gmtime(int64_t unix_s, struct tm *out) {
    time_t t = (time_t)unix_s;
    return unix_s >= 0 && unix_s <= PLAT_TIME_MAX && gmtime_r(&t, out) != NULL;
}

// FreeBSD has no `timezone` variable: the offset of the local time now, less an hour when it is summer time.
long plat_tz_west(void) {
    time_t t = time(NULL);
    struct tm tm;
    if (!localtime_r(&t, &tm)) return 0;
    return -(long)tm.tm_gmtoff + (tm.tm_isdst > 0 ? 3600 : 0);
}

// A title cannot start programs.
int plat_run_self(const char *env_name, const char *env_value, char *out, size_t cap, uint32_t timeout_ms) {
    (void)env_name, (void)env_value, (void)timeout_ms;
    if (cap) out[0] = 0;
    return -1;
}

int plat_run(const char *const *argv, const char *cwd, PlatOutput on_output, void *ctx, uint32_t timeout_ms) {
    (void)argv, (void)cwd, (void)on_output, (void)ctx, (void)timeout_ms;
    return -1;
}

int plat_restart(const char *env_name, const char *env_value) {
    (void)env_name, (void)env_value;
    return 0;
}

// The kernel's generator (FreeBSD's kern.arandom, at most 256 bytes a call). sceRandomGetRandomNumber is not usable:
// its module is not loaded for a title, and the first call jumped to nothing (XC2PS5-probe-3). Should the sysctl
// refuse, the platform layer's generator (TSC-seeded, not cryptographic) keeps the runtime going, said once in the log.
void ps5_arc4random_buf(void *buffer, size_t bytes);   // the payload SDK's platform layer

int plat_random(void *out, size_t n) {
    uint8_t *p = out;
    while (n) {
        int mib[2] = {CTL_KERN, KERN_ARND};
        size_t k = n < 256 ? n : 256;
        if (sysctl(mib, 2, p, &k, NULL, 0) || !k) {
            static int said;
            if (!said++) fprintf(stderr, "platform: kern.arandom refused (%d); random bytes are not cryptographic\n", errno);
            ps5_arc4random_buf(p, n);
            return 1;
        }
        p += k, n -= k;
    }
    return 1;
}

// ---- desktop: none on a console

int plat_clipboard_set(const char *utf8) {
    (void)utf8;
    return 0;
}

void plat_fatal_notice(const char *utf8) { ps5_notify(utf8); }
int plat_folder_can_open(void) { return 0; }

int plat_open_folder(const char *path) {
    (void)path;
    return 0;
}

// ---- dynamic libraries: a title cannot load one (RADV is linked in)

void *plat_lib_open(const char *name) {
    (void)name;
    return NULL;
}

void *plat_lib_sym(void *lib, const char *name) {
    (void)lib, (void)name;
    return NULL;
}

void plat_lib_close(void *lib) { (void)lib; }

// ---- machine load: the title's direct memory stands for the machine's memory; no CPU or GPU counters yet.

struct PlatLoad { uint64_t proc_ns, at_ns; };

PlatLoad *plat_load_open(const uint8_t *gpu_luid) {
    (void)gpu_luid;
    return calloc(1, sizeof(PlatLoad));
}

void plat_load_close(PlatLoad *l) { free(l); }

void plat_cpu_load(PlatLoad *l, float *total_pct, float *proc_pct, float *temp_c) {
    *total_pct = *proc_pct = *temp_c = -1;
    if (!l) return;
    uint64_t p = plat_process_cpu_ns(), now = plat_now_ns();
    if (p && l->at_ns && now > l->at_ns)
        *proc_pct = (float)(100.0 * (double)(p - l->proc_ns) / ((double)(now - l->at_ns) * plat_cpu_count()));
    l->proc_ns = p, l->at_ns = now;
}

void plat_gpu_load(PlatLoad *l, float *load_pct, float *vram_used_mb) {
    (void)l;
    *load_pct = *vram_used_mb = -1;
}

void plat_mem_info(float *used_mb, float *total_mb, float *proc_mb) {
    int64_t total = sceKernelGetDirectMemorySize(), phys = 0;
    size_t avail = 0;
    sceKernelAvailableDirectMemorySize(0, total, 0x10000, &phys, &avail);
    *total_mb = total > 0 ? (float)(total >> 20) : -1;
    *used_mb = *proc_mb = total > 0 ? (float)((total - (int64_t)avail) >> 20) : -1;
}

void plat_process_memory(uint64_t *resident, uint64_t *private_bytes) {
    float used, total, proc;
    plat_mem_info(&used, &total, &proc);
    *resident = *private_bytes = proc > 0 ? (uint64_t)proc << 20 : 0;
}

// ---- child processes: a title cannot start one. A program named "tcp://HOST:PORT" (the shader translator's
// XC2_XLATE; ps5/kit/xlate_server.ps1 on a PC) is a connection to a translator on another machine instead, so the
// shader translator can run on a PC while the console plays (docs/ps5.md, "Shaders").
//
// The translator works on files: each request line names <cache>/<key>.code, which the runtime wrote, and the folder
// it writes <key>.spv and <key>.res.json into (runtime/gfx_shader.c build_request), and its reply line says "ok" or
// "fail". Over the connection, each request travels with its code file, and each reply with the two files it made:
//   console -> PC:  "XC2X <request bytes> <code bytes>\n" request code
//   PC -> console:  "XC2R <reply bytes> <spv bytes> <res bytes>\n" reply spv res
// The console writes the files where a local translator would have, so the runtime sees no difference.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>

struct PlatChild {
    int fd;
    char *line;                  // the request line being written (plat_child_write gets it in pieces)
    size_t line_len, line_cap;
    char key[80], out[PLAT_PATH_MAX];   // the request in flight: where its answer goes
    char *reply;                 // the reply line for plat_child_read, with its newline
    size_t reply_len, reply_off;
};

static int remote_program(const char *exe) { return exe && !strncmp(exe, "tcp://", 6); }

// "tcp://HOST:PORT" into an address; 0 when it is not one.
static int remote_address(const char *exe, struct sockaddr_in *sa) {
    char host[64];
    const char *colon = strrchr(exe + 6, ':');
    if (!colon || (size_t)(colon - (exe + 6)) >= sizeof host) return 0;
    snprintf(host, sizeof host, "%.*s", (int)(colon - (exe + 6)), exe + 6);
    memset(sa, 0, sizeof *sa);
    sa->sin_family = AF_INET;
    sa->sin_port = htons((uint16_t)atoi(colon + 1));
    return inet_pton(AF_INET, host, &sa->sin_addr) == 1 && sa->sin_port;
}

// The string value of "name": in a JSON line, into out (the runtime's paths and keys need no unescaping); 0 when absent.
static int json_field(const char *line, const char *name, char *out, size_t cap) {
    char pat[32];
    snprintf(pat, sizeof pat, "\"%s\":\"", name);
    const char *v = strstr(line, pat);
    if (!v) return 0;
    v += strlen(pat);
    const char *end = strchr(v, '"');
    if (!end || (size_t)(end - v) >= cap) return 0;
    snprintf(out, cap, "%.*s", (int)(end - v), v);
    return 1;
}

static int read_all(int fd, void *data, size_t n) {
    uint8_t *p = data;
    while (n) {
        ssize_t k = read(fd, p, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        p += k, n -= (size_t)k;
    }
    return 1;
}

// A translator that does not answer must not stall play: the connection is given CONNECT_MS (a refused one fails at
// once, but a PC that is off or unreachable would hold connect() until the network's own timeout, over a minute, while a
// draw waits for its shader: XC2PS5-test-prepare hung there), and after a failure no connection is tried for
// RETRY_AFTER_NS, so the draws that need a missing shader are skipped instead (gfx_shader.c treats the start as failed).
#define CONNECT_MS 2000
#define RETRY_AFTER_NS (20ull * 1000000000ull)
static volatile uint64_t translator_down_until;

static int connect_within(int fd, const struct sockaddr_in *sa, int ms) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return connect(fd, (const struct sockaddr *)sa, sizeof *sa) == 0;
    int ok = connect(fd, (const struct sockaddr *)sa, sizeof *sa) == 0;
    if (!ok && errno == EINPROGRESS) {
        struct pollfd p = {.fd = fd, .events = POLLOUT};
        int r = poll(&p, 1, ms);
        if (r == 0) errno = ETIMEDOUT;
        if (r == 1) {
            int e = 0;
            socklen_t len = sizeof e;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &len) == 0 && e == 0) ok = 1;
            else errno = e ? e : ECONNREFUSED;
        }
    }
    fcntl(fd, F_SETFL, flags);   // blocking again: the requests and replies are read and written whole
    return ok;
}

PlatChild *plat_child_start(const char *exe, const char *arg, uint32_t *err) {
    (void)arg;   // the server starts the translator with its own arguments
    if (err) *err = ENOSYS;
    struct sockaddr_in sa;
    if (!remote_program(exe)) return NULL;
    if (plat_now_ns() < __atomic_load_n(&translator_down_until, __ATOMIC_RELAXED)) {
        if (err) *err = ECONNREFUSED;
        return NULL;
    }
    if (!remote_address(exe, &sa)) {
        if (err) *err = EINVAL;
        return NULL;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        if (err) *err = (uint32_t)errno;
        return NULL;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (!connect_within(fd, &sa, CONNECT_MS)) {
        int e = errno;
        if (err) *err = (uint32_t)e;
        __atomic_store_n(&translator_down_until, plat_now_ns() + RETRY_AFTER_NS, __ATOMIC_RELAXED);
        fprintf(stderr, "platform: the translator at %s does not answer (errno %d); shaders it would translate are "
                "skipped for %d s\n", exe, e, (int)(RETRY_AFTER_NS / 1000000000u));
        close(fd);
        return NULL;
    }
    PlatChild *c = calloc(1, sizeof *c);
    if (!c) {
        close(fd);
        return NULL;
    }
    c->fd = fd;
    fprintf(stderr, "platform: connected to the translator at %s\n", exe);
    return c;
}

void plat_child_stop(PlatChild *c) {
    if (!c) return;
    close(c->fd);
    free(c->line);
    free(c->reply);
    free(c);
}

// One whole request line: sent with its code file.
static int send_request(PlatChild *c, const char *line, size_t len) {
    char code_path[PLAT_PATH_MAX] = "";
    uint8_t *code = NULL;
    uint64_t code_len = 0;
    c->key[0] = c->out[0] = 0;
    if (json_field(line, "code", code_path, sizeof code_path)) {
        code = plat_file_read(code_path, &code_len);
        if (!code) code_len = 0;
    }
    json_field(line, "key", c->key, sizeof c->key);
    json_field(line, "out", c->out, sizeof c->out);
    char head[64];
    int hn = snprintf(head, sizeof head, "XC2X %zu %llu\n", len, (unsigned long long)code_len);
    int ok = write_all(c->fd, head, (size_t)hn) && write_all(c->fd, line, len) && (!code_len || write_all(c->fd, code, code_len));
    free(code);
    return ok;
}

int plat_child_write(PlatChild *c, const void *data, size_t n) {
    if (c->line_len + n > c->line_cap) {
        size_t cap = (c->line_len + n) * 2 + 4096;
        char *p = realloc(c->line, cap);
        if (!p) return 0;
        c->line = p, c->line_cap = cap;
    }
    memcpy(c->line + c->line_len, data, n);
    c->line_len += n;
    char *nl;
    while ((nl = memchr(c->line, '\n', c->line_len))) {
        size_t len = (size_t)(nl - c->line);
        *nl = 0;
        if (!send_request(c, c->line, len)) return 0;
        memmove(c->line, nl + 1, c->line_len - len - 1);
        c->line_len -= len + 1;
    }
    return 1;
}

// The answer to the request in flight: its files written where the translator would have, its reply line kept.
static int receive_reply(PlatChild *c) {
    char head[96];
    size_t h = 0;
    while (h < sizeof head - 1) {
        if (!read_all(c->fd, head + h, 1)) return 0;
        if (head[h++] == '\n') break;
    }
    head[h] = 0;
    unsigned long long rn = 0, sn = 0, jn = 0;
    if (sscanf(head, "XC2R %llu %llu %llu", &rn, &sn, &jn) != 3 || rn > (1u << 20) || sn > (256u << 20) || jn > (64u << 20))
        return 0;
    uint8_t *buf = malloc(rn + sn + jn + 2);
    if (!buf || !read_all(c->fd, buf, rn + sn + jn)) {
        free(buf);
        return 0;
    }
    if (c->key[0] && c->out[0]) {
        char path[PLAT_PATH_MAX + 96];
        if (sn) {
            snprintf(path, sizeof path, "%s/%s.spv", c->out, c->key);
            plat_file_write(path, buf + rn, sn);
        }
        if (jn) {
            snprintf(path, sizeof path, "%s/%s.res.json", c->out, c->key);
            plat_file_write(path, buf + rn + sn, jn);
        }
    }
    free(c->reply);
    c->reply = (char *)buf;   // the reply line stays at the front: the files after it are written already
    c->reply[rn] = '\n';
    c->reply_len = rn + 1, c->reply_off = 0;
    return 1;
}

long plat_child_read(PlatChild *c, void *buf, size_t cap) {
    if (c->reply_off >= c->reply_len && !receive_reply(c)) return -1;
    size_t n = c->reply_len - c->reply_off < cap ? c->reply_len - c->reply_off : cap;
    memcpy(buf, c->reply + c->reply_off, n);
    c->reply_off += n;
    return (long)n;
}
