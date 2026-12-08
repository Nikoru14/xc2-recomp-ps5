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
  `mprotect` is ~44 us whatever its size (29-33 us in probe-1), so batch runs of pages into one call; a page that faults two arm cycles in
  a row stays writable for a while (`MKW_PW_HOT`). The fault handler must not take locks the faulting code may hold
  (mkw `fault_guard.c`, run 25 hang).

### Threads and preemption

- mkw-pit-stop reports that signals reach a PS5 thread only when it enters the kernel and stubs `plat_intr_*`; eow keeps
  asynchronous preemption off by default and hwai patches 677 spin waits. Probe-1 found the opposite on firmware 13.59
  (below): keep XC2's preemption, and patch spin waits only where a measurement shows the need.
- **CPU affinity:** a title gets CPUs 0-12 (mask `0x1fff`). The console's `pthread_[gs]etaffinity_np` refuse FreeBSD's
  32-byte `cpuset_t` with `ERANGE`; pass a 16-byte set (mkw `ps5_threads.c`). The console scheduler does not preempt
  a running thread for a woken higher-priority one, so never pin all spinning game threads onto every CPU.
- **Thread CPU time:** `pthread_getcpuclockid` returns the caller's clock for every thread, and `ITIMER_PROF` signals
  the process. Read CPU time on the thread itself (mkw `sigsample.c`).
- Thread priorities: title default 700, valid 256-767 (`pthread_setprio`).

### Shaders

First boot (XC2PS5-test-firstboot): the game runs to its title sequence with every draw skipped, because no shader can be
translated on the console and the PC's shader cache does not fit it (the cache key mixes the translator's identity
and the GPU's answers, here `f64=1 sbuf=0 sg=64,32,32 gather=8`). For development the translator runs on the PC:
`ps5/kit/xlate_server.ps1` serves `xc2_xlate.exe --serve` over TCP, and the console's `xc2.ini` names it
(`xlate = tcp://<PC>:41020`, `xlate_id = <identity>`, both printed by the script). `ps5.c` makes a `tcp://` program a
connection (`plat_child_start`). The answers are cached in `/data/XC2/shader-cache` like any translation.

