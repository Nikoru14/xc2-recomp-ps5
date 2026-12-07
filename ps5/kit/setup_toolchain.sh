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
# mesa_clc wants SPIRV-Tools by its pkg-config name. Ubuntu 24.04's spirv-tools has SPIRV-Tools.pc; 26.04's does not
# (no -dev package either): a .pc of our own, in the toolchain folder, names the library and headers it installs
mkdir -p "$T/pkgconfig"
export PKG_CONFIG_PATH=$T/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}
if ! pkg-config --exists SPIRV-Tools; then
    libdir=/usr/lib/x86_64-linux-gnu
    if pkg-config --exists SPIRV-Tools-shared; then
        printf 'Name: SPIRV-Tools\nDescription: SPIRV-Tools (alias)\nVersion: %s\nRequires: SPIRV-Tools-shared\n' \
            "$(pkg-config --modversion SPIRV-Tools-shared)" > "$T/pkgconfig/SPIRV-Tools.pc"
    else
        lib=$(cd "$libdir" && ls libSPIRV-Tools.so libSPIRV-Tools-shared.so libSPIRV-Tools.a libSPIRV-Tools.so.* \
              libSPIRV-Tools-shared.so.* 2>/dev/null | head -1 || true)
        [[ -n $lib && -f /usr/include/spirv-tools/libspirv.h ]] ||
            { echo "setup_toolchain.sh: SPIRV-Tools' library or headers not found (dpkg -L spirv-tools)" >&2; exit 1; }
        case $lib in
        *.so) flag=-l$(basename "$lib" .so | sed 's/^lib//') ;;
        *.a) flag=-lSPIRV-Tools ;;
        *) flag=$libdir/$lib ;;   # only a versioned file: link it by path
        esac
        printf 'Name: SPIRV-Tools\nDescription: SPIRV-Tools (local)\nVersion: %s\nCflags: -I/usr/include\nLibs: -L%s %s\n' \
            "$(dpkg-query -W -f='${Version}' spirv-tools | cut -d- -f1 | sed 's/[^0-9.].*//')" "$libdir" "$flag" \
            > "$T/pkgconfig/SPIRV-Tools.pc"
    fi
    echo "SPIRV-Tools: $(cat "$T/pkgconfig/SPIRV-Tools.pc" | tr '\n' ' ')"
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
(export LLVM_CONFIG=$T/$L/bin/llvm-config PATH=$T/$L/bin:$PATH; bash "$V/tools/build-radv.sh" release)

echo "==> ps5-native-tool and libc.prx"
bash "$V/tools/rebuild-libc.sh"
touch "$T/.done"
echo "PS5 toolchain: $T is ready"
