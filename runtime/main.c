// xc2.exe entry: reserves the guest address space, parses the command line and runs one mode.
//
//   xc2.exe [--exefs DIR] [--romfs DIR] [--profile DIR] <mode>
//     --selftest        layout, dispatch table and host-function registry; needs no game files
//     --probe-loader    load and relocate the modules, check them against the measured 1.2.1 values
//     --probe-kernel, --probe-ipc, --probe-services, --probe-fs    host probes
//     --probe-gfx-abi   NVN object layouts against nvn.h's reserved sizes; needs no game files
//     --probe-nvn, --probe-nvn-tex, --probe-window, --probe-shader, --probe-vkmem, --probe-vkexec    graphics probes
//     --probe-astc      the compute ASTC decoder against astc_decode_ldr; needs no game files
//     --probe-movie     host VP9 movie::Decoder on one RomFS movie; skips without game data
//     --boot            run the game to the first NVN call
//     --seconds S       run the game (implies --boot's start-up) until the world clock (game time since the first
//                       present, including title and loading) passed S seconds, then exit 0 at that present
//     --shot PNG        with --seconds: save that frame; env XC2_GPU=null|vulkan selects the back end
//     (no mode)         run the game
//
// Also here: the runtime services the generated code calls besides rt_dispatch and rt_svc (rt_brk, rt_udf,
// rt_ticks, the function profiler hook), logging, SHA-256, and the Windows diagnostics around the crash reporter
// (crash.c): the XC2_WATCH write watchpoint and the log line for a fault in another module.
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "cpu_level.h"
#include "fnhook.h"
#include "host.h"
#include "replay.h"
#include "platform/platform.h"
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif
#include "sha256.h"

#define MAX_MODULES 16

// The x86-64 level this runtime is compiled for (cpu_level.h); runtime/cpu_check.c references it.
const int RT_CPU_MARK(XC2_CPU_LEVEL) = XC2_CPU_LEVEL;

// ---- logging, tracing, hashing
unsigned rt_trace;

// Log file. A game run whose stderr is not a file already (started from Explorer, a shortcut or a console) also
// writes its log to logs\xc2.log next to xc2.exe, so a player has one to attach to a report; run_game.py and
// `2> file` keep their own file. Each start moves the earlier logs to xc2.1.log .. xc2.4.log. A file stops at 64 MiB
// (XC2_TRACE can write that much). Lines from before log_open wait in the head copy below: mem_init runs first so
// that nothing else lands in the guest address space, and an earlier open would put the CRT's heap there.
// Whatever the file gets, the first LOG_HEAD and the last LOG_TAIL bytes of the run stay in memory too, for the crash
// report (crash.c), which writes them into its own file: a crash past the cap, or in a run logging to stderr only,
// still has the start-up lines (settings, GPU, mods) and what led up to it.
#define LOG_KEEP 5
#define LOG_CAP (64ull << 20)
#define LOG_HEAD (64u << 10)
#define LOG_TAIL (256u << 10)
enum { LOG_EARLY, LOG_FILE, LOG_OFF };
static int g_log_state;
static PlatAppend *g_log_file;
static char g_log_path[PLAT_PATH_MAX * 3];
static char g_log_head[LOG_HEAD], g_log_tail[LOG_TAIL];
static uint64_t g_log_total;   // bytes logged by the run, file or not
static uint64_t g_log_bytes;

#ifdef XC2_PS5
// The console's writes to /data can block for many milliseconds, on whatever thread logs (some log holding the
// kernel's lock): its stderr copy goes through the queued writer that also takes plat_append_write (platform/ps5.c)
void ps5_log_write(int fd, const void *p, size_t n);
#define LOG_STDERR(p, n) ps5_log_write(2, p, n)
#else
#define LOG_STDERR(p, n) fwrite(p, 1, n, stderr)
#endif

void rt_log_raw(const char *p, size_t n) {
    LOG_STDERR(p, n);
    uint64_t at = __atomic_fetch_add(&g_log_total, n, __ATOMIC_RELAXED);
    if (at < LOG_HEAD) memcpy(g_log_head + at, p, n < LOG_HEAD - at ? n : LOG_HEAD - at);
    size_t skip = n > LOG_TAIL ? n - LOG_TAIL : 0;   // a write longer than the ring keeps its end
    for (size_t i = skip; i < n;) {
        size_t pos = (size_t)((at + i) % LOG_TAIL), k = n - i < LOG_TAIL - pos ? n - i : LOG_TAIL - pos;
        memcpy(g_log_tail + pos, p + i, k);
        i += k;
    }
    int state = __atomic_load_n(&g_log_state, __ATOMIC_ACQUIRE);
    if (state == LOG_FILE) {
        uint64_t at = __atomic_fetch_add(&g_log_bytes, n, __ATOMIC_RELAXED);
        if (at + n <= LOG_CAP) {
            plat_append_write(g_log_file, p, n);
        } else if (at <= LOG_CAP) {   // the first write past the cap says so, once
            static const char cut[] = "[host] log: the file reached 64 MiB, the rest of this run goes to stderr only\n";
            plat_append_write(g_log_file, cut, sizeof cut - 1);
        }
    }
}

