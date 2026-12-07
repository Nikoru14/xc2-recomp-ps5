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

// Before every other constructor: what they read (the data folder, the settings' defaults) is set first.
__attribute__((constructor(101))) static void ps5_title_start(void) {
    sceSystemServiceHideSplashScreen();
    const char *dir = writable("/data/XC2/") ? "/data/XC2/" : writable("/download0/XC2/") ? "/download0/XC2/" : NULL;
    if (dir) ps5_set_data_dir(dir);
    char path[512];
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

void catchReturnFromMain(int status) {
    if (status) {
        char msg[256];
        snprintf(msg, sizeof msg, "XC2 Recomp stopped (status %d). See %slogs/xc2.log", status, ps5_data_dir());
        ps5_notify(msg);
    }
    plat_exit(status);
}
