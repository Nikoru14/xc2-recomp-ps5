# PS5 port: notes and open items

Work in progress on a native PS5 (jailbroken, homebrew title) build of XC2 Recomp. Nothing here is confirmed on a
console yet unless it says so. No PS5 build that contains game code is ever published: the public part is a kit (the
runtime compiled for PS5, the PS5 platform layer, link and package scripts), and each player builds the title from
their own game files.

## Other static recompilations already running on the PS5

Several Switch and Switch 2 recompilations from the same family as this project (TotK Recomp and its descendants:
same lifter design, `runtime/kernel.c` virtual cores, NVN over Vulkan, `platform.h`) run on the PS5 through RADV.
They answer most of the questions this port starts with. Read them before guessing.

| Project | Game | Licence | What it is good for |
|---|---|---|---|
| [exploitizm/mkw-pit-stop](https://github.com/exploitizm/mkw-pit-stop) | Mario Kart World (Switch 2) | **MIT** | The most documented port. Its `runtime/platform/ps5_*.c`, `prot_watch.c`, `fault_guard.c` and `sigsample.c` implement the same `platform.h` family we have, and the code can be copied with its header and a row in `THIRD_PARTY_NOTICES.md`. `docs/ps5/ps5.md` records hundreds of console runs (memory, page tables, write watch costs, threads, profiling). Also an on-console builder (`ps5build/`, clang and lld linked into a title). |
| [Cloudiny/eow-ps5-recomp](https://github.com/Cloudiny/eow-ps5-recomp) | Zelda: Echoes of Wisdom (Switch) | GPL-3.0 (port), MIT runtime vendored from EoWRecomp | Same runtime lineage, **same Ryujinx-based `xlate` shader translator** as ours. Shaders translated on the PC (`scripts/prepare_ps5_shaders.py`), optional TCP translation server for development. `docs/ps5_vk_caps.json` is a capability dump of PS5 RADV. Read only. |
| [Cloudiny/hwai-ps5-recomp](https://github.com/Cloudiny/hwai-ps5-recomp) | Hyrule Warriors: Age of Imprisonment (Switch 2) | GPL-3.0 | Same template as eow; 677 spin-wait patches; offline shader pack; per-user saves. Read only. |
| [frankchess/portworld-ps5](https://github.com/frankchess/portworld-ps5) | Mario Kart World (Switch 2) | GPL-3.0 | Second MKW port; split `runtime/platform` (`ps5_mem.c`, `ps5_fs.c`) and Vulkan memory files (`vk_mem_dirty.c`, `vk_mem_shadow.c`). Read only. |
| [CrownWiZ/TTT2-Recomp-PS5](https://github.com/CrownWiZ/TTT2-Recomp-PS5), [holdmysocks/mcla-recomp](https://github.com/holdmysocks/mcla-recomp) | Xbox 360 games | none / GPL-3.0 | Different lineage (360 recompilers). Read only. |
| [Marice/wave-race-64-ps5](https://github.com/Marice/wave-race-64-ps5) | Wave Race 64 (N64Recomp + RT64) | GPL-3.0 | RT64 on RADV. Read only. |
| [mihawk-99/PS5_Hookshot](https://github.com/mihawk-99/PS5_Hookshot) | (reference title from the PS5_Vulkan author) | GPL | Build and title layout, linked RADV, `VK_KHR_display`, DualSense, audio. Read only. |

Only mkw-pit-stop's code may be copied into the MIT runtime. Everything else is for reading behaviour.

## What the other ports found, and what it means for XC2

### Memory

- **Guest memory must come from direct memory, not anonymous mmap.** A title has ~12 GiB of direct memory and only
  ~700 MiB of flexible memory free (eow's capability dump: `direct_free 12010`, `flexible_free 696` MiB). Every port
  reserves VA with `sceKernelReserveVirtualRange` and backs it with direct memory in 64 KiB units
  (`sceKernelAllocateDirectMemory` + `sceKernelMapDirectMemory`). The C heap is the SDK's title heap, which is also
  direct memory.
- **Native page size is 16 KiB; direct memory is handed out in 64 KiB units.** The guest uses 4 KiB pages. The ports
  keep 4 KiB guest state in a table and apply the most permissive protection per 16 KiB native page
  (mkw `ps5_guest_memory.c`, eow `port_mem_ps5.c`).
- **CPU page-table pool: 16,384 units, one per 2 MiB of mapped VA** (mkw `docs/ps5/ps5.md`, "Page table memory").
  That is 32 GiB of mapped VA for the whole title, RADV included. `amm.pagetableMemorySizeInMib` in `param.json` does
  not raise it. Reserved-but-unmapped VA is free, so back guest memory lazily and give units back.
  A GPU read of reserved, unmapped VA ends the title.
- **The guest address range.** At PS5_Vulkan's pinned Mesa (`1ba9874`), RADV places its device memory in a 256 GiB
  region at `0x4000000000`-`0x8000000000`, handed out in 2 MiB granules from the bottom
  (`src/amd/vulkan/winsys/ps5/radv_ps5_platform.c`), plus a 4 GiB window at `0x200000000` for 32-bit addressable
  buffers. XC2's module, kernel and host-function windows (`0x7000000000`-`0x7020100000`) are inside that region.
  RADV does not reserve the region up front: each allocation is a `sceKernelMapDirectMemory` with the next granule as
  a hint, which the kernel takes only where nothing is mapped. So if the runtime reserves its ranges before Vulkan
  starts (mem_init does), RADV's allocations land below them, and only after ~192 GiB of RADV allocations would one
  reach `0x7000000000`. That explains why portworld-ps5 and hwai-ps5-recomp keep `FIRST_BASE = 0x7000000000`, while
  mkw-pit-stop moved away from it (its `ps5-high144` layout) on Hookshot's report. The probe title checks it.
- **Host-pointer import keeps the guest address.** RADV's `buffer_from_ptr` gives the application's memory GPU access
  at the address the CPU uses (`radv_ps5_bo.c`), 16 KiB aligned, below 2^47. Guest memory must be direct memory for
  that (the probe tests importing a direct-memory guest range).

### Write watch and shadow storage

- **`VK_EXT_external_memory_host` works on PS5 RADV** (eow: `UMA_ZERO_COPY_OK`, minimum alignment 16 KiB, memory
  type 5). eow, hwai and mkw all default to importing guest memory (`SHADOW=0`): the GPU reads guest memory directly,
  nothing is copied before a submit. mkw measured 22 ms to 17.7 ms a frame from that alone. XC2's import path
  (`vk_require.h` `host_import`) should then be the default on PS5, not shadow storage. Our pools must be 16 KiB
  aligned for it.
- **Write watch by protection** where it is still needed: mkw `prot_watch.c` (MIT, copyable). Measured costs: an
  `mprotect` is ~44 us whatever its size, so batch runs of pages into one call; a page that faults two arm cycles in
  a row stays writable for a while (`MKW_PW_HOT`). The fault handler must not take locks the faulting code may hold
  (mkw `fault_guard.c`, run 25 hang).

### Threads and preemption

- **Signals reach a PS5 thread only when it enters the kernel.** `pthread_kill` cannot interrupt a thread spinning in
  lifted code, so `plat_intr_*` (kernel.c's asynchronous preemption) does not work: mkw returns 0 from
  `plat_intr_stop`, eow keeps it off by default. Run with `XC2_ASYNC_PREEMPT=0` on PS5 and rely on spin-wait patches
  (`tools/spin_waits.py`), as hwai does (677 of them). Check which of XC2's spin loops can spin on a virtual core the
  owner needs.
- **CPU affinity:** a title gets CPUs 0-12 (mask `0x1fff`). The console's `pthread_[gs]etaffinity_np` refuse FreeBSD's
  32-byte `cpuset_t` with `ERANGE`; pass a 16-byte set (mkw `ps5_threads.c`). The console scheduler does not preempt
  a running thread for a woken higher-priority one, so never pin all spinning game threads onto every CPU.
- **Thread CPU time:** `pthread_getcpuclockid` returns the caller's clock for every thread, and `ITIMER_PROF` signals
  the process. Read CPU time on the thread itself (mkw `sigsample.c`).
- Thread priorities: title default 700, valid 256-767 (`pthread_setprio`).

### Shaders

- Same plan as the handoff: translate on the PC with `xlate` against the PS5 device's capabilities, ship the SPIR-V
  inside the player's title (one packed file: thousands of small files load slowly from `/data`), and keep a
  development-only TCP translation server (eow `port_platform_ps5.c`, `plat_child_*` over `tcp://`). The translation
  key must include the PS5 capabilities so a PC cache is not reused by mistake (hwai `compute_ps5_xlate_id`).

### Other

- A title cannot look symbols up at run time (`sceKernelDlsym` answers ESRCH); RADV is linked statically and
  `plat_lib_*` returns a sentinel for the Vulkan loader (eow `port_platform_ps5.c`).
- ShadowMount+ keeps its own copy of `sce_sys` once a title is registered (`/user/app/<title>/sce_sys`).
- Movies: eow decodes VP9 with libavcodec; we keep libvpx (needs a PS5 build, `--disable-asm` first).

## Toolchain (built in the cloud session)

PS5_Vulkan `7f492b4`, PS5_Mesa `1ba9874`, PS5_PayloadSDK `b83202b`, LLVM 22.1.8 (release tarball). PS5_Dusklight is
no longer public; nothing in the build needs it. Two things differ from PS5_Vulkan's own instructions:

- RADV's host-side `mesa_clc` tool needs a shared LLVM with libclang, libclc and the SPIR-V translator, which the
  LLVM 22 tarball does not have. Configure `.deps/work/radv-clc-build` once with Ubuntu's LLVM 18
  (`llvm-18-dev libclang-18-dev libclang-cpp18-dev libclc-18-dev libllvmspirvlib-18-dev llvm-spirv-18`,
  `LLVM_CONFIG=/usr/bin/llvm-config-18`), then run `tools/build-radv.sh release` with LLVM 22 first on PATH. The
  console-side RADV is still built with the SDK's LLVM 22 clang.
- Hosts a sandbox may block: `zlib.net` (zlib 1.3.2 for the SDK is also on github.com/madler/zlib releases, same
  hash) and `wrapdb.mesonbuild.com` (Mesa's zlib wrap patch is also on the mesonbuild/wrapdb GitHub releases; put it
  in `.deps/work/radv-src/subprojects/packagecache/`).

`tools/rebuild-libc.sh` reproduces `libc.prx` with the release hash.

## Title

`PPSA94038` (the `04038` is from XC2's Switch title ID `0100E95004038000`), concept `94038`. The probe title uses
content suffix `XC2RECOMPPS5PRB1` and the name "XC2 PS5 Probe"; the game title will get its own suffix.

## Probe title

`ps5/probe/` builds a title with no game code (`XC2PS5-probe-<n>`): see `ps5/probe/xc2_probe.c` for what it measures
and `ps5/probe/CMakeLists.txt` for the build. It writes `/data/XC2/probe/probe.log` (and `crash.log` if it crashes).

## Plan

1. Probe title with no game code (`XC2PS5-probe-1`): reserve the guest ranges from `recomp/layout.py`,
   `runtime/host.h` and `runtime/memory.c` before and after Vulkan device creation; back and free direct memory and
   report page-table units; time `mprotect` and the fault path; check `pthread_kill` delivery into a spinning thread;
   log the device's features against `runtime/vk_require.h`, the swapchain usage flags and external-memory-host
   import of a guest range.
2. `runtime/platform/ps5.c` (and `ps5_mem.c`), starting from `linux.c` plus mkw-pit-stop's PS5 files where they fit.
3. `tools/build_game.py --target ps5`, third-party libraries for PS5, the kit.
4. First boot.

## Open items

- [ ] Can the title reserve `0x7000000000`+ and the kernel and host-function windows? Before or after RADV?
- [ ] How many page-table units does XC2's guest use at peak?
- [ ] Swapchain `supportedUsageFlags` on `VK_KHR_display` (XC2 asks for `TRANSFER_SRC`).
- [ ] Which XC2 spin loops need patches once asynchronous preemption is off?