void rt_vlogf(const char *fmt, va_list ap) {
    char buf[2048];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    if (n > 0) rt_log_raw(buf, n < (int)sizeof buf ? (size_t)n : sizeof buf - 1);
}

void rt_logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    rt_vlogf(fmt, ap);
    va_end(ap);
}

void rt_log(const char *fmt, ...) {
    char buf[2048];
    int n = snprintf(buf, sizeof buf, "[host] ");
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(buf + n, sizeof buf - n - 1, fmt, ap);
    va_end(ap);
    n = k < 0 ? n : n + k < (int)sizeof buf - 1 ? n + k : (int)sizeof buf - 2;
    buf[n++] = '\n';
    rt_log_raw(buf, n);
}

const char *rt_log_path(void) {
    return __atomic_load_n(&g_log_state, __ATOMIC_ACQUIRE) == LOG_FILE ? g_log_path : NULL;
}

// Writers keep going meanwhile, so the tail's oldest bytes may already be the next lap's: the report says the copy is
// taken live.
uint64_t rt_log_copy(char *head, size_t head_cap, size_t *head_n, char *tail, size_t tail_cap, size_t *tail_n) {
    uint64_t total = __atomic_load_n(&g_log_total, __ATOMIC_ACQUIRE);
    size_t h = total < LOG_HEAD ? (size_t)total : LOG_HEAD;
    if (h > head_cap) h = head_cap;
    memcpy(head, g_log_head, h);
    *head_n = h;
    size_t t = total < LOG_TAIL ? (size_t)total : LOG_TAIL;
    if (t > tail_cap) t = tail_cap;
    for (size_t i = 0; i < t; i++) tail[i] = g_log_tail[(size_t)((total - t + i) % LOG_TAIL)];
    *tail_n = t;
    return total;
}

// Opens the log file for a game run (game = 1) and writes the buffered lines to it; anything else drops them. Runs on
// the main thread before the boot starts other threads.
static void log_open(int game) {
    char dir[PLAT_PATH_MAX * 3], from[PLAT_PATH_MAX * 3 + 16], to[PLAT_PATH_MAX * 3 + 16];
    char *cut = NULL;
    if (game && !plat_stderr_path(dir, sizeof dir) && plat_exe_path(dir, sizeof dir)) {
        cut = plat_last_sep(dir);
        char *f = strrchr(dir, '/');
        if (f > cut) cut = f;
    }
    if (cut && (size_t)(cut - dir) + sizeof "/logs" <= sizeof dir) {
        strcpy(cut, "/logs");
        plat_file_mkdir_p(dir);
        for (int i = LOG_KEEP - 1; i > 0; i--) {   // xc2.3.log -> xc2.4.log, ..., xc2.log -> xc2.1.log
            if (i > 1) snprintf(from, sizeof from, "%s/xc2.%d.log", dir, i - 1);
            else snprintf(from, sizeof from, "%s/xc2.log", dir);
            snprintf(to, sizeof to, "%s/xc2.%d.log", dir, i);
            if (plat_file_exists(from)) plat_file_replace(from, to);
        }
        snprintf(g_log_path, sizeof g_log_path, "%s/xc2.log", dir);
        g_log_file = plat_append_open(g_log_path);
    }
    if (!g_log_file) {
        __atomic_store_n(&g_log_state, LOG_OFF, __ATOMIC_RELEASE);
        return;
    }
    uint64_t total = __atomic_load_n(&g_log_total, __ATOMIC_RELAXED);
    size_t n = total < LOG_HEAD ? (size_t)total : LOG_HEAD;
    plat_append_write(g_log_file, g_log_head, n);
    g_log_bytes = n;
    __atomic_store_n(&g_log_state, LOG_FILE, __ATOMIC_RELEASE);
    rt_log("log: %s", g_log_path);
}

static void parse_trace(void) {
    const char *e = cfg_get("XC2_TRACE");   // no default: nothing is traced when unset
    if (!e) return;
    static const struct { const char *name; unsigned bit; } names[] = {
        {"svc", RT_TRACE_SVC}, {"host", RT_TRACE_HOSTCALL}, {"ipc", RT_TRACE_IPC}, {"fs", RT_TRACE_FS},
        {"gfx", RT_TRACE_GFX}, {"perf", RT_TRACE_PERF}, {"sched", RT_TRACE_SCHED}, {"audio", RT_TRACE_AUDIO},
        {"present", RT_TRACE_PRESENT}, {"all", ~0u}};
    for (const char *p = e; *p;) {
        size_t n = strcspn(p, ",");
        int known = 0;
        for (unsigned i = 0; i < sizeof names / sizeof *names; i++)
            if (strlen(names[i].name) == n && !strncmp(p, names[i].name, n)) rt_trace |= names[i].bit, known = 1;
        if (!known && n) rt_log("XC2_TRACE: unknown item '%.*s' (svc, host, ipc, fs, gfx, perf, sched, audio, present, all)", (int)n, p);
        p += n + (p[n] == ',');
    }
}

void rt_sha256(const void *p, size_t n, uint8_t out[32]) { sha256(p, n, out); }

// ---- configuration
static RtConfig cfg;
const RtConfig *rt_config(void) { return &cfg; }

