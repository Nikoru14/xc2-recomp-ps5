#!/usr/bin/env bash
# XC2 Recomp for the PlayStation 5 - the third-party libraries the runtime links, built for the console.
#
#   ps5/kit/build_deps.sh PS5_VULKAN_DIR OUT_DIR
#
# Builds static SDL3 (with the console's video, audio and pad drivers from ps5/sdl), Opus, zstd and libvpx (VP9
# decoding, no assembly) with PS5_Vulkan's payload SDK, and installs their headers and archives into OUT_DIR/include
# and OUT_DIR/lib. tools/build_game.py --target ps5 --ps5-deps OUT_DIR uses them. Nothing here is game-derived: the
# result can go into the public PS5 kit. LLVM_CONFIG must name LLVM 22's llvm-config (the SDK's compiler).
#
# SPDX-License-Identifier: MIT
set -euo pipefail

vulkan=$(cd -- "${1:?PS5_Vulkan directory}" && pwd)
out=$(mkdir -p -- "${2:?output directory}" && cd -- "$2" && pwd)
ps5=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
sdk=$vulkan/.deps/native/ps5-payload-sdk
toolchain=$sdk/toolchain/prospero.cmake
[[ -f $toolchain ]] || { echo "build_deps.sh: no payload SDK in $vulkan (run its setup first)" >&2; exit 2; }
[[ -n ${LLVM_CONFIG:-} ]] || { echo "build_deps.sh: export LLVM_CONFIG=<LLVM 22>/bin/llvm-config first" >&2; exit 2; }
work=$out/src
mkdir -p "$work" "$out/include" "$out/lib"
jobs=$(nproc)

# Pinned sources
SDL_TAG=release-3.4.12
OPUS_TAG=v1.5.2
ZSTD_TAG=v1.5.7
VPX_TAG=v1.15.2

fetch() {   # fetch NAME URL TAG
    [[ -d $work/$1/.git ]] && return
    git clone -q --depth 1 --branch "$3" "$2" "$work/$1"
}

cmake_ps5() {   # cmake_ps5 SOURCE BUILD ARGS...
    local src=$1 build=$2
    shift 2
    cmake -S "$src" -B "$build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$toolchain" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$out" -DCMAKE_C_FLAGS="-fno-omit-frame-pointer" \
        -DCMAKE_C_COMPILER_LAUNCHER="sh;$ps5/tools/cc-init-array.sh" -DBUILD_SHARED_LIBS=OFF "$@" > "$build.log" 2>&1 ||
        { tail -30 "$build.log" >&2; exit 1; }
    cmake --build "$build" -j "$jobs" >> "$build.log" 2>&1 || { grep -E 'error|FAILED' "$build.log" | head -30 >&2; exit 1; }
    cmake --install "$build" >> "$build.log" 2>&1
}

# ---- SDL3: the console's drivers (ps5/sdl) registered by ps5/patches/sdl.patch; the TSC as its counter
# (sdl-ps5-timer.patch). Everything a console lacks is off; virtual joysticks stay on (runtime/input_sdl.c).
fetch SDL https://github.com/libsdl-org/SDL.git "$SDL_TAG"
for p in "$ps5/patches/sdl.patch" "$ps5/patches/sdl-ps5-timer.patch"; do
    git -C "$work/SDL" apply --reverse --check "$p" 2>/dev/null || git -C "$work/SDL" apply --whitespace=nowarn "$p"
done
off=(SDL_SHARED SDL_TESTS SDL_TEST_LIBRARY SDL_EXAMPLES SDL_X11 SDL_WAYLAND SDL_KMSDRM SDL_RPI SDL_VIVANTE
    SDL_OFFSCREEN_EGL SDL_OPENGL SDL_OPENGLES SDL_ALSA SDL_JACK SDL_PIPEWIRE SDL_PULSEAUDIO SDL_SNDIO SDL_OSS
    SDL_DISKAUDIO SDL_DBUS SDL_IBUS SDL_LIBUDEV SDL_HIDAPI SDL_HIDAPI_LIBUSB SDL_LIBURING SDL_CAMERA SDL_OFFSCREEN
    SDL_DUMMYVIDEO SDL_DUMMYAUDIO SDL_GPU SDL_RENDER SDL_RENDER_GPU)
on=(SDL_STATIC SDL_VULKAN SDL_UNIX_CONSOLE_BUILD SDL_VIRTUAL_JOYSTICK SDL_INSTALL)
flags=()
for o in "${off[@]}"; do flags+=("-D$o=OFF"); done
for o in "${on[@]}"; do flags+=("-D$o=ON"); done
cmake_ps5 "$work/SDL" "$work/SDL-build" "${flags[@]}" \
    -DSDL_PS5_PORT_DIR="$ps5/sdl" -DSDL_PS5_PLATFORM_DIR="$ps5/platform" \
    -DCMAKE_C_FLAGS="-fno-omit-frame-pointer -I$vulkan/.deps/native/radv-release/include"

# ---- Opus
fetch opus https://github.com/xiph/opus.git "$OPUS_TAG"
cmake_ps5 "$work/opus" "$work/opus-build" -DOPUS_BUILD_PROGRAMS=OFF -DOPUS_BUILD_TESTING=OFF -DOPUS_INSTALL_PKG_CONFIG_MODULE=OFF

# ---- zstd
fetch zstd https://github.com/facebook/zstd.git "$ZSTD_TAG"
# ZSTD_TRACE=0: no weak references to tracing hooks, which a title cannot leave undefined
cmake_ps5 "$work/zstd/build/cmake" "$work/zstd-build" -DZSTD_BUILD_PROGRAMS=OFF -DZSTD_BUILD_SHARED=OFF \
    -DZSTD_BUILD_STATIC=ON -DZSTD_BUILD_TESTS=OFF -DZSTD_MULTITHREAD_SUPPORT=OFF \
    -DCMAKE_C_FLAGS="-fno-omit-frame-pointer -DZSTD_TRACE=0"

# ---- libvpx: VP9 decoding only, plain C (no nasm): generic-gnu with the SDK's compiler
fetch libvpx https://github.com/webmproject/libvpx.git "$VPX_TAG"
mkdir -p "$work/libvpx-build"
(
    cd "$work/libvpx-build"
    export CC="$sdk/bin/prospero-clang" CXX="$sdk/bin/prospero-clang++" AR="$sdk/bin/prospero-ar" \
        LD="$sdk/bin/prospero-clang" STRIP="$sdk/bin/prospero-strip" CFLAGS="-O2 -fno-omit-frame-pointer"
    if [[ ! -f Makefile ]]; then
        "$work/libvpx/configure" --target=generic-gnu --prefix="$out" --disable-shared --enable-static \
            --disable-examples --disable-tools --disable-docs --disable-unit-tests --disable-vp8 \
            --disable-vp9-encoder --enable-vp9-decoder --disable-runtime-cpu-detect --disable-multithread \
            --disable-webm-io --disable-libyuv > ../libvpx-build.log 2>&1 || { tail -30 ../libvpx-build.log >&2; exit 1; }
    fi
    make -j "$jobs" >> ../libvpx-build.log 2>&1 || { grep -E 'error' ../libvpx-build.log | head -30 >&2; exit 1; }
    make install >> ../libvpx-build.log 2>&1
)

cat > "$out/VERSIONS.txt" <<EOF
SDL $SDL_TAG (with ps5/patches/sdl.patch, sdl-ps5-timer.patch and ps5/sdl's drivers)
opus $OPUS_TAG
zstd $ZSTD_TAG
libvpx $VPX_TAG
EOF
ls "$out/lib"