Translating during play stalls a draw for every new shader (about a second each over the network), so the shaders are
prepared before play. `tools/prepare_shaders.py --no-run` writes the seed (the default variant of every shader in the
player's RomFS and ExeFS, plus any rows of the shared list that name XC2 shaders); with `seed-answers.bin` and
`seed-programs.bin` in `/data/XC2/`, the title runs main's `--prepare-shaders` mode instead of the game
(`ps5_title.c` `title_main`, through `ps5_main_hook` in `app_crt.cpp`): every variant goes through the PC's translator
server and is stored under the console's own keys, then `seed-answers.bin` becomes `seed-answers.done` and the next
start plays. The PC's `xc2.exe` is not involved, so its version does not matter.

- Same plan as the handoff: translate on the PC with `xlate` against the PS5 device's capabilities, ship the SPIR-V
  inside the player's title (one packed file: thousands of small files load slowly from `/data`), and keep a
  development-only TCP translation server (eow `port_platform_ps5.c`, `plat_child_*` over `tcp://`). The translation
  key must include the PS5 capabilities so a PC cache is not reused by mistake (hwai `compute_ps5_xlate_id`).

### Other

- A title cannot look symbols up at run time (`sceKernelDlsym` answers ESRCH); RADV is linked statically and
  `plat_lib_*` returns a sentinel for the Vulkan loader (eow `port_platform_ps5.c`).
- ShadowMount+ keeps its own copy of `sce_sys` once a title is registered (`/user/app/<title>/sce_sys`).
- Movies: eow decodes VP9 with libavcodec; we keep libvpx (needs a PS5 build, `--disable-asm` first).

## Probe-1 results (console, firmware 13.59, 7/12/2026)

`XC2PS5-probe-1`: 0 failures. What it settled:

- **The fixed guest ranges are free and can be backed.** Before Vulkan starts, the module window, kernel region and
  host-function window reserve at `0x7000000000`-`0x7020100000`, and a 64 KiB direct-memory unit maps at each base.
  RADV's own allocations then went to `0x4000000000` upwards (eight 256 MiB ones at `0x4000000000`-`0x4080000000`),
  nowhere near the guest. `FIRST_BASE` stays.
- **The stack and heap block landed in RADV's 32-bit window.** mem_init's search from 4 GiB found
  `0x240000000`-`0x3c0000000`, inside `0x200000000`-`0x300000000`, which is where the kernel puts a mapping given no
  address (the title's own `mmap` came back at `0x20001c000`) and where RADV keeps its 32-bit addressable buffers.
  The probe's Vulkan tests passed anyway, but they made no shader or descriptor buffer that needs the window, so this
  must be fixed before the game runs: on the PS5 the block must be searched elsewhere. The alias region went to
  `0x1000000000`-`0x2000000000`, the only free 64 GiB below the title heap (malloc returned `0x2000000640`). After
  Vulkan, `0x400000000` and `0x800000000` were taken too. Free and well away from everything: the top of RADV's region,
  `0x5000000000`-`0x7000000000`, which RADV fills from the bottom.
- **Committing again does not zero.** A unit decommitted (re-reserved over and its direct memory released) and
  committed again read its old bytes: the kernel handed back the same physical memory unzeroed. The guest expects
  zeroes, so the PS5 commit must clear what it maps (or decommit must clear before releasing).
- **Direct memory and page tables:** 12,288 MiB direct, 12,270 MiB free at start; 448 MiB flexible configured, 419
  free. 5,376 MiB committed and touched in 18 ms. One CPU page-table unit per 2 MiB mapped (2,688 for 5.25 GiB), 16,384
  in all, 16,360 free at start; RADV took ~80 units for the instance and device, ~170 for a 4K swapchain.
- **Write watch by protection:** an `mprotect` costs 29 us for one 16 KiB page and 33 us for 64 MiB; a write fault
  (fault, mark, `mprotect`, return) costs 36 us. The fault context is exact: `mc_err` bit 1 set for a write, `si_addr`
  the byte written, `si_code` 2. GPU bits survive a CPU-only protection change (`0x31` armed). A `read(2)` into an
  armed page fails with `EFAULT` and takes no fault, so pages must be unprotected before the kernel writes into them.
- **Signals do reach a thread spinning in user code**, in 13 us (rip inside the spin loop), and a handler that rewrites
  `mc_rip`/`mc_rsp` sends the thread there. So `plat_intr_*` and kernel.c's asynchronous preemption can work as on
  Linux, unlike what mkw-pit-stop reported (an older firmware, or its profiler's `ITIMER_PROF` case). Yielding threads
  took 38 us. Keep `XC2_ASYNC_PREEMPT` on and measure.
- **Fibers:** linux.c's stack switch works unchanged, 25 ns a round trip, the fiber's stack aligned.
- **Affinity:** mask `0x1fff`, every CPU 0-12 accepted one at a time with a 16-byte set; the 32-byte `cpuset_t` gives
  `ERANGE`. 16 CPUs reported by `sysconf`. Main thread priority 700. TSC 1.596 GHz.
- **Vulkan:** PlayStation 5 GPU (RADV NAVI21), Vulkan 1.4.354, Mesa 26.2.0, conformance 0.0.0.0 (XC2's device choice
  does not look at it). `vk_require.h`: usable, nothing missing. Every optional extension the runtime uses is there
  except `VK_KHR_cooperative_matrix` and `VK_EXT_shader_float8`. No ASTC (the compute decoder is needed), BC yes.
  `minImportedHostPointerAlignment` 16 KiB; importing 16 MiB of guest memory (memory type 5) and filling it on the GPU
  gave the right bytes at the guest address on the CPU.
- **Display:** modes 3840x2160, 2560x1440 and 1920x1080 at 59.94 Hz; FIFO only; formats 44 and 50 (B8G8R8A8 UNORM and
  SRGB); 2-5 images; usage flags `0x9f`, including `TRANSFER_SRC`, so `runtime/gfx_present.c`'s swapchain usage works
  as it is. 303 frames presented in 5 s at 4K, worst 16.8 ms.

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

Cloud sessions on the personal environment "xc2-recomp-ps5" get all of it in `/opt/ps5-toolchain` from the
environment's setup script (about 8 minutes, 14 GB, once per fresh container). Building the probe there:

```sh
export LLVM_CONFIG=/opt/ps5-toolchain/LLVM-22.1.8-Linux-X64/bin/llvm-config
cmake -S ps5/probe -B build/ps5-probe -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=/opt/ps5-toolchain/PS5_Vulkan/.deps/native/ps5-payload-sdk/toolchain/prospero.cmake \
      -DXC2_PS5_VULKAN_DIR=/opt/ps5-toolchain/PS5_Vulkan -DXC2_PS5_BUILD_LABEL=XC2PS5-probe-<n>
cmake --build build/ps5-probe
```

## Building the title

`tools/build_game.py --target ps5` builds a PS5 title instead of `xc2` (Linux or WSL2 only; the PS5 specifics are in
`tools/ps5_build.py`):

```sh
export LLVM_CONFIG=/opt/ps5-toolchain/LLVM-22.1.8-Linux-X64/bin/llvm-config
bash ps5/kit/build_deps.sh /opt/ps5-toolchain/PS5_Vulkan build/ps5-deps     # once: SDL3, Opus, zstd, libvpx
python tools/build_game.py --target ps5 --ps5-deps build/ps5-deps --ps5-label XC2PS5-test-<thing>
```

It writes `build/v301-ps5/`: `eboot.elf` (the linked title with symbols; keep it to read crash reports),
`title/PPSA94038/` for `/data/homebrew/`, and `title/XC2/`, whose contents go into `/data/XC2/` beside `exefs/`,
`romfs/` and the shader cache. Both hold the game: they never leave the player's machine and console.
`--make-runtime-lib --target ps5` builds `libxc2rt-ps5.a`, the game-free runtime of the public kit.

What differs from the Linux build:

- The compiler is the payload SDK's clang (clang++ for C++) behind `ps5/tools/cc-init-array.sh`; `-fno-omit-frame-pointer`
  everywhere; no ThinLTO and no PGO yet (the SDK's linker with LTO is untried).
- The runtime takes `platform/ps5*.c` in place of `linux.c`, the SDL files as on Linux, and the title's own sources
  (`ps5/native/app_crt.cpp`, `ps5/platform/*.c`) and a generated Vulkan dispatch (`ps5_vk_dispatch.c`: RADV is linked
  in and exports only `vk_icd*`; each `vk*` the runtime calls jumps through a table filled at `vkCreateInstance`).
- RADV is linked as one object whose only global names are `vk_icd*` (`ps5_build.Ps5.radv_isolated`): linked whole,
  Mesa's own names met the runtime's (`vk_sync_finish`).
- The default game paths baked into `modules.c` are `/data/XC2/exefs`, `romfs` and `profile`. `plat_exe_path`
  reports `/data/XC2/eboot.bin`, so everything the runtime keeps beside its executable (`xc2.ini`, `logs/`,
  `shader-cache/`, `romfs-index.bin`, `romfs-patches/`, `prompts/`) is in the data folder (`/app0` is read-only).
- No shader translator in the title: the runtime reads the cache the PC prepared.

`tools/ps5_fake_lift.py` writes a lift with no game in it (one empty function), so the whole runtime can be built into
a title and started on the console without game files (`XC2PS5-probe-4`).

## Playing on the console

- The settings menu opens with the touchpad click and Options together (the Switch's Minus and Plus, which open it
  on PC too); the D-pad or the left stick moves, Cross selects, Circle goes back, L1 and R1 switch tabs.
- Writes to `/data` can block for 100 ms and more. The log (`logs/xc2.log`) and stderr (`logs/stderr.log`, through a
  pipe) are written by a thread of their own (`platform/ps5.c` `ps5_log_write`, `platform/ps5_title.c`
  `stderr_start`); before that, the render thread spent a third of its time in log writes, and RADV's statistics line,
  printed to stderr every 10 s under its submit lock, made a 130-170 ms frame each time.

## Title

`PPSA94038` (the `04038` is from XC2's Switch title ID `0100E95004038000`), concept `94038`. The probe title uses
content suffix `XC2RECOMPPS5PRB1` and the name "XC2 PS5 Probe"; the game title will get its own suffix.

## Probe title

`ps5/probe/` builds a title with no game code (`XC2PS5-probe-<n>`): see `ps5/probe/xc2_probe.c` for what it measures
and `ps5/probe/CMakeLists.txt` for the build. It writes `/data/XC2/probe/probe.log` (and `crash.log` if it crashes).

## Plan

1. ~~Probe title `XC2PS5-probe-1`~~ (done, results above).
2. `runtime/platform/ps5.c` and `ps5_mem.c` (written; `ps5.h` is what the title glue calls). Guest memory is direct
   memory backed per 64 KiB unit and cleared when backed or decommitted; native protection per 16 KiB page is the most
   permissive of its four guest pages; reservations below `PS5_GUEST_SEARCH_FLOOR` (`0x5000000000`) are refused, so
   mem_init's search puts the stack and heap block and the alias region above RADV's busy range; the write watch is by
   protection (untracked pages count as written until a reset arms them; `plat_file_pread` disarms its buffer first);
   `plat_intr_*` by SIGUSR1 as on Linux; locks on `_umtx_op`; the clock is the TSC; no child processes, restart,
   library loading or file mapping; `plat_fs_link` fails (no `link()` for a title), and fs_host.c copies instead.
   `XC2PS5-probe-2` (`-DXC2_PS5_PROBE=platform`) runs them on the console.
3. `tools/build_game.py --target ps5`, third-party libraries for PS5, the kit.
4. First boot.

## Open items

- [x] Can the title reserve `0x7000000000`+ and the kernel and host-function windows? Yes, before RADV starts.
- [x] Swapchain `supportedUsageFlags` on `VK_KHR_display`: `0x9f`, `TRANSFER_SRC` included.
- [ ] Place the stack and heap block and the alias region away from RADV's 32-bit window (ps5_mem.c; probe-2 checks).
- [ ] Zero guest memory on commit (ps5_mem.c; probe-2 checks).
- [x] Thread stacks: pthread's come from flexible memory, committed whole (26 x 16 MiB filled it, probe-2). Threads
      now get direct-memory stacks that grow on demand (`ps5_stack_alloc`); probe-3 checks.
- [x] The runtime calls Vulkan functions directly: `ps5_vk_dispatch.c`, generated by `tools/ps5_build.py`.
- [ ] The local time zone: the title's `localtime_r` gave UTC (probe-2, `tz west 0`).
- [ ] Probe-2 stopped logging after "== the rest" (flexible memory was exhausted by then); probe-3 repeats it.
- [ ] How many page-table units does XC2's guest use at peak?
- [ ] Measure asynchronous preemption under load in the real runtime.