// ---- runtime services the generated code calls (cpu.h)
// g_fnprof and fnprof_hit: fnprof.c (XC2_FNPROF)

// The guest's frame-pointer chain from x29: the return address of each frame, up to max of them. The lifted code keeps
// x29 in a local and writes it back to c->x[29] before each call, so after a call the chain starts at the current
// function's frame; otherwise c->x[29] may still be the caller's and the first frame is missed.
static void log_guest_frames(const Cpu *c, int max) {
    char d[160];
    uint64_t fp = c->x[29];
    for (int n = 0; n < max && fp && !(fp & 7) && plat_mem_readable(fp, 16); n++) {
        uint64_t next = LD64(fp), lr = LD64(fp + 8);
        rt_logf("  guest frame %2d: %s\n", n, ldr_describe(lr, d, sizeof d));
        if (next <= fp || next - fp > (64u << 20)) break;
        fp = next;
    }
}

// brk and udf end the game's own assertion handlers (main+0x698428 prints "Failed assertion at" and stops on a udf).
// Its lr is the handler's last print call, so only the frames name the code that failed the check.
void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) {
    char at[128], lr[128];
    log_guest_frames(c, 32);
    rt_fatal("brk #%#x at %s (lr %s)", imm, ldr_describe(pc, at, sizeof at), ldr_describe(c->x[30], lr, sizeof lr));
}

void rt_udf(Cpu *c, uint64_t pc) {
    char at[128], lr[128];
    log_guest_frames(c, 32);
    rt_fatal("undefined instruction at %s (lr %s)", ldr_describe(pc, at, sizeof at),
             ldr_describe(c->x[30], lr, sizeof lr));
}

// CNTPCT_EL0: the Switch counter runs at 19.2 MHz. The scale is set before main, so no thread reads it half written.
static PlatScale tick_scale;

__attribute__((constructor)) static void tick_scale_init(void) { tick_scale = plat_scale(19200000u, plat_counter_hz()); }

uint64_t rt_ticks(void) { return plat_scaled(tick_scale, plat_counter()); }

// ---- Windows diagnostics (the crash reporter is crash.c)
#ifdef _WIN32
#define lifted_function crash_lifted_function

// XC2_WATCH=<hex guest address>: a debugging write watchpoint. A thread makes the page read-only once it is committed;
// the first writes to it are logged with the lifted function and guest call chain, the page is made writable for the
// writer, and the thread arms it again 50 ms later (16 hits at most).
static volatile uint64_t watch_page;
static volatile LONG watch_hits, watch_armed;

static DWORD WINAPI watch_thread(void *arg) {
    (void)arg;
    while (watch_hits < 16) {
        if (!watch_armed) {
            MEMORY_BASIC_INFORMATION mbi;
            DWORD old;
            if (VirtualQuery((void *)(uintptr_t)watch_page, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
                VirtualProtect((void *)(uintptr_t)watch_page, 4096, PAGE_READONLY, &old))
                watch_armed = 1;
        }
        Sleep(watch_armed ? 1 : 50);
    }
    return 0;
}

static int watch_hit(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    if (!watch_page || r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 ||
        r->ExceptionInformation[0] != 1 || (r->ExceptionInformation[1] & ~4095ull) != watch_page)
        return 0;
    DWORD old;
    VirtualProtect((void *)(uintptr_t)watch_page, 4096, PAGE_READWRITE, &old);
    char d[160];
    uint64_t f = lifted_function((uintptr_t)ep->ContextRecord->Rip);
    rt_logf("watch: write %#llx from host xc2.exe rip %p, lifted f_%llx = %s\n",
            (unsigned long long)r->ExceptionInformation[1], (void *)ep->ContextRecord->Rip, (unsigned long long)f,
            f ? ldr_describe(f, d, sizeof d) : "?");
    void *bt[24];
    USHORT nbt = RtlCaptureStackBackTrace(0, 24, bt, NULL);
    uintptr_t exe = (uintptr_t)GetModuleHandleW(NULL);
    for (USHORT i = 0; i < nbt; i++)
        if ((uintptr_t)bt[i] - exe < (256u << 20)) rt_logf("  host xc2.exe+%#llx\n", (unsigned long long)((uintptr_t)bt[i] - exe));
    Cpu *c = kern_cpu();
    if (c) {
        rt_logf("  lr %s\n", ldr_describe(c->x[30], d, sizeof d));
        log_guest_frames(c, 12);
    }
    fflush(stderr);
    InterlockedIncrement(&watch_hits);
    Sleep(0);
    watch_armed = 0;
    return 1;
}

// Windows diagnostics: the XC2_WATCH watchpoint ahead of the crash hook (platform/win32.c), which would take its writes
// for crashes; behind it, a log line naming the module of a fault outside our code that nothing resolved, as an
// unhandled one ends the process with no other trace.
static LONG CALLBACK watch_handler(EXCEPTION_POINTERS *ep) {
    return watch_hit(ep) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

static LONG CALLBACK diag_handler(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_PRIV_INSTRUCTION && code != EXCEPTION_STACK_OVERFLOW &&
        code != EXCEPTION_IN_PAGE_ERROR)
        return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t rip = (uintptr_t)ep->ContextRecord->Rip;
    HMODULE self = GetModuleHandleW(NULL);
    MODULEINFO mi;
    if (!GetModuleInformation(GetCurrentProcess(), self, &mi, sizeof mi) || rip - (uintptr_t)mi.lpBaseOfDll >= mi.SizeOfImage) {
        // Not our code: leave it to the handler that expects it, but name the module, as an unhandled one ends the
        // process with no other trace. First-chance exceptions a DLL handles itself land here too, so only the first
        // few are logged.
        static volatile LONG foreign;
        if (InterlockedIncrement(&foreign) <= 20) {
            HMODULE m = NULL;
            wchar_t name[MAX_PATH] = L"?";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCWSTR)rip, &m))
                GetModuleFileNameW(m, name, MAX_PATH);
            const wchar_t *base = wcsrchr(name, L'\\');
            Cpu *gc = kern_cpu();
            char d[160];
            rt_logf("exception %#lx in %ls+%#llx (thread %lu%s%s)%s%#llx\n", code, base ? base + 1 : name,
                    (unsigned long long)(rip - (uintptr_t)m), GetCurrentThreadId(), gc ? ", guest lr " : "",
                    gc ? ldr_describe(gc->x[30], d, sizeof d) : "",
                    code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2 ? ", address " : "",
                    code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2
                        ? (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1] : 0ull);
            // The host frames down to our code, through the modules' unwind data, to name the call into the DLL.
            CONTEXT cx = *ep->ContextRecord;
            for (int n = 0; n < 16 && cx.Rip; n++) {
                DWORD64 img = 0;
                PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(cx.Rip, &img, NULL);
                HMODULE fm = NULL;
                wchar_t fn[MAX_PATH] = L"?";
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       (LPCWSTR)cx.Rip, &fm))
                    GetModuleFileNameW(fm, fn, MAX_PATH);
                const wchar_t *fb = wcsrchr(fn, L'\\');
                rt_logf("  host frame %2d: %ls+%#llx\n", n, fb ? fb + 1 : fn, (unsigned long long)(cx.Rip - (uintptr_t)fm));
                if (!f) {   // a leaf: the return address is on top of the stack
                    cx.Rip = *(DWORD64 *)cx.Rsp;
                    cx.Rsp += 8;
                    continue;
                }
                void *handler_data;
                DWORD64 frame;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, cx.Rip, f, &cx, &handler_data, &frame, NULL);
            }
            fflush(stderr);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

