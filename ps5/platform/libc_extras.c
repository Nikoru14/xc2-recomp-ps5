// XC2 Recomp for the PlayStation 5 - libc functions no module a title loads exports.
//
// The payload SDK's stubs name them, so a call links, but the import is null at run time and its first call jumps
// to address 0 (ps5/tools/link-title.sh refuses such a link). RADV's disk cache calls these two. And the title's
// exit, at the end.
//
// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

uint64_t sceKernelReadTsc(void);

// A title's file systems have no symbolic links the title made: every path names itself.
ssize_t readlink(const char *restrict path, char *restrict buf, size_t size) {
    (void)path, (void)buf, (void)size;
    errno = EINVAL;
    return -1;
}

// As POSIX: the trailing XXXXXX of tmpl become a name no file has, created and opened for reading and writing.
int mkstemp(char *tmpl) {
    static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    size_t n = tmpl ? strlen(tmpl) : 0;
    if (n < 6 || strcmp(tmpl + n - 6, "XXXXXX")) {
        errno = EINVAL;
        return -1;
    }
    uint64_t seed = sceKernelReadTsc() ^ ((uint64_t)(uintptr_t)tmpl << 16);
    for (int attempt = 0; attempt < 1000; attempt++) {
        uint64_t v = seed + (uint64_t)attempt * 0x9e3779b97f4a7c15ull;
        for (int i = 0; i < 6; i++, v /= 62) tmpl[n - 6 + i] = digits[v % 62];
        int fd = open(tmpl, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    errno = EEXIST;
    return -1;
}

// exit, _Exit and _exit (ps5/tools/link-title.sh wraps them): a title that exits gets CE-108255-1. The shell closes it
// instead, which takes a moment: wait for it here. stdio is flushed first so the logs are complete.
int sceSystemServiceLoadExec(const char *path, const char *const *argv);
int sceKernelUsleep(unsigned int microseconds);

static _Noreturn void close_title(void) {
    fflush(NULL);
    sceSystemServiceLoadExec("exit", NULL);
    for (;;) sceKernelUsleep(100000);
}

_Noreturn void __wrap_exit(int status) {
    (void)status;
    close_title();
}

_Noreturn void __wrap__Exit(int status) {
    (void)status;
    close_title();
}

_Noreturn void __wrap__exit(int status) {
    (void)status;
    close_title();
}
