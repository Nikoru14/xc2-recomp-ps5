# PS5 port: notes and open items

Work in progress on a native PS5 (jailbroken, homebrew title) build of XC2 Recomp. No PS5 build that contains game
code is ever published: the public part is a kit (the runtime compiled for PS5, the PS5 platform layer, link and
package scripts), and each player builds the title from their own game files.

**State (8/12/2026, firmware 13.59, build `XC2PS5-test-hotlevels`):** the game boots, loads a save and plays. In the
world it runs at 48-56 fps (1 % low about 35) with the frame limit at 60, Torigoth's Rumbletum Canteen included; no
freezes, no texture pop-in. Cutscenes run at 30 fps as on PC. The GPU is busy about 7 ms a frame: what is left is CPU
work on three threads (see "Performance on the console").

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
- XC2 keeps its mirror mode on the PS5 (`mem: mode mirror`, chosen by `vk_memory.c` for 12 GB of UMA memory): the replay
  runs on its own thread a frame behind, which needs submit-time copies, which need the write watch. `memory = import`
  was measured in Torigoth: 32-41 fps against 48-57 in mirror mode, because the replay then runs on the game's render
  thread (`XC2_REPLAY_ASYNC` auto). The watch's cost is cut instead (below).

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

### Building and installing (the player's PC, WSL2)

```sh
git -C ~/xc2-recomp-ps5 pull
bash ~/xc2-recomp-ps5/ps5/kit/build_title_wsl.sh "/mnt/c/<XC2 Recomp install>" XC2PS5-<label>
```

The script sets up the toolchain in `~/xc2-ps5` on its first run, rebuilds the PS5 libraries when `build_deps.sh`,
`ps5/sdl`, `ps5/platform` or `ps5/patches` change, and writes `<install>/ps5/`: the title folder `PPSA94038` (its
`eboot.bin` goes to `/data/homebrew/PPSA94038/`) and the files for `/data/XC2/`. The symbols of each build are kept as
`~/xc2-ps5/symbols/<label>.elf`, for reading crash reports and stack samples. Saves: the console's account has its own
folder under `/data/XC2/profile/save/`; copy a PC save's files there to continue it.

### Shaders

Start `ps5/kit/xlate_server.ps1` on the PC (PowerShell, `-Translator <path to xc2_xlate.exe>`); it prints the `xlate`
and `xlate_id` lines for `/data/XC2/xc2.ini`. The first start with the seed files in `/data/XC2/` prepares every
shader (see "Shaders" above); later starts translate only what play meets that the cache lacks, through the same
server. Without the server running, a new shader's draw is skipped: the connection gives up after 2 s and is not
tried again for 20 s (`ps5.c` `connect_within`).

### xc2.ini on the console

The keys used so far, besides `xlate` and `xlate_id`: `xlate_procs = 6` (translations in parallel), `vram_headroom = 0`
(the 8 GiB device-local heap is the console's own memory: without it, the mirror of the largest pool fell back to host
memory), and the frame limit at 60 (the display is 60 Hz) from the menu. For measuring only: `trace = sched` (light)
and `trace = perf` (heavy: GPU timestamps on every pass, the game slows to a crawl).

### The settings menu