// ---- self-test: layout, dispatch table, host-function registry, without game files
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("  FAIL: " __VA_ARGS__); putchar('\n'); } } while (0)

static double now_s(void) { return (double)plat_now_ns() / 1e9; }

static volatile int host_probe_hits;
static void host_probe(Cpu *c) { host_probe_hits++; c->x[0] = 42; }

static void check_cpu(void) {
    int have = cpu_level_host();
    printf("cpu: build x86-64-v%d, processor x86-64-v%d\n", XC2_CPU_LEVEL, have);
    CHECK(have >= XC2_CPU_LEVEL, "the build is compiled for x86-64-v%d", XC2_CPU_LEVEL);
}

// Layout: ascending, no overlap, below 2^39, and inside the window mem_init reserved.
static void check_layout(void) {
    const RtLayoutEntry *lay = rt_layout;
    int n = rt_layout_count;
    printf("layout: %d modules\n", n);
    for (int i = 0; i < n; i++) {
        printf("  %-8s base %#llx  size %#10llx  end %#llx\n", lay[i].name, (unsigned long long)lay[i].base,
               (unsigned long long)lay[i].size, (unsigned long long)(lay[i].base + lay[i].size));
        CHECK(lay[i].size > 0, "%s has size 0", lay[i].name);
        CHECK(lay[i].base % 0x10000 == 0, "%s base is not 64 KiB aligned", lay[i].name);
        CHECK(lay[i].base + lay[i].size <= RT_KERNEL_BASE, "%s reaches into the kernel region", lay[i].name);
        if (i) {
            CHECK(lay[i].base > lay[i - 1].base, "%s base is not above %s", lay[i].name, lay[i - 1].name);
            CHECK(lay[i - 1].base + lay[i - 1].size <= lay[i].base, "%s overlaps %s", lay[i - 1].name, lay[i].name);
        }
        uint64_t end;
        int ours = plat_mem_state(lay[i].base, lay[i].base + 1, &end) == PLAT_MEM_RESERVED;
        CHECK(ours, "%s is not inside the reserved module window", lay[i].name);
    }
    const RtGuestLayout *g = mem_layout();
    printf("guest memory: aslr %#llx+%#llx stack %#llx heap %#llx alias %#llx+%#llx kernel %#llx host functions %#llx\n",
           (unsigned long long)g->aslr.base, (unsigned long long)g->aslr.size, (unsigned long long)g->stack.base,
           (unsigned long long)g->heap.base, (unsigned long long)g->alias.base, (unsigned long long)g->alias.size,
           (unsigned long long)g->kernel.base, (unsigned long long)g->hostfn.base);
    CHECK(g->alias.base + g->alias.size <= lay[0].base && g->heap.base + g->heap.size <= g->alias.base,
          "guest regions overlap");
}

