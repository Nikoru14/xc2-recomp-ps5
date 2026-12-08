# PS5 title support files

XC2 Recomp is MIT. The PS5 layer lives here, apart from the runtime, because some of its files come from GPL
projects. A PS5 build links them, which is fine for the title a player builds for themselves; any PS5 kit that is
published must meet the GPL's source terms for these parts. Nothing under `ps5/` is compiled into the Windows or
Linux builds.

## From ps5-native-app-boilerplate, via PS5_Vulkan and ReiPan (GPL-3.0-or-later)

`native/` comes from [ps5-native-app-boilerplate](https://github.com/drakmor/ps5-native-app-boilerplate) at commit
`470695e0c557f99ff2df0e36e4df713c5e636526`, by BlackBearReloaded. `native/app_crt.cpp` is the copy in
[PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan) at commit `7f492b4c6f67a4e8c8c67a4272cfeef22abea9cc`
(`tooling/native/app_crt.cpp`), which also sets the IEEE floating-point state before anything runs. All three files
were taken from [ReiPan-PZ](https://github.com/Nikoru14/ReiPan-PZ)'s `ps5/native/`.

- `native/app_crt.cpp`: title entry point (`_start`). Initializes the runtime, runs static constructors, calls
  `main`, then `catchReturnFromMain`. Unchanged.
- `native/ps5-pie.ld`: linker layout. ReiPan's changes are kept: the `__eh_frame_*` markers the SDK's libunwind needs,
  and `.got` and `.got.plt` opening the RELRO segment, without which the console refuses the title (CE-107750-0).
  Changed here: the read-only data follows the code instead of starting at 128 MB (ReiPan's PS2-specific placement;
  XC2's lifted code is larger than that); `__xc2_image_start`/`__xc2_image_end` mark the image; the runtime's tables
  (`xc2_ovr`, `xc2_obs`, `fnkey`) get output sections of their own inside RELRO with their bounds always defined.
- `native/app-symbols.map`: every symbol local, because the title converter accepts no exports.

## From PS5_Dusklight, via ReiPan (MIT)

From [PS5_Dusklight](https://github.com/griches/PS5_Dusklight) at commit `72d6885cc8b4ff4c5f6be23682ab11578ec926c4`,
by griches and Mihawk, as ReiPan-PZ carries them:

- `platform/shims.c`: answers for libc functions no module a title loads exports. Unchanged.
- `tools/cc-init-array.sh`: compiles with an init array, so static initializers run in source order. Unchanged.
- `tools/link-title.sh`: links the title with PS5_Vulkan's recipe. ReiPan's adaptation, with its comments reworded.
- `sdl/SDL_ps5audio.c`, `sdl/SDL_ps5joystick.c`, `sdl/SDL_ps5video.c` (Zlib): SDL3's audio (AudioOut), controller
  (scePad) and video (VideoOut, Vulkan `VK_KHR_display`) drivers, with ReiPan's additions (touch pad, gyro, the
  Vulkan surface). Unchanged from ReiPan-PZ.
- `patches/sdl.patch` (registers those drivers in SDL 3.4.12) and `patches/sdl-ps5-timer.patch` (SDL's counter on the
  TSC): unchanged from ReiPan-PZ.
- `platform/platform.c`, `platform/platform.h` (MIT, Mihawk): klog, the splash screen, the controllers and sound, which
  the SDL drivers call. With ReiPan-PZ's changes (its log hand-off, touch pad and gyro readings, its own title exit).

The ReiPan-PZ changes to these files are the same author's (Nikoru14) and are used here under the files' own licences.

## XC2 Recomp's own (MIT)

- `platform/libc_extras.c`: `readlink` and `mkstemp`, which RADV calls and no console module exports.
- `include/malloc.h`: `<malloc.h>` for code that includes it (the payload SDK's refuses to be included).
- `kit/build_deps.sh`: builds SDL3 (with the drivers above), Opus, zstd and libvpx for the console.
- `probe/`: the console probe title, with no game code.
- `sce_sys/icon0.png`: our own placeholder icon, made with Pillow (no game art). `sce_sys/param.json.in` follows the
  layout of ReiPan's.

## Used at build time, not in this repository

- [PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan) (GPL-3.0-or-later) at `7f492b4`: the RADV release archive
  built from [PS5_Mesa](https://github.com/mihawk-99/PS5_Mesa) (Mesa, MIT) at `1ba9874`, its link recipe
  (`tools/radv-link.sh`), the AGC import stubs, `ps5-native-tool` and the clean-room `libc.prx`.
- The [PS5_PayloadSDK](https://github.com/mihawk-99/PS5_PayloadSDK) fork that PS5_Vulkan pins, `b83202b`
  (GPL-3.0-or-later), with its platform layer `libps5platform.a`.
- [LLVM](https://github.com/llvm/llvm-project) 22.1.8 (Apache-2.0 with LLVM exceptions).
