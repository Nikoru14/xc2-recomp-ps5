#!/usr/bin/env bash
# XC2 Recomp for the PlayStation 5 - build the game as a PS5 title on the player's PC (WSL2, Ubuntu).
#
#   bash ps5/kit/build_title_wsl.sh INSTALL_DIR [LABEL]
#
# INSTALL_DIR is an XC2 Recomp install folder made by XC2-Setup (exefs/, romfs/ with romfs.bin and index.json, and
# xc2-install.json), seen from WSL: C:\Games\XC2 is /mnt/c/Games/XC2. LABEL names the build (default
# XC2PS5-test-<date>); it shows in the start-up notification and the log.
#
# The first run sets up the PS5 toolchain and the libraries in ~/xc2-ps5 (about 15 GB and 20-30 minutes; later runs
# reuse them). Each run then lifts the game's code from INSTALL_DIR/exefs with this checkout's generator, compiles it
# and the runtime for the PS5 and links the title. The result is written to INSTALL_DIR/ps5/: the title folder
# PPSA94038 and the files for the console's /data/XC2/. They hold the game: keep them on your PC and your console.
#
# Run it from a clone of this repository inside WSL (~/, not /mnt/c: the Windows drive is slow from WSL). Nothing is
# sent anywhere; the script reads the keys of nothing (the install folder is already extracted).
#
# SPDX-License-Identifier: MIT
set -euo pipefail
trap 'echo "build_title_wsl.sh: failed at line $LINENO: $BASH_COMMAND" >&2' ERR
install=$(cd -- "${1:?usage: build_title_wsl.sh INSTALL_DIR [LABEL]}" && pwd)
label=${2:-XC2PS5-test-$(date +%Y%m%d-%H%M)}
repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
work=${XC2_PS5_WORK:-$HOME/xc2-ps5}
mkdir -p "$work"