// Every function start dispatches to its own function. The word after a start (unless that is a start too), a
// misaligned address and the word below the module dispatch to nothing.
static void check_modules(const RtModule *mods, int n) {
    uint64_t total = 0;
    for (int i = 0; i < n; i++) {
        const RtModule *m = &mods[i];
        const RtLayoutEntry *l = NULL;
        for (int k = 0; k < rt_layout_count; k++)
            if (!strcmp(rt_layout[k].name, m->name)) l = &rt_layout[k];
        CHECK(l && l->base == m->base && l->size == m->size, "%s: linked base/size differ from the layout", m->name);

        uint64_t bad = 0, bad_neg = 0;
        for (uint64_t k = 0; k < m->count; k++) {
            uint64_t a = m->addrs[k];
            if (rt_dispatch_lookup(a) != m->fns[k] && bad++ < 5)
                printf("  FAIL: %s_fn_addrs[%llu] %#llx does not dispatch to its function\n", m->name,
                       (unsigned long long)k, (unsigned long long)a);
            int next_is_start = k + 1 < m->count && m->addrs[k + 1] == a + 4;
            if ((!next_is_start && rt_dispatch_lookup(a + 4)) || rt_dispatch_lookup(a + 2)) bad_neg++;
        }
        if (rt_dispatch_lookup(m->base - 4)) bad_neg++;
        failures += bad > 0;
        CHECK(!bad_neg, "%s: %llu addresses that are not function starts dispatch to a function", m->name,
              (unsigned long long)bad_neg);
        uint64_t lo = m->count ? m->addrs[0] : 0, hi = m->count ? m->addrs[m->count - 1] : 0;
        printf("  %-8s %8llu functions, first %#llx, last %#llx: %s\n", m->name, (unsigned long long)m->count,
               (unsigned long long)lo, (unsigned long long)hi, bad || bad_neg ? "FAIL" : "ok");
        total += m->count;
    }
    printf("  total    %8llu functions\n", (unsigned long long)total);
}

static void bench(const RtModule *mods, int n) {
    uint64_t total = 0, sink = 0;
    double t0 = now_s();
    for (int i = 0; i < n; i++) {
        for (uint64_t k = 0; k < mods[i].count; k++) sink += (uintptr_t)rt_dispatch_lookup(mods[i].addrs[k]);
        total += mods[i].count;
    }
    double dt = now_s() - t0;
    __asm__ volatile("" ::"r"(sink));
    if (total) printf("lookup: %.1f ns per function start (address order)\n", dt * 1e9 / (double)total);
}

// Memory SVCs without modules: heap, physical memory in the alias region, a stack move, QueryMemory, GetInfo.
static void check_memory(void) {
    const RtGuestLayout *g = mem_layout();
    RtMemoryInfo q;
    uint64_t heap = 0, v = 0;
    int before = failures;
    CHECK(mem_set_heap_size(0x400000, &heap) == 0 && heap == g->heap.base, "SetHeapSize 4 MiB");
    memset((void *)(uintptr_t)heap, 0xAB, 0x400000);
    mem_query(heap + 0x1000, &q);
    CHECK(q.base == heap && q.size == 0x400000 && q.state == 5 && q.perm == 3, "QueryMemory on the heap");
    CHECK(mem_set_heap_size(0x300000, &heap) != 0, "SetHeapSize accepts a size that is not a 2 MiB multiple");

    uint64_t a = g->alias.base + 0x100000;
    CHECK(mem_map_physical(a, 0x10000) == 0, "MapPhysicalMemory");
    ST64(a + 0x8000, 0x1234);
    CHECK(mem_map_physical(a - 0x4000, 0x20000) == 0 && LD64(a + 0x8000) == 0x1234,
          "MapPhysicalMemory over a mapped range lost its contents");
    mem_query(a, &q);
    CHECK(q.base == a - 0x4000 && q.size == 0x20000 && q.state == 5, "QueryMemory on mapped alias pages");
    mem_info(7, &v);
    CHECK(v == 0x400000 + 0x20000, "GetInfo 7 (used memory) %#llx", (unsigned long long)v);

    uint64_t stack = g->stack.base + 0x100000;
    ST64(a + 8, 0x99);
    CHECK(mem_map(stack, a, 0x4000) == 0 && LD64(stack + 8) == 0x99, "MapMemory alias -> stack did not copy");
    ST64(stack + 0x10, 0x5678);
    mem_query(stack, &q);
    CHECK(q.base == stack && q.size == 0x4000 && q.state == 0xB, "QueryMemory on a moved stack");
    mem_query(a, &q);
    CHECK(q.base == a && q.state == 5 && q.perm == 0, "QueryMemory on a moved stack's source");
    CHECK(mem_unmap_physical(a, 0x4000) != 0, "UnmapPhysicalMemory under a moved stack");
    CHECK(mem_unmap(stack, a, 0x4000) == 0 && LD64(a + 0x10) == 0x5678, "UnmapMemory did not copy the stack back");

    CHECK(mem_unmap_physical(a - 0x4000, 0x20000) == 0, "UnmapPhysicalMemory");
    mem_query(a, &q);
    CHECK(q.state == 0 && q.base == g->alias.base && q.size == g->alias.size, "QueryMemory on the free alias region");
    CHECK(mem_map_physical(a, 0x1000) == 0 && LD64(a + 0x10) == 0 && mem_unmap_physical(a, 0x1000) == 0,
          "remapped physical memory is not zeroed");
    CHECK(mem_map_physical(a, 0x100000000ull) == 0x10801, "MapPhysicalMemory beyond the pool is not LimitReached");
    mem_query(RT_HOSTFN_BASE + 0x40, &q);
    CHECK(q.state == 0x10 && q.base == RT_HOSTFN_BASE, "QueryMemory on the host-function window");
    mem_query(g->alias.base + g->alias.size + 0x1000, &q);
    CHECK(q.state == 3 && q.base == g->alias.base + g->alias.size, "QueryMemory on host memory");
    CHECK(mem_set_heap_size(0, &heap) == 0, "SetHeapSize 0");
    printf("memory: heap, physical memory, stack move, QueryMemory, GetInfo: %s\n", failures > before ? "FAIL" : "ok");
}

