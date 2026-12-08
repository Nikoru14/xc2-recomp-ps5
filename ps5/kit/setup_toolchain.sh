#!/usr/bin/env bash
# XC2 Recomp for the PlayStation 5 - the PS5 toolchain, built from source into one folder (about 14 GB, 10-20 min).
#
#   ps5/kit/setup_toolchain.sh DIR
#
# LLVM 22 (release tarball), PS5_Vulkan with its payload SDK fork, RADV (release) from PS5_Mesa, ps5-native-tool and
# the clean-room libc.prx, at the pins docs/ps5.md names. Ubuntu 24.04 (WSL2 or a cloud container); asks for sudo to
# install packages when not root. Ends with DIR/.done; run again, it does nothing.
#
# Two things differ from PS5_Vulkan's own instructions (docs/ps5.md, "Toolchain"): the host tool mesa_clc is
# configured with Ubuntu's LLVM 18 (LLVM 22's tarball has no shared LLVM with libclang and libclc), and zlib's
# archives come from GitHub (zlib.net and wrapdb.mesonbuild.com are blocked in some sandboxes; the hashes are checked).
#
# SPDX-License-Identifier: MIT
set -euo pipefail
# Any step that fails says which (set -e alone ends the script without a word)
trap 'echo "setup_toolchain.sh: failed at line $LINENO: $BASH_COMMAND" >&2' ERR
T=$(mkdir -p -- "${1:?toolchain directory}" && cd -- "$1" && pwd)
[[ -f $T/.done ]] && { echo "PS5 toolchain: $T is ready"; exit 0; }
sudo=; [[ $(id -u) -ne 0 ]] && sudo=sudo
L=LLVM-22.1.8-Linux-X64
VULKAN=7f492b4c6f67a4e8c8c67a4272cfeef22abea9cc
MESA=1ba9874f478657ccf6da72ce55f0260164cc0bd0
SDK=b83202be73e930050e00de0f1b4d9ec46c0391bf

echo "==> packages"
$sudo apt-get update -q
$sudo apt-get install -y -q git wget xz-utils unzip zip make cmake ninja-build pkg-config python3 python3-venv flex \
    bison rsync clang lld llvm glslang-tools llvm-18-dev libclang-18-dev libclang-cpp18-dev libclc-18-dev \
    libllvmspirvlib-18-dev llvm-spirv-18 libpolly-18-dev spirv-tools
# mesa_clc wants SPIRV-Tools by its pkg-config name. Ubuntu 24.04's spirv-tools has it; 26.04's installs the tools
# without the library and headers, and has no -dev package. Then SPIRV-Tools is built here, at a pinned release, into
# the toolchain folder (a few minutes, once).
SPIRV_TAG=vulkan-sdk-1.4.309.0
export PKG_CONFIG_PATH=$T/spirv/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}
if ! pkg-config --exists SPIRV-Tools; then
    echo "==> SPIRV-Tools $SPIRV_TAG (the system has no library for it)"
    for repo in SPIRV-Headers SPIRV-Tools; do
        [[ -d $T/src/$repo/.git ]] ||
            git clone -q --depth 1 --branch "$SPIRV_TAG" "https://github.com/KhronosGroup/$repo" "$T/src/$repo"
    done
    cmake -S "$T/src/SPIRV-Tools" -B "$T/src/SPIRV-Tools-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$T/spirv" -DSPIRV-Headers_SOURCE_DIR="$T/src/SPIRV-Headers" -DSPIRV_SKIP_TESTS=ON \
        -DSPIRV_SKIP_EXECUTABLES=ON -DSPIRV_WERROR=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON > "$T/spirv-build.log" 2>&1 &&
        cmake --build "$T/src/SPIRV-Tools-build" >> "$T/spirv-build.log" 2>&1 &&
        cmake --install "$T/src/SPIRV-Tools-build" >> "$T/spirv-build.log" 2>&1 ||
        { tail -30 "$T/spirv-build.log" >&2; echo "setup_toolchain.sh: building SPIRV-Tools failed; log: $T/spirv-build.log" >&2; exit 1; }
    pkg-config --exists SPIRV-Tools || { echo "setup_toolchain.sh: SPIRV-Tools built but not found by pkg-config" >&2; exit 1; }
fi
# Mesa's build wants a newer meson than Ubuntu's, and its Python modules: in a venv of the toolchain's own
python3 -m venv "$T/venv"
"$T/venv/bin/pip" install -q 'meson>=1.4' mako pyyaml packaging ply
export PATH=$T/venv/bin:$PATH

cd "$T"
if [[ ! -x $L/bin/clang ]]; then
    echo "==> LLVM 22"
    wget -q --show-progress "https://github.com/llvm/llvm-project/releases/download/llvmorg-22.1.8/$L.tar.xz"
    tar xf "$L.tar.xz" && rm "$L.tar.xz"
