// Frame timing (XC2_TRACE=perf, the frame-time summary, the performance overlay's counts), the A/B switches (rt_ab,
// rt_knob) and XC2_ONE_PER_CORE. The sampling profiler (XC2_PROFILE) is the OS's (prof_win.c); without one the weak
// prof_sampler_* below do nothing.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "callcap.h"
#include "cfg.h"
#include "flight.h"
#include "gfx.h"
#include "host.h"
#include "perfmon.h"
#include "prof.h"
#include "platform/platform.h"

volatile uint32_t prof_render_tid, prof_main_tid, prof_replay_tid;

__attribute__((weak)) int prof_sampler_start(void) {
    if (cfg_get("XC2_PROFILE")) rt_log("prof: XC2_PROFILE: no sampling profiler on this OS");
    return 0;
}
__attribute__((weak)) void prof_sampler_write(void) {}
__attribute__((weak)) void prof_sampler_frame(uint64_t frame, uint64_t now, uint64_t d) { (void)frame, (void)now, (void)d; }

// XC2_TRACE=perf, XC2_FLIGHT=1 or the full performance overlay: event counts are taken. Wait times are always taken
// (frame-time summary). perf_base: the part fixed at start.
static int perf_on, perf_base;
static int overlay;   // performance overlay mode (perf_set_overlay): 0 off, 1 fps, 2 full
static uint64_t ftg_frame, ftg_world_us;   // XC2_FT_FROM_FRAME / XC2_FT_FROM_WORLD (see ftg_add): 0 off

void perf_set_overlay(int mode) {
    __atomic_store_n(&overlay, mode, __ATOMIC_RELAXED);
    __atomic_store_n(&perf_on, perf_base || mode == 2, __ATOMIC_RELAXED);
}

// The flight recorder takes the GPU busy time per frame too, so its timestamps are on with it.
int perf_gpu_timing(void) {
    return (rt_trace & RT_TRACE_PERF) || __atomic_load_n(&overlay, __ATOMIC_RELAXED) == 2 || flight_on;
}

static volatile int64_t gpu_busy_total;

void perf_gpu_busy(uint64_t ns) { plat_add64(&gpu_busy_total, (int64_t)ns); }

uint64_t perf_gpu_busy_total(void) { return (uint64_t)__atomic_load_n(&gpu_busy_total, __ATOMIC_RELAXED); }

// GPU busy time per frame, by the frame whose parts were submitted (not by when the timestamps were read, which lags the
// present by the frames in flight). One writer, the completion thread; readers check the slot's frame around the read.
#define GPU_FRAMES 64
static struct { volatile uint64_t frame, ns; } gpu_frames[GPU_FRAMES];
static volatile uint64_t gpu_frames_done;