Touchpad click and Options together (the Switch's Minus and Plus, which open it on PC too). The D-pad or the left
stick moves, Cross selects, Circle goes back, L1 and R1 switch tabs.

## Performance on the console

How the freezes and the low frame rate were found and fixed, in order. Every step was measured on the console with
the tools in "Diagnostics" below.

1. **Lost wakes.** `_umtx_op` private word waits on firmware 13.59 sometimes missed their wake, and a thread slept
   until something else woke it: seconds-long stalls. `ps5.c` `word_wait` parks on 64 hashed pthread mutex and
   condition-variable buckets instead, every sleep is bounded (`word_wait_bounded`, 20 ms, logging "a lost wake,
   recovered"), and RADV's own `_umtx_op` calls are wrapped the same way (`ps5/platform/libc_extras.c`,
   `--wrap=_umtx_op` in `link-title.sh`).
2. **Kernel reads into watched pages.** `read(2)` into a page the write watch armed fails with `EFAULT` instead of
   faulting. `plat_file_pread` registers its buffer as a kernel write in flight (`ps5_mem_write_begin`, taken under
   `vm_lock` so a query cannot arm a page between its check and its protection change) and retries after an `EFAULT`.
   The race ended the game on the title screen with "RomFS read failure" before.
3. **Log writes (the freezes).** Writes to `/data` block for 100 ms and more. Stack samples put the render thread
   (guest `0x1003`) inside `rt_log` for 38 % of a run and the main thread for 8-20 %, some lines logged holding the
   kernel's lock, so one slow write stopped every guest thread: freezes of 10-80 s, 1-5 fps. The log file and stderr
   are now written by a thread of their own (`ps5.c` `ps5_log_write`, a 4 MiB queue drained before the title closes;
   `ps5_title.c` `stderr_start`, stderr as a stream on a pipe, as a title may not `dup2` onto descriptor 2). RADV's
   winsys prints its submission statistics to stderr every 10 s holding its submit lock, which had made a 130-170 ms
   frame every 10 s. Result: 4 fps to 50 fps.
4. **Write-watch faults.** In a town the render thread spent about 31 % of its time in the protection change of a
   write-watch fault (~36 us each) and 8 % arming pages again. Three changes in `ps5_mem.c`:
   - hot pages: a page that faulted in two arm cycles in a row stays writable and is reported written for 13 queries,
     then 26, 52, 104 and 208 each time it turns hot again straight away (`HOT_*`; mkw-pit-stop's `MKW_PW_HOT`, written
     from its description);
   - fault-ahead: a fault on a page whose predecessor was written since its last arm disarms the next seven armed
     pages in the same protection change (`disarm_ahead`), for ring buffers filled forward;
   - once a minute stderr.log counts faults, pages armed, pages kept as hot, pages disarmed ahead and protection
     changes.

   Faults fell from 700k-1M a minute to 135-245k, the render thread's share in `mprotect` from about 40 % to 12 %,
   and Torigoth went from 25-38 fps to 48-56 fps (1 % low 13-17 to about 35).

What was measured and ruled out on the way: guest memory mapped for the GPU is as fast for the CPU as the title heap
(12.5 GB/s, 130 ns a dependent load, 5.2 ns an uncontended lock, `mem-check.txt`); the CPU runs at its full clock
(1.16 ns a dependent multiply-add) and the compiler's emulated thread-local storage costs 0.6 ns an access; shaders
and pipelines are all prepared; the main thread's 95 % in the game's job wait (`main+0x6df19c`) is the same on PC;
asynchronous preemption must stay on (without it the game stops before its first frame); `free_cores = 1` changes
nothing and got stuck loading a save; `memory = import` is slower (above).

Where the time goes now (Torigoth, 52 fps, about 19 ms a frame): the render thread runs 50-63 % of the time (12 % of
it in protection changes), the replay thread 53 % (two thirds of that in per-draw setup, `prepare_draw_once`; the
overlay's "GPU frame prep" is 16-20 ms), the main thread 67-75 % (mostly the job wait), the GPU about 7 ms. In fights
(Gormott, Uraya; 45-52 fps, 1 % low 31-34) the render thread is the limit: 79-83 % running, 9-12 % in host calls,
7-10 % waiting. Of its time about 60-65 % is the game's own render code, about 11 % protection changes and about 8 %
the submit (`vk_be_submit`, the snapshot of the frame's data).

Tried after that, measured, and not taken:

- Arming runs that go on over pages already armed (`ps5_mem.c` `plat_mem_written`): kept, as it is harmless, but the
  pages per protection change stayed at 2.7-3; what splits the runs is the pages kept writable as hot.
- `frame_bound = 0` (the game may run more than a present ahead of the replay): 46-53 fps against 48-57, and a pool's
  mirror went to host memory twice.
- ThinLTO over the generated code (`build_game.py --ps5-lto`, `XC2_PS5_LTO=1` for `build_title_wsl.sh`): links with
  the SDK's lld and runs, 48-54 fps against 48-55; off by default.
- Splitting the replay over two threads: not started, as the replay thread waits 38 % of the time even in fights. It
  becomes worth it only when a profile shows the replay thread running nearly all the time. Torigoth Market (37-44
  fps, the overlay's "GPU frame prep" 27 ms) did not show it either: the replay thread waited 26-38 % of the time
  there, and the 27 ms includes waiting for the render thread's next submit.

Torigoth Market with `trace = sched` (37-44 fps): the game's threads keep 1.9-2.1 of the 3 virtual cores busy, so they
are not short of cores; the render thread waits for a core 0 % of the time and the main thread 6 %. The render thread
runs 68 %, is in host calls (the submit) 10 % and waits 22 % on one condition variable, for the main thread's next
frame; the main thread runs 59 % and waits 24 % on a condition variable and 11 % on locks its job workers (`0x1021`,
`0x1022`) hold. The replay's frame bound held the game back for 24-104 ms a minute. The frame there is the main and
render threads' own game code taking turns, at 60 fps again as soon as one leaves the market.

Measured on the console's CPU layout (`mem-check.txt`, `ps5_title.c` `layout_check`): a cache line's round trip is
53-56 ns inside one four-core cluster and 477-482 ns between the two clusters, but keeping the game's threads on one
cluster (an A/B run in Torigoth Market) changed the frame time by 0.4 %, and one thread per core (`one_per_core`) by
0.9 %: the kernel's placement is fine. Page size matters: one load per 16 KiB page over 256 MiB costs 31 ns with
guest memory's 64 KiB alignment and 12 ns with 2 MiB alignment, where the kernel uses 2 MiB pages, and a write-watch
protection change inside such a page works. `ps5_mem.c` `back_units` now backs the 2 MiB-aligned middle of each run
with 2 MiB pages (`large_pages = 0` turns it off). In Torigoth Market 3.3 of 3.3 GiB of guest memory got 2 MiB pages and
the game ran 45.9 and 46.7 fps (1 % low 32.8, 34.5) against 44.7 and 45.3 (33.6, 34.2) with `large_pages = 0`: about
1 fps, inside the spread between runs, so the game's code is not held back by page walks the way the check is. Kept,
as it costs nothing. The fault-ahead window that grows with the run took Torigoth
Market's faults from 140-150k to 108-131k a minute and its protection changes from 257-296k to 210-254k.

Tried and dropped: `-mtune=znver2` on every PS5 compile (instruction scheduling for the console's Zen 2 cores). The
code changed, but Torigoth Market ran 42.3 and 43.1 fps (1 % low 32.0, 33.1; 599 and 522 frames over 25 ms) against
45.9 and 46.7 (32.8, 34.5; 313 and 250) without it. Also dropped: a page hot after one fault instead of two and a
fault-ahead window of 63 pages. In an A/B run in Torigoth Market it took faults from 110-130k to 75-93k a minute but
kept 1.0-1.3M pages writable instead of 0.8-1.0M, and the copies cost more than the faults saved: 38.3 fps against
42.5 (+10.9 % frame time, replay +22.8 %). A protection change costs 28.5 us in CPU-only direct memory and in CPU+GPU direct memory alike
(`mem-check.txt`), so the GPU mapping is not what makes it slow.

So a steady 60 would need the game's render code itself to run faster on the console's CPU. Still worth doing: the
pauses when the 8 GiB device-local budget fills (`mem: pool ... gets its mirror in host memory`, twice in an
Argentum run, with 45-75 ms frames after it), and the first-time shader pauses (each new area; reading 10,357 small
shader files takes 8-12 s at start).

### Profile-guided optimization

The game's code compiled with a profile of real play: the compiler lays out hot and cold paths, inlines and promotes
indirect calls by the measured counts. On the PC it gave +6.6 % on the trained play and about 2 % elsewhere
(`tools/build_game.py` `use_pgo`).

1. A profiling build: `XC2_PS5_PGO_GENERATE=1 bash ~/xc2-recomp-ps5/ps5/kit/build_title_wsl.sh <install> <label>`.
   The game's code counts its branches and calls (slower than a normal build); LLVM's profile runtime, which LLVM 22
   ships for Linux only, is fetched at the pinned tag and built for the console (`tools/ps5_build.py`
   `profile_runtime`), and the title writes `/data/XC2/logs/xc2.profraw` once a minute and when it closes
   (`ps5_title.c` `pgo_start`).
2. Play what should run faster (towns, fights, the field) for a while, then copy `xc2.profraw` to the PC.
3. `~/xc2-ps5/toolchain/LLVM-22.1.8-Linux-X64/bin/llvm-profdata merge -o ~/xc2-ps5/xc2.profdata <xc2.profraw>`.
4. `bash ~/xc2-recomp-ps5/ps5/kit/build_title_wsl.sh <install> <label>`: every build uses `~/xc2-ps5/xc2.profdata`
   when it is there (`XC2_PS5_PGO_USE=<file>` names another, `XC2_PS5_PGO_USE=none` builds without). The profile
   counts the generated C, so it stays valid while the lifter's output does not change; functions it does not match
   are compiled as without it.

Measured in Torigoth Market (a profile of about 20 minutes of mixed play): 51.1, 48.9 and 50.9 fps (1 % low 36.4,
36.0, 35.7; 111, 138 and 160 frames over 25 ms a minute) against 45.9 and 46.7 (32.8, 34.5; 313 and 250) without:
about +9 %, and less than half the frames over 25 ms. The lifted code grew from 63.4 to 65.8 MiB (inlining by the
counts).

With ThinLTO on top (`--ps5-lto`, on by default in `build_title_wsl.sh` when a profile is used; `XC2_PS5_LTO=0` turns
it off): 51.3 and 50.5 fps (1 % low 36.7, 37.0; 93 and 98 frames over 25 ms), and 53.5 (40.4; 20) in a quieter
minute, against 48.9-51.1 (35.7-36.4; 111-160) with the profile alone: about 1 fps more and a third fewer slow frames.
ThinLTO without a profile had gained nothing. The lifted code grows to 79.7 MiB.

`ps5/native/ps5-pie.ld` places the profile sections with defined bounds (`__llvm_prf_names` in the read-only
segment, which `ps5-native-tool` requires); the profiling pass makes each object ask for the SDK's
`libclang_rt.profile_nosubmission.a`, so that link passes `--no-dependent-libraries`.

## Diagnostics

All of these are off unless their file or key is there, and write into `/data/XC2/logs/`.

- **Stack samples:** `/data/XC2/stack-sample.txt` holding an interval in ms (e.g. `200`) makes a thread write every
  thread's stack into `logs/stacks.log` at that interval (`ps5_title.c` `sampler_main`, `ps5.c` `ps5_host_stacks`:
  SIGUSR2 and a frame-pointer walk). Guest threads are named `guest <handle>` (the render thread is `guest 1003`).
  `ps5/tools/stack_profile.py stacks.log <symbols.elf> [--thread "guest 1003#0" ...]` summarises them: per thread the
  share of waiting and running and the innermost frames, the game functions met, a timeline, and with `--thread` the
  share of samples each function appears in and the most common whole stacks. Signal frames end the walk: a bare
  `lib 0x80000084c` is `mprotect` called from the fault handler.
- **Scheduler log:** `trace = sched` in `xc2.ini`: every 120 frames, per guest thread, the share of time running,
  waiting for a virtual core, in host calls, sleeping and waiting on each kind of object, and what the render and main
  threads waited on most.
- **Memory and CPU check:** an empty `/data/XC2/mem-check.txt` times, at start, sequential reads, dependent loads and
  an uncontended lock in the title heap, CPU-only direct memory and guest-style direct memory, plus a dependent
  multiply-add chain and a thread-local access (`ps5_title.c` `mem_check`), into stderr.log. It also walks 256 MiB of guest-style
  memory one load per 16 KiB page, mapped with 64 KiB and with 2 MiB alignment (does the kernel give 2 MiB pages, and
  does a write-watch protection change inside one keep working), and times a cache line's round trip between CPUs
  0-1 (one core), 0-2 and 0-6 (one cluster) and 0-8, 0-12 and 2-10 (two clusters) (`layout_check`).
- **A/B runs:** `ab = 20` switches a setting that takes `ab` as its value (e.g. `one_per_core = ab`) on in every
  other block of 20 s, and xc2.log gets a `perf: frame` line every 60 presents for
  `python3 tools/ab_summary.py xc2.log`.
- **Hang reports:** after 30 s without a present the runtime writes one, the host threads' stacks first.
- **Frame times:** `xc2.log` has a `frametime:` line a minute (mean, 1 % low, the five worst frames split into shader
  translation, pipeline build, texture upload, replay and fence or present wait) without any key.

## Title

`PPSA94038` (the `04038` is from XC2's Switch title ID `0100E95004038000`), concept `94038`. The probe title uses
content suffix `XC2RECOMPPS5PRB1` and the name "XC2 PS5 Probe"; the game title will get its own suffix.

## Probe title

`ps5/probe/` builds a title with no game code (`XC2PS5-probe-<n>`): see `ps5/probe/xc2_probe.c` for what it measures
and `ps5/probe/CMakeLists.txt` for the build. It writes `/data/XC2/probe/probe.log` (and `crash.log` if it crashes).

## Plan

1. ~~Probe title `XC2PS5-probe-1`~~ (done, results above).
2. ~~`runtime/platform/ps5.c` and `ps5_mem.c`~~ (done). Guest memory is direct memory backed per 64 KiB unit and
   cleared when backed or decommitted; native protection per 16 KiB page is the most permissive of its four guest
   pages; reservations below `PS5_GUEST_SEARCH_FLOOR` (`0x5000000000`) are refused, so mem_init's search puts the stack
   and heap block and the alias region above RADV's busy range; the write watch is by protection, with hot pages and
   fault-ahead; `plat_intr_*` by SIGUSR1 as on Linux; locks park on pthread condition variables (above); the clock is
   the TSC; no child processes except `tcp://` connections, no restart, library loading or file mapping;
   `plat_fs_link` fails (no `link()` for a title), and fs_host.c copies instead.
3. ~~`tools/build_game.py --target ps5`, third-party libraries for PS5, the kit~~ (done; `ps5/kit/`).
4. ~~First boot, save, play~~ (done).
5. 60 fps in towns (see "Performance on the console").
6. Shaders without a PC: ship the prepared cache as one packed file in the player's title.

## Open items

- [x] Can the title reserve `0x7000000000`+ and the kernel and host-function windows? Yes, before RADV starts.
- [x] Swapchain `supportedUsageFlags` on `VK_KHR_display`: `0x9f`, `TRANSFER_SRC` included.
- [ ] Place the stack and heap block and the alias region away from RADV's 32-bit window (ps5_mem.c; probe-2 checks).
- [ ] Zero guest memory on commit (ps5_mem.c; probe-2 checks).
- [x] Thread stacks: pthread's come from flexible memory, committed whole (26 x 16 MiB filled it, probe-2). Threads
      now get direct-memory stacks that grow on demand (`ps5_stack_alloc`); probe-3 checks.
- [x] The runtime calls Vulkan functions directly: `ps5_vk_dispatch.c`, generated by `tools/ps5_build.py`.
- [ ] The local time zone: the title's `localtime_r` gave UTC (probe-2, `tz west 0`).
- [x] Freezes and stalls (lost wakes, log writes, kernel reads into watched pages): fixed, see "Performance on the
      console".
- [ ] 60 fps in towns: 48-56 now, 45-52 in fights; the render thread (game code) is the limit.
- [ ] Pauses when the device-local budget fills and pools fall back to host memory.
- [ ] Reading 9,531 shader use masks takes 8-12 s on a background thread at start (small files on `/data`); pack them.
- [ ] Rumble: the pad driver opens rumble mode 0; check it is felt.
- [ ] Probe-2 stopped logging after "== the rest" (flexible memory was exhausted by then); probe-3 repeats it.
- [ ] How many page-table units does XC2's guest use at peak?
- [x] Measure asynchronous preemption under load in the real runtime: needed (the game stops before its first frame
      without it), and cheap (about 100 interruptions in 14,000 frames).
