# XC2 Recomp for the PlayStation 5

A native PS5 build of [XC2 Recomp](https://github.com/AksharDP/xc2-recomp), the static recompilation of *Xenoblade
Chronicles 2*, for a jailbroken console. The game's Switch code is recompiled to x86-64 and its NVN graphics run on
the console's GPU through RADV (Mesa's Vulkan driver, linked into the title). This folder and
[docs/ps5.md](../docs/ps5.md) hold everything PS5-specific; the rest of the repository is the PC project it is forked
from.

> [!IMPORTANT]
> **No game files and no game builds are provided, and none ever will be.** You build the title yourself, on your own
> PC, from your own legally dumped copy of *Xenoblade Chronicles 2* (base game, update 3.0.1, optionally the add-on
> content). The result contains the game: it is for your own console. Do not share it.

## Status

Playable. On firmware 13.59 the game boots, loads a save and plays: 48-56 fps in towns with the frame limit at 60
(1 % low about 35), cutscenes at 30 fps as on PC, no freezes. Shaders are translated on your PC (see below). Work in
progress, and tested on one console so far. Details, measurements and open items: [docs/ps5.md](../docs/ps5.md).

## What you need

- A PS5 that runs homebrew titles (tested on firmware 13.59), a way to copy files to `/data` (an FTP server or
  PS5Upload) and a way to register a homebrew title.
- A Windows PC with WSL2 (Ubuntu), about 40 GB free.
- An XC2 Recomp install made by XC2-Setup from your own files (see the [main README](../README.md#installing)): the
  build reads its `exefs/` and `romfs/`, and the shader translator `xc2_xlate.exe` comes from it.
- The PC and the console on the same network, for shader translation.

## Building

In WSL, clone this repository into your Linux home (not under `/mnt/c`) and build:

```sh
git clone https://github.com/Nikoru14/xc2-recomp-ps5 ~/xc2-recomp-ps5
bash ~/xc2-recomp-ps5/ps5/kit/build_title_wsl.sh "/mnt/c/<your XC2 Recomp install>" XC2PS5-<label>
```

The first run sets up the PS5 toolchain in `~/xc2-ps5` (about 15 GB, 20-30 minutes); later runs take a few minutes.
To update, `git -C ~/xc2-recomp-ps5 pull` and run the script again. It writes `<install>/ps5/` with a `README.txt`
listing what goes where, and keeps the build's symbols as `~/xc2-ps5/symbols/<label>.elf` for reading crash reports.

## Installing

1. `<install>/ps5/PPSA94038` to `/data/homebrew/PPSA94038` (each new build: just its `eboot.bin`).
2. `<install>/ps5/XC2/*` to `/data/XC2/`.
3. Once: `<install>/exefs`, `romfs` (about 13 GB), `aoc` (if you have the add-on content) and `prompts` to
   `/data/XC2/`.
4. Saves: the console's user has a folder under `/data/XC2/profile/save/` after the first start; copy a PC save's files
   into it to continue that save.

## Shaders

The console cannot translate Switch shaders itself, so your PC does it over the network:

1. On the PC, in PowerShell:
   ```
   powershell -ExecutionPolicy Bypass -File "\\wsl$\Ubuntu\home\<you>\xc2-recomp-ps5\ps5\kit\xlate_server.ps1" -Translator "<install>\xc2_xlate.exe"
   ```
   It prints an `xlate` and an `xlate_id` line: put both into `/data/XC2/xc2.ini`. Keep the window open while playing.
2. Prepare every shader once, before playing: make the seed files with `tools/prepare_shaders.py ... --no-run` (see
   [docs/ps5.md](../docs/ps5.md#shaders)), copy `seed-answers.bin` and `seed-programs.bin` to `/data/XC2/` and start
   the title: it translates all of them through the server (several minutes), then plays from the next start.

Shaders the game meets later are translated as they come and cached on the console. With the server off, the game
still runs; a draw whose shader is not cached yet is skipped.

## Playing

- Settings menu: touchpad click + Options together. D-pad or left stick to move, Cross to select, Circle to go back,
  L1 and R1 to switch tabs. Set the frame limit to 60 there (the display is 60 Hz).
- Suggested `/data/XC2/xc2.ini` besides the two shader lines:
  ```
  xlate_procs = 6
  vram_headroom = 0
  ```
- Logs are in `/data/XC2/logs/`: send `xc2.log` and `stderr.log` with a report. For measuring performance, see
  "Diagnostics" in [docs/ps5.md](../docs/ps5.md#diagnostics).

## How it differs from the PC build

- `runtime/platform/ps5.c`, `ps5_mem.c` and `ps5_title.c`: the PS5 side of the platform layer (threads, locks, files,
  guest memory as direct memory, the write watch, the title's start-up and logging).
- `ps5/`: the title's entry point and link layout, libc and SDL drivers for the console, the build kit, tools.
  Some of it comes from GPL projects; see [NOTICE.md](NOTICE.md).
- `tools/ps5_build.py` (`build_game.py --target ps5`): the PS5 compile, link and title packaging.

## Thanks

- [AksharDP/xc2-recomp](https://github.com/AksharDP/xc2-recomp), the PC project this is a fork of, and its ancestors
  [XCX Recomp](https://github.com/jmars125/xcx-recomp) and [TotK Recomp](https://github.com/valentderah/totk-pc-recomp).
- [mihawk-99/PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan) and its payload SDK, RADV for the PS5.
- The other recompilations already running on the PS5, whose notes answered many questions here, mkw-pit-stop above
  all: see the table in [docs/ps5.md](../docs/ps5.md#other-static-recompilations-already-running-on-the-ps5).
