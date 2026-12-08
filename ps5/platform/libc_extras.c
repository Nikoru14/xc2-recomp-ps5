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

// zstd's tracing hooks: the library declares them weak and calls them when they are defined. A weak reference no
// module defines is an import the title converter refuses (ps5-native-tool: "no public SDK stub exports required
// symbol ZSTD_trace_decompress_begin"). Defined here as zstd's "no tracing" answer: a begin returns 0, so no end is
// called. ps5/kit/build_deps.sh also builds zstd with ZSTD_TRACE=0, which drops the references.
struct ZSTD_CCtx_s;
struct ZSTD_DCtx_s;
struct ZSTD_CCtx_params_s;
typedef unsigned long long ZSTD_TraceCtx;
typedef struct ZSTD_Trace ZSTD_Trace;
ZSTD_TraceCtx ZSTD_trace_compress_begin(struct ZSTD_CCtx_s const *cctx) {
    (void)cctx;
    return 0;
}
void ZSTD_trace_compress_end(ZSTD_TraceCtx ctx, ZSTD_Trace const *trace) { (void)ctx, (void)trace; }
ZSTD_TraceCtx ZSTD_trace_decompress_begin(struct ZSTD_DCtx_s const *dctx) {
    (void)dctx;
    return 0;
}
void ZSTD_trace_decompress_end(ZSTD_TraceCtx ctx, ZSTD_Trace const *trace) { (void)ctx, (void)trace; }

// ---- _umtx_op's word waits, for RADV (link-title.sh links with --wrap=_umtx_op). Mesa's util/futex.c waits on a
// 32-bit word with UMTX_OP_WAIT_UINT and wakes with UMTX_OP_WAKE. The runtime's own word waits lost wakes on the console
// when they went through _umtx_op (runtime/platform/ps5.c word_wait), and RADV's pipeline builds stalled for seconds in
// the same runs, so these two pairs park on pthread condition variables instead, as the runtime's do now: a waiter looks
// at its word under the mutex of a bucket chosen by the word's address, and a waker takes that mutex after the change.
// A sleep lasts at most 50 ms and then ends as a spurious wake, which a futex's callers allow. Every other operation
// goes to the kernel.
#include <pthread.h>
#include <sys/umtx.h>
#include <time.h>

int __real__umtx_op(void *obj, int op, u_long val, void *uaddr, void *uaddr2);

#define UPARK_N 64
#define UPARK_MAX_NS 50000000ull
static struct { pthread_mutex_t m; pthread_cond_t c; } upark[UPARK_N];
static pthread_once_t upark_once = PTHREAD_ONCE_INIT;

static void upark_init(void) {
    for (int i = 0; i < UPARK_N; i++) {
        pthread_mutex_init(&upark[i].m, NULL);
        pthread_cond_init(&upark[i].c, NULL);
    }
}

static int upark_of(const void *w) { return (int)(((uintptr_t)w >> 4) * 0x9E3779B1u >> 26) & (UPARK_N - 1); }

static uint64_t now_ns(clockid_t clock) {
    struct timespec ts;
    clock_gettime(clock, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// How long a wait may sleep, from _umtx_op's timeout arguments: a struct _umtx_time (relative, or absolute on its
// clock) or a relative struct timespec, uaddr giving its size; UINT64_MAX without one.
static uint64_t wait_limit(void *uaddr, void *uaddr2) {
    if (!uaddr2) return UINT64_MAX;
    if ((uintptr_t)uaddr > sizeof(struct timespec)) {
        const struct _umtx_time *t = uaddr2;
        uint64_t at = (uint64_t)t->_timeout.tv_sec * 1000000000ull + (uint64_t)t->_timeout.tv_nsec;
        if (!(t->_flags & UMTX_ABSTIME)) return at;
        uint64_t now = now_ns((clockid_t)t->_clockid);
        return at > now ? at - now : 0;
    }
    const struct timespec *ts = uaddr2;
    return (uint64_t)ts->tv_sec * 1000000000ull + (uint64_t)ts->tv_nsec;
}

int __wrap__umtx_op(void *obj, int op, u_long val, void *uaddr, void *uaddr2) {
    if (op == UMTX_OP_WAKE || op == UMTX_OP_WAKE_PRIVATE) {
        pthread_once(&upark_once, upark_init);
        int b = upark_of(obj);
        pthread_mutex_lock(&upark[b].m);
        pthread_cond_broadcast(&upark[b].c);
        pthread_mutex_unlock(&upark[b].m);
        return 0;
    }
    if (op != UMTX_OP_WAIT_UINT && op != UMTX_OP_WAIT_UINT_PRIVATE) return __real__umtx_op(obj, op, val, uaddr, uaddr2);
    uint64_t limit = wait_limit(uaddr, uaddr2);
    if (!limit) {
        errno = ETIMEDOUT;
        return -1;
    }
    pthread_once(&upark_once, upark_init);
    int b = upark_of(obj), timed_out = 0;
    pthread_mutex_lock(&upark[b].m);
    if (__atomic_load_n((volatile uint32_t *)obj, __ATOMIC_ACQUIRE) == (uint32_t)val) {
        uint64_t sleep = limit < UPARK_MAX_NS ? limit : UPARK_MAX_NS;
        uint64_t at = now_ns(CLOCK_REALTIME) + sleep;
        struct timespec ts = {(time_t)(at / 1000000000ull), (long)(at % 1000000000ull)};
        timed_out = pthread_cond_timedwait(&upark[b].c, &upark[b].m, &ts) == ETIMEDOUT && sleep == limit;
    }
    pthread_mutex_unlock(&upark[b].m);
    if (timed_out) {
        errno = ETIMEDOUT;
        return -1;
    }
    return 0;
}