[[ -f $install/exefs/main ]] || { echo "build_title_wsl.sh: $install/exefs/main not found (an XC2-Setup install folder?)" >&2; exit 2; }
[[ -f $install/romfs/index.json ]] || { echo "build_title_wsl.sh: $install/romfs/index.json not found" >&2; exit 2; }
case $repo in /mnt/*) echo "build_title_wsl.sh: clone the repository inside WSL (e.g. ~/xc2-recomp-ps5), not under /mnt" >&2; exit 2 ;; esac

# The release: XC2-Setup records it; the American/European 3.0.1 is v301, the Japanese 3.0.0 v300jp
version=v301
if [[ -f $install/xc2-install.json ]] && grep -q '"region": *"jp"' "$install/xc2-install.json"; then version=v300jp; fi
patches=recomp/patches-v301.txt   # Japan's 3.0.0 shares 3.0.1's table (docs/building.md)

echo "==> 1/5 the PS5 toolchain ($work/toolchain)"
bash "$repo/ps5/kit/setup_toolchain.sh" "$work/toolchain"
export LLVM_CONFIG=$work/toolchain/LLVM-22.1.8-Linux-X64/bin/llvm-config
export PATH=$work/toolchain/venv/bin:$PATH

echo "==> 2/5 SDL3, Opus, zstd and libvpx for the PS5 ($work/deps)"
# Built again (each library only where it changed) when the console's SDL drivers, patches or this build changed
deps_stamp=$(cat "$repo/ps5/kit/build_deps.sh" "$repo"/ps5/sdl/* "$repo"/ps5/platform/* "$repo"/ps5/patches/* | sha256sum | cut -c1-16)
if [[ ! -f $work/deps/lib/libvpx.a || $(cat "$work/deps/.stamp" 2>/dev/null) != "$deps_stamp" ]]; then
    bash "$repo/ps5/kit/build_deps.sh" "$work/toolchain/PS5_Vulkan" "$work/deps"
    echo "$deps_stamp" > "$work/deps/.stamp"
fi

echo "==> 3/5 Python for the lifter"
if [[ ! -x $work/venv/bin/python ]]; then
    python3 -m venv "$work/venv"
    "$work/venv/bin/pip" install -q numpy lz4
fi
py=$work/venv/bin/python

cd "$repo"
echo "==> 4/5 lifting $install/exefs ($version)"
"$py" recomp/gen.py --exefs "$install/exefs" --out "generated/$version" --patches "$patches"

echo "==> 5/5 compiling and linking the PS5 title ($label)"
# A home-screen icon of your own: put a 512x512 PNG named ps5-icon0.png into the install folder,
icon=()
[[ -f $install/ps5-icon0.png ]] && icon=(--ps5-icon "$install/ps5-icon0.png")
# and home-screen art: pic0.dds and pic1.dds in a ps5-art folder of the install folder
[[ -f $install/ps5-art/pic0.dds ]] && icon+=(--ps5-art "$install/ps5-art")
# Profile-guided optimization (docs/ps5.md): XC2_PS5_PGO_GENERATE=1 makes a profiling build that writes
# /data/XC2/logs/xc2.profraw while it is played; XC2_PS5_PGO_USE=<file>.profdata (llvm-profdata merge of that file)
# compiles the game's code with the profile. Without either, $work/xc2.profdata is used when it is there (the profile
# stays valid while the lifter's output does not change); XC2_PS5_PGO_USE=none builds without it.
pgo_use=${XC2_PS5_PGO_USE:-}
if [[ -z $pgo_use && ${XC2_PS5_PGO_GENERATE:-0} != 1 && -f $work/xc2.profdata ]]; then
    pgo_use=$work/xc2.profdata
    echo "    profile-guided optimization with $pgo_use (XC2_PS5_PGO_USE=none builds without it)"
fi
if [[ ${XC2_PS5_PGO_GENERATE:-0} == 1 ]]; then icon+=(--pgo-generate)
elif [[ -n $pgo_use && $pgo_use != none ]]; then icon+=(--pgo-use "$pgo_use"); fi
# ThinLTO over the game's code (build_game.py --ps5-lto): with a profile it is on unless XC2_PS5_LTO=0 (docs/ps5.md:
# with the profile it gained about 1 fps and a third fewer slow frames; alone it gained nothing); XC2_PS5_LTO=1 turns it
# on without one
lto=${XC2_PS5_LTO:-}
if [[ -z $lto && -n $pgo_use && $pgo_use != none && ${XC2_PS5_PGO_GENERATE:-0} != 1 ]]; then lto=1; fi
if [[ $lto == 1 ]]; then icon+=(--ps5-lto); fi
"$py" tools/build_game.py --target ps5 --version "$version" --exefs "$install/exefs" --romfs "$install/romfs" \
    --ps5-vulkan "$work/toolchain/PS5_Vulkan" --ps5-deps "$work/deps" --ps5-label "$label" "${icon[@]}"

out=build/$version-ps5
mkdir -p "$work/symbols"
cp "$out/eboot.elf" "$work/symbols/$label.elf"   # for reading crash reports of this build
dest=$install/ps5
rm -rf "$dest"
mkdir -p "$dest"
cp -r "$out/title/PPSA94038" "$dest/"
cp -r "$out/title/XC2" "$dest/XC2"
cat > "$dest/README.txt" <<EOF
XC2 Recomp for the PlayStation 5, build $label

These folders hold the game built from your own files: keep them on your PC and your console.

1. Copy PPSA94038 to /data/homebrew/ on the console (replace the folder that is there).
2. Copy the contents of XC2 to /data/XC2/ on the console.
3. Also put these into /data/XC2/ (once; again only after a new game update):
     $install/exefs   ->  /data/XC2/exefs
     $install/romfs   ->  /data/XC2/romfs   (romfs.bin and index.json, about 13 GB)
     $install/aoc     ->  /data/XC2/aoc     (if you have the add-on content)
     $install/prompts ->  /data/XC2/prompts (the button prompts the setup made)
   A profile/ folder with your saves can go to /data/XC2/profile. For the first boots, $install/shader-cache can go
   to /data/XC2/shader-cache: shaders missing from it are skipped on the console (it cannot translate them itself).
4. Shaders: on the PC, run (in PowerShell, from this folder's parent):
     powershell -ExecutionPolicy Bypass -File <the repository>/ps5/kit/xlate_server.ps1 -Translator xc2_xlate.exe
   and put the two lines it prints into /data/XC2/xc2.ini. Keep it running while you play: the console sends it each
   shader it has not seen yet.
5. Start "XC2 Recomp". The log is /data/XC2/logs/xc2.log; send it with /data/XC2/logs/stderr.log.
EOF
echo
echo "Done: $dest (see README.txt there). Symbols: $work/symbols/$label.elf"