void perf_gpu_part(uint64_t frame, uint64_t ns) {
    __typeof__(gpu_frames[0]) *g = &gpu_frames[frame % GPU_FRAMES];
    if (__atomic_load_n(&g->frame, __ATOMIC_RELAXED) != frame) {
        __atomic_store_n(&g->frame, 0, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&g->ns, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g->frame, frame, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g->ns, g->ns + ns, __ATOMIC_RELAXED);
}

void perf_gpu_frame_done(uint64_t frame) { __atomic_store_n(&gpu_frames_done, frame, __ATOMIC_RELEASE); }

int perf_gpu_frame_ns(uint64_t frame, uint64_t *ns) {
    if (__atomic_load_n(&gpu_frames_done, __ATOMIC_ACQUIRE) < frame) return 0;
    __typeof__(gpu_frames[0]) *g = &gpu_frames[frame % GPU_FRAMES];
    uint64_t f = __atomic_load_n(&g->frame, __ATOMIC_ACQUIRE), v = __atomic_load_n(&g->ns, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    *ns = f == frame && __atomic_load_n(&g->frame, __ATOMIC_RELAXED) == frame ? v : 0;   // no timed part: none
    return 1;
}

void prof_start(void) {
    flight_init();
    callcap_init();
    fnprof_init();
    atexit(perf_summary_flush);   // boot.c's _exit path goes through prof_write instead
    perf_base = (rt_trace & RT_TRACE_PERF) || flight_on;
    perf_on = perf_base || overlay == 2;
    const char *e = cfg_get("XC2_FT_FROM_FRAME");
    ftg_frame = e && *e ? strtoull(e, NULL, 10) : 0;
    e = cfg_get("XC2_FT_FROM_WORLD");
    ftg_world_us = e && *e && atof(e) > 0 ? (uint64_t)(atof(e) * 1e6) : 0;
    if (prof_sampler_start()) atexit(prof_write);   // a --seconds run ends in _exit: boot.c calls prof_write itself first
}

void prof_write(void) {
    perf_summary_flush();
    flight_exit();
    prof_sampler_write();
}

// ---- XC2_TRACE=perf: frame interval and the time the render thread spends waiting, logged every 60 presents. The
// flight recorder (XC2_FLIGHT=1, flight.c) takes the same numbers per frame.
static uint64_t wait_ns[PERF_N], frame_ns[PERF_N], worst_ns[PERF_N];   // window totals, this frame, the slowest frame
// This frame's waits of the replay thread alone, and this frame's spans (perf_span, any thread). frame_ns holds both
// threads' waits, so the two overlap; the flight recorder writes them apart.
static uint64_t rep_frame_ns[PERF_N];
static uint64_t span_ns[PERF_SPAN_N];
// The render thread's drain time per reason since the previous present (perf_why); perf_present takes and clears it.
static uint64_t why_ns[PERF_WHY_N];

void perf_why(int why, uint64_t d) {
    if (plat_thread_id() != prof_render_tid) return;   // the other threads' drains are not the frame's
    __atomic_fetch_add(&why_ns[why], d, __ATOMIC_RELAXED);
}

uint64_t perf_begin(void) { return kern_now_ns(); }

void perf_replay_thread(void) { prof_replay_tid = plat_thread_id(); }
void perf_main_thread(void) { prof_main_tid = plat_thread_id(); }

void perf_end(int kind, uint64_t t0) {
    if (!t0) return;
    uint32_t tid = plat_thread_id();
    if (tid != prof_render_tid && tid != prof_replay_tid) return;
    uint64_t d = kern_now_ns() - t0;
    if (tid == prof_render_tid && !prof_replay_tid) {   // one thread adds: no atomics on the synchronous path
        wait_ns[kind] += d;
        frame_ns[kind] += d;
        return;
    }
    __atomic_fetch_add(&wait_ns[kind], d, __ATOMIC_RELAXED);
    __atomic_fetch_add(&frame_ns[kind], d, __ATOMIC_RELAXED);
    if (tid == prof_replay_tid) __atomic_fetch_add(&rep_frame_ns[kind], d, __ATOMIC_RELAXED);
}

void perf_span(int kind, uint64_t t0) {
    if (!t0) return;
    __atomic_fetch_add(&span_ns[kind], kern_now_ns() - t0, __ATOMIC_RELAXED);
}

static volatile int64_t other_wait_ns;     // perf_gpu_wait on threads other than the render thread, over the window
static volatile int64_t render_wait_ns;    // the same on the render thread
void (*perf_gpu_stats)(PerfGpu *out);

void perf_gpu_wait(uint64_t t0) {
    if (!t0 || !__atomic_load_n(&perf_on, __ATOMIC_RELAXED)) return;
    int64_t d = (int64_t)(kern_now_ns() - t0);
    plat_add64(plat_thread_id() == prof_render_tid ? &render_wait_ns : &other_wait_ns, d);
}

static volatile int64_t replay_ns;         // perf_replay: summed over the window, any thread
static volatile int64_t frame_replay_ns;   // the same since the previous present (frame-time summary)

void perf_replay(uint64_t t0) {
    if (!t0) return;
    int64_t d = (int64_t)(kern_now_ns() - t0);
    plat_add64(&frame_replay_ns, d);
    if (__atomic_load_n(&perf_on, __ATOMIC_RELAXED)) plat_add64(&replay_ns, d);
}

static volatile int64_t counts[PERF_CNT_N];   // running totals: the perf log and the flight recorder take differences

void perf_count(int kind) {
    if (__atomic_load_n(&perf_on, __ATOMIC_RELAXED)) plat_inc64(&counts[kind]);
}

void perf_count_by(int kind, uint64_t n) {
    if (__atomic_load_n(&perf_on, __ATOMIC_RELAXED)) plat_add64(&counts[kind], (int64_t)n);
}

// ---- Frame-time summary, always on: every 60 s of play and at exit one line of frame count, mean fps, 1% low and the
// frames over 25/50/100 ms, then the worst frames of the period with the render thread's waits in them. Per frame: a
// histogram increment, the compare against the worst list, a memset of the wait array. No allocation.
#define FT_BINS 1024              // 0.25 ms bins up to 256 ms; slower frames land in the last bin
#define FT_WORST 5
#define FT_PERIOD_NS 60000000000ull
typedef struct { uint64_t frame, ns, wait[PERF_N], replay; } FtWorst;
static struct {
    uint64_t t0, frames, sum, over25, over50, over100, skipped;   // skipped: title, movie or cutscene presents left out
    uint32_t hist[FT_BINS];
    FtWorst worst[FT_WORST];   // slowest first
    int nworst;
} ft;
static uint64_t summary_t0;   // start of the current period (0: not started)

// The frame time of the slowest 1% of frames (the bin's upper edge, ns), 0 without frames.
static uint64_t ft_low_ns(const uint32_t *hist, uint64_t frames) {
    uint64_t cut = (frames + 99) / 100, acc = 0;
    for (int b = FT_BINS - 1; b >= 0; b--) {
        acc += hist[b];
        if (acc >= cut) return (uint64_t)(b + 1) * 250000ull;
    }
    return 0;
}

static void ft_report(uint64_t now, const char *tag) {
    if (ft.frames && ft.sum) {
        uint64_t low = ft_low_ns(ft.hist, ft.frames);
        // The duration is the time the counted frames took, not the wall time of the period: the title and the
        // cutscenes are left out of both, so a period that began on the title does not stretch.
        rt_log("frametime: %s: %llu frames in %.1f s, mean %.1f fps, 1%% low %.1f fps, over 25 ms %llu, 50 ms %llu, 100 ms %llu, "
               "%llu boot, title or cutscene presents left out",
               tag, (unsigned long long)ft.frames, ft.sum / 1e9, ft.frames * 1e9 / ft.sum, low ? 1e9 / low : 0.0,
               (unsigned long long)ft.over25, (unsigned long long)ft.over50, (unsigned long long)ft.over100,
               (unsigned long long)ft.skipped);
        for (int i = 0; i < ft.nworst; i++) {
            const FtWorst *w = &ft.worst[i];
            rt_log("frametime:   worst frame %llu: %.1f ms; shader translation %.1f, pipeline build %.1f, texture upload %.1f (astc %.1f), replay %.1f, fence/present wait %.1f, pacing %.1f",
                   (unsigned long long)w->frame, w->ns / 1e6, w->wait[PERF_XLATE] / 1e6, w->wait[PERF_PIPE] / 1e6,
                   w->wait[PERF_TEX] / 1e6, w->wait[PERF_ASTC] / 1e6, w->replay / 1e6,
                   (w->wait[PERF_FENCE] + w->wait[PERF_DRAIN]) / 1e6, w->wait[PERF_PACE] / 1e6);
        }
    } else if (ft.skipped) {
        rt_log("frametime: %s: no play frames, %llu boot, title or cutscene presents left out", tag,
               (unsigned long long)ft.skipped);
    }
    memset(&ft, 0, sizeof ft);
    ft.t0 = now;
}

// XC2_FT_FROM_FRAME=<n> or XC2_FT_FROM_WORLD=<s> (world clock): one more summary at exit, over the presents from that
// frame, or from that world time, on. A short run's 1% low is set by its first frames (boot, the title screen), so the
// play alone is reported separately. The window starts at the first present at or after the start point.
static struct {
    uint64_t t0, frames, sum, over25, over50, over100, first;
    uint32_t hist[FT_BINS];
} ftg;

static void ftg_add(uint64_t frame, uint64_t d) {
    if (!ftg_frame && !ftg_world_us) return;
    if (!ftg.frames) {   // the window has not started: its first present is the one at or after the start point
        int64_t w = ftg_world_us ? frame_step_world_us() : -1;
        int go = (ftg_frame && frame >= ftg_frame) || (ftg_world_us && w >= (int64_t)ftg_world_us);
        if (!go) return;
        ftg.first = frame, ftg.t0 = kern_now_ns();
    }
    ftg.frames++;
    ftg.sum += d;
    uint64_t b = d / 250000ull;
    ftg.hist[b < FT_BINS ? b : FT_BINS - 1]++;
    if (d > 25000000ull) ftg.over25++;
    if (d > 50000000ull) ftg.over50++;
    if (d > 100000000ull) ftg.over100++;
}

static void ftg_report(uint64_t now) {
    if (!ftg.frames || !ftg.sum) return;
    uint64_t low = ft_low_ns(ftg.hist, ftg.frames);
    rt_log("frametime: from frame %llu (%s): %llu frames in %.1f s, mean %.1f fps, 1%% low %.1f fps, over 25 ms %llu, 50 ms %llu, 100 ms %llu",
           (unsigned long long)ftg.first, ftg_frame ? "XC2_FT_FROM_FRAME" : "XC2_FT_FROM_WORLD",
           (unsigned long long)ftg.frames, ftg.sum / 1e9, ftg.frames * 1e9 / ftg.sum, low ? 1e9 / low : 0.0,
           (unsigned long long)ftg.over25, (unsigned long long)ftg.over50, (unsigned long long)ftg.over100);
}

__attribute__((weak)) void gfx_exit_log(void) {}

void perf_summary_flush(void) {   // at exit (prof_write)
    callcap_finish();
    fnprof_report();
    if (summary_t0) {
        ft_report(kern_now_ns(), "exit");
        ftg_report(kern_now_ns());
        gfx_exit_log();
    }
    summary_t0 = 0;
}

// Returns the replay time since the previous present.
static uint64_t ft_frame(uint64_t frame, uint64_t now, uint64_t d) {
    int64_t rep = plat_xchg64(&frame_replay_ns, 0);
    // Not play: the title screen (a menu), a movie or a cutscene (30 fps by design), and the boot before the title has first been
    // seen (its start-up stalls are seconds long, and the game shows no title until it is over). Without the XC2 build
    // (kind -1) nothing is left out. The first present counts as a sighting too.
    static int title_seen;
    int kind = frame_menu_kind();
    if (kind == 1) title_seen = 1;
    if (!summary_t0) {   // the first present starts the period; there is no interval yet
        summary_t0 = now;
        ft.t0 = now;
        return (uint64_t)rep;
    }
    if (kind > 0 || (kind == 0 && !title_seen)) {
        ft.skipped++;
        if (now - summary_t0 >= FT_PERIOD_NS) {
            ft_report(now, "60 s");
            summary_t0 = now;
        }
        return (uint64_t)rep;
    }
    ftg_add(frame, d);
    ft.frames++;
    ft.sum += d;
    uint64_t b = d / 250000ull;
    ft.hist[b < FT_BINS ? b : FT_BINS - 1]++;
    if (d > 25000000ull) ft.over25++;
    if (d > 50000000ull) ft.over50++;
    if (d > 100000000ull) ft.over100++;
    if (d > 25000000ull && (ft.nworst < FT_WORST || d > ft.worst[FT_WORST - 1].ns)) {
        int i = ft.nworst < FT_WORST ? ft.nworst++ : FT_WORST - 1;
        while (i > 0 && ft.worst[i - 1].ns < d) ft.worst[i] = ft.worst[i - 1], i--;
        ft.worst[i].frame = frame;
        ft.worst[i].ns = d;
        memcpy(ft.worst[i].wait, frame_ns, sizeof frame_ns);
        ft.worst[i].replay = (uint64_t)rep;
    }
    if (now - summary_t0 >= FT_PERIOD_NS) {
        ft_report(now, "60 s");
        summary_t0 = now;
    }
    return (uint64_t)rep;
}

// The second line of the 60-frame window: GPU busy time (timestamps), the time threads waited for GPU fences, VRAM and
// process memory, and which side holds the frame back. pace: the frame waited for pacing (vsync, the frame limiter) at
// least 15% of the window; gpu: the GPU was busy for 80% of the frame interval or more (without timestamps: threads
// waited for fences for half the interval or more); cpu otherwise.
static void perf_gpu_line(uint64_t frame, double interval_ms, double pace_share, uint64_t n) {
    PerfGpu g;
    memset(&g, 0, sizeof g);
    if (perf_gpu_stats) perf_gpu_stats(&g);
    double rw = plat_xchg64(&render_wait_ns, 0) / 1e6 / n, ow = plat_xchg64(&other_wait_ns, 0) / 1e6 / n;
    double gpu_ms = g.have_gpu ? g.gpu_ns / 1e6 / n : 0;
    char gs[96], vs[96];
    if (g.have_gpu) snprintf(gs, sizeof gs, "gpu avg %.2f ms (%llu parts timed, %llu not)", gpu_ms,
                             (unsigned long long)g.gpu_parts, (unsigned long long)g.gpu_missed);
    else snprintf(gs, sizeof gs, "gpu avg n/a");
    if (g.have_vram) snprintf(vs, sizeof vs, "vram %.0f of %.0f MiB%s", g.vram_used / 1048576.0, g.vram_budget / 1048576.0,
                              g.vram_exact ? "" : " (own allocations of the heap size)");
    else snprintf(vs, sizeof vs, "vram n/a");
    uint64_t res, prv;
    plat_process_memory(&res, &prv);
    double ws = res / 1048576.0, priv = prv / 1048576.0;
    const char *bound = pace_share >= 0.15 ? "pace"
                      : g.have_gpu ? (gpu_ms >= 0.8 * interval_ms ? "gpu" : "cpu")
                      : (rw + ow >= 0.5 * interval_ms ? "gpu" : "cpu");
    rt_log("perf: frame %llu: %s; fence wait per frame: render thread %.2f ms, other threads %.2f ms; %s; ram working set "
           "%.0f MiB, private %.0f MiB; bound: %s",
           (unsigned long long)frame, gs, rw, ow, vs, ws, priv, bound);
}

int rt_ab(void) {
    static int64_t period = -1;   // us of world clock; 0: off
    if (period < 0) {
        const char *e = cfg_get("XC2_AB");
        period = e && *e ? (int64_t)(atof(e) * 1e6) : 0;
    }
    int64_t w = period ? frame_step_world_us() : -1;
    if (w < 0) return 0;   // before the world clock: A
    int64_t k = w / period % 4;
    return k == 1 || k == 2;
}

int rt_knob(const char *name, const char *def) {
    char key[64];
    snprintf(key, sizeof key, "XC2_%s", name);
    const char *e = cfg_get(key);
    if (!e || !*e) e = def;
    return !strcmp(e, "ab") ? 2 : strcmp(e, "0") != 0;
}

// XC2_ONE_PER_CORE=1: the process keeps the first logical processor of each physical core, so busy threads (the
// render thread, the guest cores, the job workers) never share a core's execution units with another; "ab" switches
// it with the A/B blocks. Off by default until measured here; Savage Wind Recomp
// reported +4-10% from the same rule on an 8-core SMT CPU.
#ifdef XC2_PS5
void ps5_cpu_layout_frame(int b);   // runtime/platform/ps5.c: XC2_CPU_LAYOUT
#endif

static void cpu_placement(void) {
#ifdef XC2_PS5
    ps5_cpu_layout_frame(rt_ab());
#endif
    static int mode = -1, applied = -1;
    static uint64_t all, one;
    if (mode < 0) {
        mode = rt_knob("ONE_PER_CORE", "0");
        int cores = plat_cpu_cores(&all, &one);
        if (mode && one && one != all)
            rt_log("cpu: %d cores, %d logical processors: one per core%s", cores, __builtin_popcountll(all),
                   mode == 2 ? " in the B blocks" : "");
        else
            mode = 0;
    }
    int on = RT_KNOB_ON(mode);
    if (on == applied) return;
    applied = on;
    plat_process_affinity(on ? one : all);
}

void perf_present(uint64_t frame) {
    static uint64_t last, sum, max, n, win_start, ab_b;
    static int64_t win_prev[PERF_CNT_N];
    prof_render_tid = plat_thread_id();
    fnprof_frame(frame);
    if (rt_trace & RT_TRACE_SCHED) kern_sched_report(frame);
    uint64_t now = kern_now_ns(), d = last ? now - last : 0;
    prof_sampler_frame(frame, now, last ? d : 0);
    uint64_t rep = ft_frame(frame, now, d);   // d is 0 on the first present: it only starts the period
    // Taken on every present, flight recorder or not, so the reasons of one frame never add up into the next
    uint64_t why[PERF_WHY_N];
    for (int k = 0; k < PERF_WHY_N; k++) why[k] = __atomic_exchange_n(&why_ns[k], 0, __ATOMIC_RELAXED);
    ab_b += rt_ab();
    cpu_placement();
    if (__atomic_load_n(&overlay, __ATOMIC_RELAXED))   // the overlay's only cost while it is off: this branch
        perfmon_frame(now, d, frame_ns, rep, __atomic_load_n(&counts[PERF_CNT_TEX_UP], __ATOMIC_RELAXED));
    kern_core_diag_frame(frame, d);
    if (flight_on) {
        PerfFrame pf;
        for (int k = 0; k < PERF_N; k++) pf.blocked[k] = frame_ns[k], pf.replay_blocked[k] = rep_frame_ns[k];
        for (int k = 0; k < PERF_SPAN_N; k++) pf.span[k] = __atomic_exchange_n(&span_ns[k], 0, __ATOMIC_RELAXED);
        for (int k = 0; k < PERF_WHY_N; k++) pf.why[k] = why[k];
        pf.replay_ns = rep;
        flight_frame(frame, now, d, &pf, counts);
    }
    callcap_frame(frame, d);
    // The 60-present window line also when an A/B test runs (XC2_AB), for tools/ab_summary.py without the cost of
    // XC2_TRACE=perf's GPU timestamps
    static int ab_on = -1;
    if (ab_on < 0) ab_on = cfg_get("XC2_AB") && *cfg_get("XC2_AB");
    if (!(rt_trace & RT_TRACE_PERF) && !ab_on) {
        memset(frame_ns, 0, sizeof frame_ns);
        memset(rep_frame_ns, 0, sizeof rep_frame_ns);
        for (int k = 0; k < PERF_SPAN_N; k++) __atomic_store_n(&span_ns[k], 0, __ATOMIC_RELAXED);
        last = now;
        return;
    }
    static uint64_t slow_ns;   // XC2_PERF_SLOW_MS (default 50): frames at least this long get a line of their own
    if (!slow_ns) {
        const char *e = cfg_get("XC2_PERF_SLOW_MS");
        slow_ns = (uint64_t)(e && atoi(e) > 0 ? atoi(e) : 50) * 1000000ull;
    }
    if (last) {
        sum += d;
        n++;
        if (d > max) max = d, memcpy(worst_ns, frame_ns, sizeof worst_ns);
        if (d >= slow_ns)
            rt_log("perf: slow frame %llu: %.1f ms; blocked pipeline %.1f xlate %.1f texture %.1f astc %.1f fence %.1f pacing %.1f",
                   (unsigned long long)frame, d / 1e6, frame_ns[PERF_PIPE] / 1e6, frame_ns[PERF_XLATE] / 1e6,
                   frame_ns[PERF_TEX] / 1e6, frame_ns[PERF_ASTC] / 1e6, frame_ns[PERF_FENCE] / 1e6,
                   frame_ns[PERF_PACE] / 1e6);
    }
    memset(frame_ns, 0, sizeof frame_ns);
    memset(rep_frame_ns, 0, sizeof rep_frame_ns);
    for (int k = 0; k < PERF_SPAN_N; k++) __atomic_store_n(&span_ns[k], 0, __ATOMIC_RELAXED);
    last = now;
    if (!win_start) win_start = now;
    if (frame % 60) return;
    uint64_t span = now - win_start;
    int64_t win[PERF_CNT_N];
    for (int i = 0; i < PERF_CNT_N; i++) {
        int64_t v = __atomic_load_n(&counts[i], __ATOMIC_RELAXED);
        win[i] = v - win_prev[i];
        win_prev[i] = v;
    }
    int64_t async = win[PERF_CNT_PIPE_ASYNC], skips = win[PERF_CNT_PIPE_SKIP], up = win[PERF_CNT_TEX_UP];
    int64_t reup = win[PERF_CNT_TEX_REUP], sskip = win[PERF_CNT_SHADER_SKIP], waited = win[PERF_CNT_PIPE_WAIT];
    int64_t oneshot = win[PERF_CNT_ONESHOT_WAIT];
    uint64_t shader_keys, shader_xlated;
    gfx_shader_counts(&shader_keys, &shader_xlated);
    if (n && span)
        rt_log("perf: frame %llu: interval avg %.2f ms max %.2f ms (%.1f fps); render thread blocked: pacing %.0f%% fence %.0f%% drain %.0f%% pipeline build %.0f%% shader xlate %.0f%% texture %.0f%% (astc %.0f%%); pipelines built in background %lld, draws skipped pending %lld, waited %lld, waiting for a shader %lld, one-shot waited %lld; textures uploaded %lld re-uploaded %lld; slowest frame: xlate %.1f ms texture %.1f ms (astc %.1f) pipeline %.1f ms fence %.1f ms; shaders: %llu keys, %llu translated; render busy avg %.2f ms; replay avg %.2f ms; ab %llu/%llu; world %.1f s",
               (unsigned long long)frame, sum / 1e6 / n, max / 1e6, n * 1e9 / sum, 100.0 * wait_ns[PERF_PACE] / span,
               100.0 * wait_ns[PERF_FENCE] / span, 100.0 * wait_ns[PERF_DRAIN] / span,
               100.0 * wait_ns[PERF_PIPE] / span, 100.0 * wait_ns[PERF_XLATE] / span,
               100.0 * wait_ns[PERF_TEX] / span, 100.0 * wait_ns[PERF_ASTC] / span, (long long)async, (long long)skips, (long long)waited, (long long)sskip, (long long)oneshot,
               (long long)up, (long long)reup, worst_ns[PERF_XLATE] / 1e6, worst_ns[PERF_TEX] / 1e6,
               worst_ns[PERF_ASTC] / 1e6, worst_ns[PERF_PIPE] / 1e6, worst_ns[PERF_FENCE] / 1e6,
               (unsigned long long)shader_keys, (unsigned long long)shader_xlated,
               (span > wait_ns[PERF_PACE] ? span - wait_ns[PERF_PACE] : 0) / 1e6 / n,
               plat_xchg64(&replay_ns, 0) / 1e6 / n, (unsigned long long)ab_b, (unsigned long long)n, frame_step_world_us() / 1e6);
    if (n && span) perf_gpu_line(frame, sum / 1e6 / n, (double)wait_ns[PERF_PACE] / span, n);
    sum = max = n = ab_b = 0;
    memset(wait_ns, 0, sizeof wait_ns);
    win_start = now;
}
