// The PS5 title's start-up, before the runtime's main (runtime/main.c): the shell's splash dismissed, the data folder
// chosen (where the title may write: /data/XC2/ after a test write there, else the title's own /download0/XC2/), the
// PS5 defaults of the runtime's settings, the start-up notification; and the title's end when main returns, which must
// not be exit() (ps5/native/app_crt.cpp calls catchReturnFromMain).
//
// SPDX-License-Identifier: MIT
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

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
    if (freopen(path, "w", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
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

static int title_main(int argc, char **argv, char **envp) {
    (void)envp;
    sampler_start();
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
