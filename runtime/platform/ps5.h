// PS5 implementation of platform.h (ps5.c, ps5_mem.c): what the title's own start-up code (the PS5 glue) sets, and
// what it reads back, beyond platform.h.
#pragma once
#include <stddef.h>
#include <stdint.h>

// The folder the title writes to (logs, settings, saves, caches), with a trailing '/': relative paths resolve against
// it (a title has no working directory). Set once before anything else runs; "/data/XC2/" until then.
void ps5_set_data_dir(const char *dir);
const char *ps5_data_dir(void);
// The file stderr is written to (plat_stderr_path reports it); "" when stderr goes nowhere but klog.
void ps5_set_stderr_path(const char *path);
// A system notification on the console (the corner pop-up), as plat_fatal_notice sends one.
void ps5_notify(const char *utf8);

// Guest memory, for the log's memory line: direct memory backing guest pages, units mapped, the CPU page-table units
// left; and the write watch's counters since start (faults taken, protection calls, pages armed).
typedef struct {
    uint64_t backed_bytes, direct_free, page_tables_cpu_free, page_tables_cpu_total;
    uint64_t watch_faults, protect_calls, pages_armed;
} Ps5MemStats;
void ps5_mem_stats(Ps5MemStats *out);

// Where the PS5 keeps the guest's searched blocks (memory.c mem_init's stack and heap block and alias region): below
// this, the kernel places mappings given no address (RADV's 32-bit window at 0x200000000 among them), the title's
// heap grows from 0x2000000000 and RADV hands out device memory from 0x4000000000 upwards. plat_mem_reserve refuses
// watched reservations below it, so mem_init's search lands here. The fixed module, kernel and host-function windows at
// 0x7000000000 are above it.
#define PS5_GUEST_SEARCH_FLOOR 0x5000000000ull
// plat_mem_alloc's own range, above the guest's fixed windows and below 2^39, then the host threads' stacks.
#define PS5_HOST_ARENA_LO 0x7800000000ull
#define PS5_HOST_ARENA_HI 0x7c00000000ull
#define PS5_STACKS_LO 0x7c00000000ull
#define PS5_STACKS_HI 0x8000000000ull

// A host thread's stack (ps5.c gives it to pthread_attr_setstack): size bytes reserved plus a guard unit below, the
// top PS5_STACK_START bytes backed, the rest backed 64 KiB at a time as the stack grows into it (a fault the handler
// answers). pthread's own stacks come from the title's flexible memory, committed whole: 26 threads of 16 MiB used all
// of its 419 MiB (XC2PS5-probe-2). NULL on failure; *total gets the bytes from the returned base to the top.
#define PS5_STACK_START (256u << 10)
void *ps5_stack_alloc(size_t size, size_t *total);
void ps5_stack_free(void *base, size_t total);   // a stack no thread runs on any more