// The executable's unwind table (plat_exe_functions, which kernel.c's preemption check reads): ascending, apart, and one
// range holds this function.
typedef struct { uint32_t at, last; uint64_t n, holding, bad; } FnScan;

static void fn_scan(void *ctx, uint32_t lo, uint32_t hi) {
    FnScan *s = ctx;
    s->bad += hi <= lo || (s->n && lo < s->last);
    s->holding += lo <= s->at && s->at < hi;
    s->last = hi;
    s->n++;
}

static int selftest(void);

static void check_unwind_table(void) {
    FnScan s = {.at = (uint32_t)((uintptr_t)selftest - plat_exe_base())};
    size_t n = plat_exe_functions(fn_scan, &s);
    CHECK(n > 1000 && n == s.n && !s.bad && s.holding == 1,
          "unwind table: %zu functions, %llu out of order, %llu hold selftest", n, (unsigned long long)s.bad,
          (unsigned long long)s.holding);
    printf("unwind table: %zu functions\n", n);
}

static int selftest(void) {
    static RtModule mods[MAX_MODULES];
    int n = rt_linked_modules(mods, MAX_MODULES);

    check_cpu();
    check_layout();
    uint64_t probe = hostfn_register("<selftest probe>", host_probe);

    double t0 = now_s();
    hostfn_seal();
    double dt = now_s() - t0;
    RtDispatchStats s = rt_dispatch_stats();
    printf("dispatch: %d modules linked, table covers %#llx-%#llx: %llu slots, %.1f MiB reserved, built in %.0f ms\n",
           n, (unsigned long long)s.lo, (unsigned long long)s.hi, (unsigned long long)s.slots,
           (double)s.table_bytes / (1 << 20), dt * 1e3);
    check_modules(mods, n);
    CHECK(s.functions > 0, "no functions linked");
    Cpu *c = plat_aligned_alloc(sizeof(Cpu), 64);
    memset(c, 0, sizeof *c);
    uint64_t r = rt_call(c, probe, 1, (uint64_t)7);
    CHECK(rt_dispatch_lookup(probe) && r == 42 && host_probe_hits == 1 && c->x[30] == 0,
          "a registered host function does not dispatch through rt_call");
    CHECK(!rt_dispatch_lookup(probe + 16), "an unregistered host-function address dispatches");
    CHECK(rt_dispatch_lookup(RT_RET_HOST), "the rt_call return sentinel is not registered");
    // a hooked function's every site runs the replacement: here its own entry's, through the dispatcher
    long sites = fnhook_sites();
    CHECK(sites >= (long)s.functions && fnhook_probe(), "FN_ENTER sites: %ld for %llu functions, or one is not a no-op",
          sites, (unsigned long long)s.functions);
    uint64_t target = mods[0].addrs[mods[0].count / 2];
    int hits = host_probe_hits;
    fnhook_replace(target, host_probe);
    int written = fnhook_install();
    r = rt_call(c, target, 1, (uint64_t)7);
    CHECK(written > 0 && r == 42 && host_probe_hits == hits + 1, "a hooked function does not run its replacement");
    printf("fnhook: %ld sites, %d written for %#llx\n", sites, written, (unsigned long long)target);
    plat_aligned_free(c);
    bench(mods, n);

    void *k1 = mem_kernel_alloc(0x200, 16), *k2 = mem_kernel_alloc(0x2000, 0x1000);
    CHECK((uintptr_t)k1 - RT_KERNEL_BASE < RT_KERNEL_SIZE && !((uintptr_t)k2 & 0xFFF) && k1 != k2,
          "kernel-region allocation");
    mem_kernel_free(k1, 0x200);
    CHECK(mem_kernel_alloc(0x200, 16) == k1, "a freed kernel-region block is not reused");
    check_memory();
    check_unwind_table();

    float used, total, proc;
    plat_mem_info(&used, &total, &proc);
    if (proc >= 0) printf("process: working set %.0f MiB\n", proc);
    printf("selftest: %s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}

static int usage(const char *argv0) {
    fprintf(stderr, "usage: %s [--exefs DIR] [--romfs DIR] [--profile DIR] [--selftest | --probe-loader | "
                    "--probe-cfg | --probe-kernel | --probe-ipc | --probe-services | --probe-fs | --probe-gfx-abi | "
                    "--probe-nvn | --probe-nvn-tex | --probe-window | --probe-shader | --probe-vkmem | "
                    "--probe-vkexec | --probe-draw-stats | --probe-astc | --probe-fsr | --probe-movie | --probe-mods | --prepare-shaders | --warm-shaders | --boot |--seconds S [--shot PNG]]\n", argv0);
    return 2;
}

// Paths for a copied folder (tools/package_build.py). Per path: XC2_EXEFS, XC2_ROMFS, XC2_PROFILE_DIR, else the
// matching folder next to xc2.exe if it exists, else the path baked in at build time. Relative environment values
// and sibling folders are resolved from xc2.exe, never the process working directory, so a shortcut's "Start in"
// setting has no effect. A build copied to another machine can name a drive that machine lacks: a profile folder
// that cannot be made at the baked path goes next to xc2.exe instead.
static char pp_exefs[PLAT_PATH_MAX * 2], pp_romfs[PLAT_PATH_MAX * 2], pp_profile[PLAT_PATH_MAX * 2];
static int pp_exefs_portable, pp_profile_explicit;

// Resolve one override or a sibling path with its required file or directory, falling back to the build default.
static const char *portable_path(const char *dir, const char *var, const char *sub, const char *must_file, int must_dir,
                                 char *out, size_t cap, const char *fallback) {
    const char *e = cfg_get(var);
    if (e && *e) {
        int abs_path = e[0] == '\\' || e[0] == '/' || e[1] == ':';
        if (abs_path) snprintf(out, cap, "%s", e);
        else snprintf(out, cap, "%s/%s", dir, e);
        return out;
    }
    char probe[PLAT_PATH_MAX * 3];
    snprintf(out, cap, "%s/%s", dir, sub);
    if (must_dir) return plat_dir_exists(out) ? out : fallback;
    snprintf(probe, sizeof probe, "%s/%s", out, must_file);
    return plat_file_exists(probe) ? out : fallback;
}

// Resolve copied-folder defaults from xc2.exe's folder so shortcut working directories do not change them.
static void portable_paths(RtConfig *c) {
    char exe[PLAT_PATH_MAX * 2];
    int n = plat_exe_path(exe, sizeof exe);
    char *cut = n && n < sizeof exe ? plat_last_sep(exe) : NULL;
    if (!cut) return;
    *cut = 0;
    const char *profile_env = cfg_get("XC2_PROFILE_DIR");
    pp_profile_explicit = profile_env && *profile_env;
    c->exefs = portable_path(exe, "XC2_EXEFS", "exefs", "main.npdm", 0, pp_exefs, sizeof pp_exefs, c->exefs);
    const char *exefs_env = cfg_get("XC2_EXEFS");
    pp_exefs_portable = !(exefs_env && *exefs_env) && c->exefs == pp_exefs;
    c->romfs = portable_path(exe, "XC2_ROMFS", "romfs", "romfs.bin", 0, pp_romfs, sizeof pp_romfs, c->romfs);
    c->profile = portable_path(exe, "XC2_PROFILE_DIR", "profile", NULL, 1, pp_profile, sizeof pp_profile, c->profile);
    if (!pp_profile_explicit && !pp_exefs_portable && c->profile == pp_profile) c->profile = rt_default_profile;
}

// After the command line, migrate a baked profile only when the portable profile is empty.
static void profile_fallback(RtConfig *c) {
    if (pp_profile_explicit || (c->profile != rt_default_profile && c->profile != pp_profile) || !*pp_profile) return;
    if (pp_exefs_portable && c->exefs == pp_exefs) {
        int use_portable = fs_profile_select(rt_default_profile, pp_profile);
        if (use_portable < 0)
            rt_fatal("cannot safely choose between profile folders %s and %s; choose one with --profile DIR or "
                     "XC2_PROFILE_DIR. Neither folder was overwritten.", rt_default_profile, pp_profile);
        c->profile = use_portable ? pp_profile : rt_default_profile;
        if (use_portable) return;
    }
    if (c->profile == pp_profile) c->profile = rt_default_profile;
    plat_file_mkdir_p(c->profile);
    if (plat_dir_exists(c->profile)) return;
    rt_log("cfg: cannot use the profile folder %s: using %s", c->profile, pp_profile);
    c->profile = pp_profile;
}

int main(int argc, char **argv) {
    mem_init();   // first: claim the guest address space before anything else can land there; reads xc2.ini
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
#ifdef _WIN32
    const char *watch = cfg_get("XC2_WATCH");
    if (watch && *watch) {
        watch_page = strtoull(watch, NULL, 16) & ~4095ull;
        AddVectoredExceptionHandler(1, watch_handler);
        CloseHandle(CreateThread(NULL, 0, watch_thread, NULL, 0, NULL));
    }
#endif
    crash_init();
#ifdef _WIN32
    AddVectoredExceptionHandler(0, diag_handler);
#endif
    parse_trace();
    prof_start();
    // Timed guest waits (kernel.c block_inner) sleep in whole milliseconds; at the default 15.6 ms tick a 1 ms wait
    // costs a full tick. XC2_TIMER_1MS=0 keeps the default for comparison.
    if (cfg_bool("XC2_TIMER_1MS")) plat_timer_1ms();
    // XC2_POWER_THROTTLING=1 leaves Windows free to put the game in EcoQoS while its window is behind another, as test
    // runs (XC2_BACKGROUND_WINDOW) and a game left running behind a browser are.
    if (!cfg_bool("XC2_POWER_THROTTLING") && !plat_no_power_throttling()) rt_log("cpu: power throttling opt-out refused");
    // The level the game was built for (cpu_level.h): a frame-rate report from a v2 build is one without hardware
    // FMA, whose fused multiply-adds run in software (runtime/fma.c).
    rt_log("cpu: build x86-64-v%d, processor x86-64-v%d%s", XC2_CPU_LEVEL, cpu_level_host(),
           XC2_CPU_LEVEL < 3 ? " (no FMA instructions: fused multiply-adds run in software)" : "");
    cfg =(RtConfig){.exefs = rt_default_exefs, .romfs = rt_default_romfs, .profile = rt_default_profile,
                     .gpu = cfg_get("XC2_GPU")};
    portable_paths(&cfg);   // command-line paths below still win
    if (cfg.gpu && strcmp(cfg.gpu, "null") && strcmp(cfg.gpu, "vulkan")) {
        rt_logf("XC2_GPU must be null or vulkan, not '%s'\n", cfg.gpu);
        return 2;
    }
    const char *mode = NULL, *replay_dir = NULL;
    for (int i = 1; i < argc; i++) {
        const char **path = !strcmp(argv[i], "--exefs") ? &cfg.exefs : !strcmp(argv[i], "--romfs") ? &cfg.romfs
                          : !strcmp(argv[i], "--profile") ? &cfg.profile : NULL;
        if (path) {
            if (++i == argc) return usage(argv[0]);
            *path = argv[i];
        } else if (!strcmp(argv[i], "--replay")) {
            if (mode || ++i == argc) return usage(argv[0]);
            replay_dir = argv[i];
            mode = "--replay";
        } else if (!strcmp(argv[i], "--seconds")) {
            char *end;
            if (++i == argc) return usage(argv[0]);
            double s = strtod(argv[i], &end);
            if (*end || !(s > 0) || s > 1e6) return usage(argv[0]);
            cfg.seconds = s;
        } else if (!strcmp(argv[i], "--shot")) {
            if (++i == argc) return usage(argv[0]);
            cfg.shot = argv[i];
        } else if (!mode && !strncmp(argv[i], "--", 2)) {
            mode = argv[i];
        } else {
            return usage(argv[0]);
        }
    }
    if (cfg.shot && !cfg.seconds) return usage(argv[0]);
    if (cfg.seconds && mode) return usage(argv[0]);
    log_open(!mode);
    if (!mode) {
        profile_fallback(&cfg);
        cfg.boot = cfg.seconds > 0;   // --seconds starts the game like --boot, with its checkpoints
        rt_boot();
        return 0;
    }
    if (!strcmp(mode, "--selftest")) return selftest();
    if (!strcmp(mode, "--probe-loader")) return probe_loader();
    if (!strcmp(mode, "--probe-cfg")) return probe_cfg();
    if (!strcmp(mode, "--probe-kernel")) return probe_kernel();
    if (!strcmp(mode, "--probe-ipc")) return probe_ipc();
    if (!strcmp(mode, "--probe-services")) return probe_services();
    if (!strcmp(mode, "--probe-fs")) return probe_fs();
    if (!strcmp(mode, "--probe-gfx-abi")) return probe_gfx_abi();
    if (!strcmp(mode, "--probe-nvn")) return probe_nvn();
    if (!strcmp(mode, "--probe-nvn-tex")) return probe_nvn_tex();
    if (!strcmp(mode, "--probe-window")) return probe_window();
    if (!strcmp(mode, "--probe-shader")) return probe_shader();
    if (!strcmp(mode, "--probe-vkmem")) return probe_vkmem();
    if (!strcmp(mode, "--probe-vkexec")) return probe_vkexec();
    if (!strcmp(mode, "--probe-draw-stats")) return probe_draw_stats();
    if (!strcmp(mode, "--probe-astc")) return probe_astc();
    if (!strcmp(mode, "--probe-vkdevice")) return probe_vkdevice();
    if (!strcmp(mode, "--probe-fsr")) return probe_fsr();
    if (!strcmp(mode, "--probe-movie")) return probe_movie();
    if (!strcmp(mode, "--probe-mods")) return probe_mods();
    if (!strcmp(mode, "--prepare-shaders")) return vk_pipeline_prepare_shaders();
    if (!strcmp(mode, "--warm-shaders")) return vk_pipeline_warm_shaders();
    if (!strcmp(mode, "--replay")) return replay_main(replay_dir);
    if (!strcmp(mode, "--boot")) { cfg.boot = 1; rt_boot(); return 0; }
    return usage(argv[0]);
}