fi
# LLVM 22's release lld was built against libxml2.so.2, which Ubuntu 26.04 replaced with libxml2.so.16: ld.lld does
# not start there. Its binaries look in $ORIGIN/../lib first, so libxml2 2.13 (the last with .so.2), built without
# optional dependencies, goes into LLVM's own lib/ and nowhere else.
if ldd "$L/bin/ld.lld" | grep -q 'libxml2.so.2 => not found'; then
    echo "==> libxml2 2.13 for LLVM 22's linker (the system has no libxml2.so.2)"
    [[ -d $T/src/libxml2/.git ]] ||
        git clone -q --depth 1 --branch v2.13.8 https://github.com/GNOME/libxml2 "$T/src/libxml2"
    cmake -S "$T/src/libxml2" -B "$T/src/libxml2-build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON \
        -DCMAKE_INSTALL_PREFIX="$T/src/libxml2-install" -DLIBXML2_WITH_PYTHON=OFF -DLIBXML2_WITH_ICU=OFF \
        -DLIBXML2_WITH_LZMA=OFF -DLIBXML2_WITH_ZLIB=OFF -DLIBXML2_WITH_TESTS=OFF -DLIBXML2_WITH_PROGRAMS=OFF \
        > "$T/libxml2-build.log" 2>&1 && cmake --build "$T/src/libxml2-build" >> "$T/libxml2-build.log" 2>&1 &&
        cmake --install "$T/src/libxml2-build" >> "$T/libxml2-build.log" 2>&1 ||
        { tail -30 "$T/libxml2-build.log" >&2; echo "setup_toolchain.sh: building libxml2 failed" >&2; exit 1; }
    cp -a "$T/src/libxml2-install/lib/"libxml2.so.2* "$L/lib/"
    "$L/bin/ld.lld" --version
fi
pin() {   # pin REPO COMMIT
    [[ -d $1/.git ]] && git -C "$1" cat-file -e "$2^{commit}" 2>/dev/null && return
    mkdir -p "$1" && git -C "$1" init -q && git -C "$1" fetch -q --depth 1 "https://github.com/mihawk-99/$1" "$2"
    git -C "$1" checkout -q "$2"
}
echo "==> PS5_Vulkan, PS5_Mesa, PS5_PayloadSDK"
pin PS5_Vulkan $VULKAN
pin PS5_Mesa $MESA
pin PS5_PayloadSDK $SDK
V=$T/PS5_Vulkan

echo "==> payload SDK"
mkdir -p "$V/.deps/native/zlib"
[[ -f $V/.deps/native/zlib/zlib-1.3.2.tar.gz ]] ||
    wget -q https://github.com/madler/zlib/releases/download/v1.3.2/zlib-1.3.2.tar.gz -O "$V/.deps/native/zlib/zlib-1.3.2.tar.gz"
bash "$V/tools/setup-native-dependencies.sh"

echo "==> RADV (several minutes)"
S=$V/.deps/work/radv-src
mkdir -p "$S/subprojects/packagecache"
if [[ ! -f $S/.revision ]]; then
    git -C "$T/PS5_Mesa" archive $MESA | tar -x -C "$S"
    echo $MESA > "$S/.revision"
fi
cache=$S/subprojects/packagecache
[[ -f $cache/zlib-1.3.1.tar.gz ]] ||
    wget -q https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz -O "$cache/zlib-1.3.1.tar.gz"
[[ -f $cache/zlib_1.3.1-1_patch.zip ]] ||
    wget -q https://github.com/mesonbuild/wrapdb/releases/download/zlib_1.3.1-1/zlib_1.3.1-1_patch.zip -O "$cache/zlib_1.3.1-1_patch.zip"
clc=$V/.deps/work/radv-clc-build
if [[ ! -f $clc/build.ninja ]]; then
    rm -rf "$clc"   # a setup that failed half way: meson will not set up over it
    LLVM_CONFIG=/usr/bin/llvm-config-18 meson setup "$clc" "$S" -Dbuildtype=release \
        -Dmesa-clc=enabled -Dinstall-mesa-clc=true -Dgallium-drivers= -Dvulkan-drivers= -Dplatforms= -Dglx=disabled \
        -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=enabled \
        -Dshared-llvm=enabled -Dbuild-tests=false -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled \
        -Dxmlconfig=disabled -Dtools= > "$T/clc-setup.log" 2>&1 ||
        { tail -40 "$T/clc-setup.log" >&2; echo "setup_toolchain.sh: configuring mesa_clc failed; log: $T/clc-setup.log" >&2; exit 1; }
fi
# A configuration that failed half way (no build.ninja) is started again from scratch
[[ -d $V/.deps/work/radv-build-ps5-release && ! -f $V/.deps/work/radv-build-ps5-release/build.ninja ]] &&
    rm -rf "$V/.deps/work/radv-build-ps5-release"
(export LLVM_CONFIG=$T/$L/bin/llvm-config PATH=$T/$L/bin:$PATH; bash "$V/tools/build-radv.sh" release)

echo "==> ps5-native-tool and libc.prx"
bash "$V/tools/rebuild-libc.sh"
touch "$T/.done"
echo "PS5 toolchain: $T is ready"
