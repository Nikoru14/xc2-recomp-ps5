"""Compile the generated C for one game version and link it with the runtime into build/<version>/xc2.exe.

Writes build/<version>/build.ninja and runs MSYS2 UCRT64 Ninja on it. Ninja keeps the build incremental: a chunk is
recompiled only when it, a header it includes or its flags change.

On Linux the same steps make build/<version>/xc2 with the clang, lld and ninja on PATH (or the clang and lld in --toolchain DIR/bin): the
runtime's *_sdl.* and platform/linux.c take the place of its *_win.*, platform/win32.c and xc2.rc, the libraries are
the system's (Vulkan, SDL3, Opus, libvpx, zstd; libstdc++ static), and the executable finds a libSDL3.so.0 beside it
first (rpath $ORIGIN). docs/building.md lists the packages.

    .venv\\Scripts\\python tools\\build_game.py                     # generated/v121 -> build/v121/xc2.exe
    .venv\\Scripts\\python tools\\build_game.py --modules subsdk0   # one module (links if it has no calls into others)
    .venv\\Scripts\\python tools\\build_game.py --jobs 8
    .venv\\Scripts\\python tools\\build_game.py --out build/v121-t2   # a separate build directory
    .venv\\Scripts\\python tools\\build_game.py --toolchain toolchain/llvm-mingw-<version>/llvm-mingw-<version>-ucrt-x86_64 \\
        --out build/v121-llvmmingw                                    # llvm-mingw instead of MSYS2 UCRT64

Every runtime/*.c is compiled. build/<version>/modules.c carries the layout, the linked function tables, the
expected SHA-256 of each ExeFS file (tools/data/expected-<display version>.json) and the default game paths
(--exefs, --romfs, --profile), which xc2.exe uses unless its own command line names others. tools/romfs_index.py
writes build/<version>/romfs-index.bin and romfs_config.h from the RomFS directory's index.json (runtime/romfs.c reads
the index next to xc2.exe).

Private builds reuse the main build's objects. When --out differs from build/<version>, the main build's generated
objects are up to date (checked with a dry run of its build.ninja) and every header they include from runtime/ is
byte-identical in --runtime (the list comes from the main build's Ninja deps log), build_game.py hardlinks those
objects into <out>/obj and compiles only runtime/*.c. A hardlink is a snapshot: clang and Ninja replace an object by
renaming a new file over it, so a later main rebuild leaves the linked copies alone. Otherwise (a header differs, a
main object is missing or stale, another --gen) it compiles everything and prints one line saying why. --full-build
skips the check.

Object manifest. A flipped bit in an object written by an earlier build stays forever, because Ninja rebuilds an object
only when its inputs change, and forks hardlink the object into every private build. So each build dir keeps
obj/objects.sha256 (SHA-256, size and mtime of every object it compiled). After Ninja finishes and before the link,
build_game.py hashes the objects, compares each one whose size and mtime match its manifest entry, and records the
objects Ninja just rebuilt (new mtime). A mismatch deletes the object, Ninja recompiles it, and the build prints the
summary line. A fork checks the hardlinked generated objects against build/<version>/obj/objects.sha256 (read-only; a
bad shared object stops the fork and asks for a main build run, which recompiles it and breaks the shared inode).

Object cache. --object-cache DIR keeps the generated objects in DIR between builds (ObjectCache): before Ninja runs,
each chunk whose contents, compiler, flags and included headers match an entry gets that object and no compile edge;
after the build the new objects are added and entries no longer used are deleted. The installer passes the install
folder's build-cache/objects, so an update with another release, whose temp folder and Ninja state are new, compiles
only what changed.

Compile jobs share a memory budget (MEM_BUDGET, default the smaller of 50 GiB and 80% of RAM) at JOB_MEM per job, so a
big machine does not run out of memory on the largest chunks. Each phase reports its wall time and the peak memory
of its processes (Windows job object accounting: committed private bytes).

--ninja PATH names the Ninja to run; without MSYS2 the bin/ninja.exe of the release folder (tools/make_release.py) is used.
--toolchain DIR builds with an llvm-mingw tree (DIR/bin/clang.exe) instead of MSYS2 UCRT64 clang. Ninja still comes
from MSYS2. The libraries and headers MSYS2 supplies (Vulkan, SDL3, Opus, libvpx, VMA) then come from --deps DIR
(default toolchain/deps-mingw: include/, lib/ with the import libraries and libvpx.a, bin/ with the DLLs), and the C++
runtime is libc++ from llvm-mingw. Such a build never reuses another build's generated objects.

Split build. --make-runtime-lib compiles only runtime/ into <out>/libxc2rt.a (libxc2rt-v2.a with --cpu v2; what CI
prebuilds). --runtime-lib PATH then compiles only the generated C and the install-time files (modules.c and
INSTALL_SIDE, which bake the player's game hashes and version in) and links them with that library. The library holds
no game-derived data.

Processor level. --cpu v3 (default) compiles the generated C and the runtime with -march=x86-64-v3 (AVX2, FMA, BMI2);
--cpu v2 with -march=x86-64-v2 (SSE4.2, POPCNT), for processors without AVX2 (runtime/cpu_level.h). The level is part of
the flags, so the object cache, the LTO cache and the main build's objects of one level never stand in for the other.
A prebuilt --runtime-lib must be of the same level: runtime/cpu_check.c references the runtime's mark of its own
level, so a library of the other level fails the link with an undefined rt_cpu_level_v2 or rt_cpu_level_v3. With
--cpu v2, tools/check_isa.py reads every runtime object before the link or the archive and stops the build on an
instruction above x86-64-v2 (check_runtime_isa). The mods' code (tools/mod_code.py) is compiled for the same level:
build-cache/mod-base/cpu-level.txt records it and the key in the exe (rt_mod_abi, tools/mod_abi.py) holds it, so the
game does not load a mod library of the other level.

Standard library only.
"""
import argparse
import contextlib
import ctypes
import ctypes.wintypes as wt   # the job-object structures below; importing it works on every OS
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import mod_abi
import ps5_build
import romfs_index
from build_shaders import stale as stale_shaders
from check_content import GENERATED_MARKER
import xc2_titles

WIN = os.name == 'nt'
if not WIN:
    import resource
ROOT = Path(__file__).resolve().parent.parent
# In a git worktree (tools/worktree.py) build/ and generated/ are junctions into the main checkout, and resolve() follows
# them. MAIN_ROOT is where they land, so resolved paths still print and compare relative to a root.
MAIN_ROOT = (ROOT / 'build').resolve().parent
UCRT = Path(r'C:\msys64\ucrt64\bin')
EXE = 'xc2.exe' if WIN else 'xc2'


def on_path(name):
    """name on PATH, else a path that does not exist (the tool check below names it)."""
    found = shutil.which(name)
    return Path(found) if found else Path('/usr/bin') / name


CLANG = UCRT / 'clang.exe' if WIN else on_path('clang')
NINJA = UCRT / 'ninja.exe' if WIN else on_path('ninja')
SDL3_DLLS = [UCRT / 'SDL3.dll', UCRT / 'libiconv-2.dll', UCRT / 'libopus-0.dll'] if WIN else []

# Flags for generated code. LAS Recomp's Makefile (GENFLAGS, Windows) used -O1. -O2 runs the XC2 issue 112 save about 5 %
# faster in camera turns and in still play (interleaved pairs, 2026-11-13), and a 40k-line function file peaks at the same
# 206 MiB of compile memory at either level. -march for the FP/SIMD lowering.
GEN_FLAGS = ['-O2', '-fno-strict-aliasing', '-Wno-return-type', '-Wno-unused-label', '-fvisibility=hidden',
             '-march=x86-64-v3', '-DRT_FN_HOOKS=1']   # RT_FN_HOOKS: runtime/cpu.h FN_ENTER
RT_FLAGS = ['-O2', '-g', '-Wall', '-fno-strict-aliasing', '-march=x86-64-v3']
# --cpu: the x86-64 level of the generated C and the runtime (runtime/cpu_level.h)
CPU_LEVELS = {'v3': 3, 'v2': 2}
CPU = 'v3'   # the level of this build (use_cpu)
# The start-up check that the processor has the build's level is compiled for any x86-64 processor: the -march after
# the build's own wins
BASELINE_FILES = {'cpu_check.c': '-march=x86-64'}
if WIN:
    LINK_FLAGS = ['-fuse-ld=lld', '-Wl,--stack,16777216', '"-Wl,--Map=$builddir/xc2.map"']   # the map feeds tools/prof_report.py
    LINK_LIBS = ['-lpsapi', '-lbcrypt', '-lvulkan-1', '-luser32', '-lgdi32', '-ldwmapi', '-lwinmm', '-lSDL3', '-lopus', '-l:libvpx.a', '-l:libzstd.a', '-l:libstdc++.a', '-l:libwinpthread.a']   # Vulkan back end; libvpx static (movies); libzstd static (resolution.c)
    VMA_INCLUDE = UCRT.parent / 'include' / 'vma'   # vk_mem_alloc.h; MSYS2 package vulkan-memory-allocator
else:
    # -no-pie: the lifted modules' function tables (hundreds of thousands of pointers) need no load-time relocation.
    # $ORIGIN: a libSDL3.so.0 next to xc2 comes before the system's (the release's portable folder).
    LINK_FLAGS = ['-fuse-ld=lld', '-no-pie', '-Wl,-z,noexecstack', "'-Wl,-rpath,$$ORIGIN'",
                  '"-Wl,-Map=$builddir/xc2.map"']
    LINK_LIBS = ['-lvulkan', '-lSDL3', '-lopus', '-lvpx', '-lzstd', '-l:libstdc++.a', '-lm', '-lpthread', '-ldl']
    VMA_INCLUDE = Path('/usr/include')   # vk_mem_alloc.h; Arch (AUR) vulkan-memory-allocator, Debian libvulkan-memory-allocator-dev


def use_cpu(level):
    """-march=x86-64-v<level> for the generated C and the runtime, and XC2_CPU_LEVEL for runtime/cpu_level.h. Level 2
    keeps the lifted code free of AVX: its FP fused multiply-adds call runtime/fma.c, whose software implementation
    rounds once and honors the guest's FTZ/DAZ state. The C library's fallback disagrees on some operands."""
    global GEN_FLAGS, RT_FLAGS, CPU
    CPU = level
    march = f'-march=x86-64-v{CPU_LEVELS[level]}'
    GEN_FLAGS = [march if f.startswith('-march=') else f for f in GEN_FLAGS]
    RT_FLAGS = [march if f.startswith('-march=') else f for f in RT_FLAGS] + [f'-DXC2_CPU_LEVEL={CPU_LEVELS[level]}']


def check_runtime_isa(objects):
    """--cpu v2: stop the build when a runtime object holds an instruction above x86-64-v2, or of an extension outside the
    levels (AES, SHA, RDRAND), outside a function with a CPU check of its own (tools/check_isa.py DISPATCHED). -march keeps the compiler's code inside the level, but inline
    assembly and target attributes pass through it: runtime/kernel.c kern_ap_stub saved YMM registers in every build
    until it got its v2 form. The generated objects are LTO bitcode, which only the linked executable shows in machine
    code; tools/check_isa.py reads that one."""
    import check_isa
    names = ['llvm-objdump.exe', 'objdump.exe'] if WIN else ['llvm-objdump', 'objdump']
    dirs = [d for d in (TOOLCHAIN_BIN, UCRT if WIN else None) if d]
    objdump = next((str(d / n) for d in dirs for n in names if (d / n).is_file()), None) or check_isa.find_objdump(None)
    if not objdump:
        sys.exit('build_game: --cpu v2 needs llvm-objdump or objdump to check the runtime objects (tools/check_isa.py)')
    objects = [o for o in objects if o.suffix == '.o']
    with ThreadPoolExecutor(max_workers=os.cpu_count() or 1) as pool:
        results = list(pool.map(lambda o: (o, check_isa.scan(objdump, o, 2)[0]), objects))
    bad = []
    for o, found in results:
        for (fn, _), counts in found.items():
            if not check_isa.dispatched(fn):   # check_isa.scan counts 'above' and 'optional' instructions alone
                bad.append(f'{below_root(o)}: {fn}: {", ".join(sorted({mn for _, mn in counts})[:6])}')
    if bad:
        sys.exit('build_game: instructions above x86-64-v2 in the runtime (tools/check_isa.py):\n  ' + '\n  '.join(bad[:40]))
    print(f'check_isa: {len(objects)} runtime objects hold nothing above x86-64-v2', flush=True)


def use_lto(jobs):
    """ThinLTO over the generated code (--no-lto turns it off). Each lifted function is its own C function, spread over
    hundreds of files, so the compiler could not inline the small ones (SDK lock and unlock, getters, the scene walk's
    helpers) into their callers in other files; at link time it can. The issue 112 route, 20 interleaved pairs, frames
    pooled per arm (2026-11-14): 1% low 37.4 -> 39.5 fps, 0.1% low 28.8 -> 32.1 fps, mean 78.4 -> 79.7 fps; .text 67.6
    -> 78.8 MiB. The runtime is compiled as before. The link runs the code generation of every module, jobs at once
    (137 s and 1.7 GiB on 20 threads); the cache in the build directory keeps the modules whose bitcode and imports are
    unchanged, so relinking after a runtime change costs only the final link."""
    global GEN_FLAGS, LINK_FLAGS
    GEN_FLAGS = GEN_FLAGS + ['-flto=thin']
    LINK_FLAGS = LINK_FLAGS + ['-flto=thin', '-O2', f'-Wl,--thinlto-jobs={jobs}',
                               '"-Wl,--thinlto-cache-dir=$builddir/lto-cache"']


# A profile in this place (ignored by git: a profile is the game's own code paths, counted) is used by every v301 build
# that names no other and passes no --no-pgo, so a player who trained one (--pgo-generate, play, llvm-profdata merge)
# keeps it in each rebuild without the flag. A held-out recording of the user's play (8 rounds, 2026-11-15) ran 0.63 ms
# faster per frame (se 0.25) with a profile of three other recordings.
DEFAULT_PGO = ROOT / 'build' / 'pgo' / 'default.profdata'
PS5_OUT = None   # the PS5 build's output folder, where use_pgo builds the console's profile runtime


def use_pgo(generate, profdata):
    """Profile-guided optimization of the generated code, in two builds. --pgo-generate instruments the generated code
    and links the profile runtime; the game writes LLVM_PROFILE_FILE (default default_%m.profraw in the working
    directory) when it exits (plat_exit). llvm-profdata merge turns the runs' files into one .profdata, and --pgo-use
    builds with it: the compiler lays out hot and cold code, inlines and unrolls by the measured counts. The runtime is
    compiled as before. Profile from 3 replays of a recording on a second save, interleaved runs, frames pooled per arm
    (2026-11-14): on that recording (8 rounds) mean 85.0 -> 90.6 fps, 1% low 35.8 -> 39.1, frames over 10 ms 49.7 -> 37.1 %
    (fewer in 8 of 8); on the issue 112 recording (8 rounds) mean 83.1 -> 84.8 fps, frames over 10 ms 51.5 -> 46.0 % (7 of
    8), 1% low unchanged; on a third recording no profile saw (6 rounds) mean 97.2 -> 99.3 fps, over 10 ms 24.3 -> 22.3 %.
    So most of the gain on the trained play does not carry over: about 2 % elsewhere. A profile of two recordings was no
    better on the third. The profile's hash goes into the flags, so a new profile recompiles the generated code and the
    object cache does not mix objects of two profiles."""
    global GEN_FLAGS, LINK_FLAGS, RT_FLAGS
    if generate and PS5:
        # The console's own build of the runtime, linked by ps5/tools/link-title.sh with the other libraries; the
        # title writes the counters to /data/XC2/logs/xc2.profraw once a minute and when it closes (ps5_title.c)
        # -fno-autolink: on the PS targets each instrumented object also asks the linker for the SDK's own
        # libclang_rt.profile_nosubmission.a, which this toolchain does not have
        PS5.extra_libs = [PS5.profile_runtime(PS5_OUT)]
        GEN_FLAGS = GEN_FLAGS + ['-fprofile-generate', '-fno-autolink']
        RT_FLAGS = RT_FLAGS + ['-DXC2_PGO_GENERATE']
    elif generate:
        lib = pgo_runtime()
        if not lib:
            sys.exit('--pgo-generate: the profile runtime (libclang_rt.profile) of this clang is missing; on MSYS2 '
                     'install mingw-w64-ucrt-x86_64-compiler-rt (docs/building.md)')
        GEN_FLAGS = GEN_FLAGS + ['-fprofile-generate']
        LINK_FLAGS = LINK_FLAGS + ['-fprofile-generate']
        RT_FLAGS = RT_FLAGS + ['-DXC2_PGO_GENERATE']
    else:
        if not profdata.is_file():
            sys.exit(f'--pgo-use: {flag_path(profdata)} not found')
        digest = hashlib.sha256(profdata.read_bytes()).hexdigest()[:16]
        # Functions the training never ran and a profile from older generated C are expected, not worth a warning each
        GEN_FLAGS = GEN_FLAGS + [f'-fprofile-use={cmd_path(profdata)}', f'-DXC2_PGO_PROFILE={digest}',
                                 '-Wno-profile-instr-unprofiled', '-Wno-profile-instr-out-of-date', '-Wno-backend-plugin']


def pgo_runtime():
    """The profile runtime library of CLANG, or None."""
    r = subprocess.run([str(CLANG), '-print-resource-dir'], capture_output=True, text=True)
    lib = Path(r.stdout.strip()) / 'lib'
    return next(iter(sorted(lib.glob('**/libclang_rt.profile*.a'))), None) if r.returncode == 0 and lib.is_dir() else None


# Without a system vk_mem_alloc.h, the header the Windows release pins (tools/make_release.py, VMA 3.4.0) is fetched once
# into toolchain/vma: one MIT header (THIRD_PARTY_NOTICES.md), checked against its hash.
VMA_FETCH = ('https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/v3.4.0/include/vk_mem_alloc.h',
             '8487b7995ad3b263eb73bc5b9a77d71aa69b6bef5d58a715c02d2663afd81f1a')
VMA_LOCAL = ROOT / 'toolchain' / 'vma'


def vma_include():
    """The directory holding vk_mem_alloc.h: the system's, else toolchain/vma, fetched there on first use."""
    if (VMA_INCLUDE / 'vk_mem_alloc.h').is_file():
        return VMA_INCLUDE
    dst = VMA_LOCAL / 'vk_mem_alloc.h'
    if not dst.is_file():
        import urllib.request
        url, sha = VMA_FETCH
        print(f'build_game: no {VMA_INCLUDE / "vk_mem_alloc.h"}; fetching VMA 3.4.0 into {VMA_LOCAL}')
        try:
            data = urllib.request.urlopen(url, timeout=60).read()
        except OSError as e:
            sys.exit(f'build_game: fetching {url} failed ({e}); install VMA or put vk_mem_alloc.h in {VMA_LOCAL}')
        if hashlib.sha256(data).hexdigest() != sha:
            sys.exit(f'build_game: {url} does not match the pinned hash')
        VMA_LOCAL.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
    return VMA_LOCAL


# --toolchain: an llvm-mingw tree. The libraries, headers and DLLs MSYS2 supplies come from the deps directory instead.
LLVM_LINK_LIBS = ['-lpsapi', '-lbcrypt', '-luser32', '-lgdi32', '-ldwmapi', '-lwinmm', '-lvulkan-1', '-lSDL3', '-lopus',
                  '-l:libvpx.a', '-l:libzstd.a', '-l:libc++.a', '-l:libc++abi.a', '-l:libunwind.a', '-l:libwinpthread.a']
DEFAULT_DEPS = ROOT / 'toolchain' / 'deps-mingw'
# Runtime sources compiled per install, not in the library: romfs.c includes romfs_config.h; patches.c, ov_zstd.c and
# ov_inflate.c include the patches.h of the player's game version (its patch page is the page after that version's
# main; the host functions of ov_zstd.c and ov_inflate.c sit on it); cpu_check.c takes the install's processor level
# and checks that the library is of the same one.
INSTALL_SIDE = {'romfs.c', 'patches.c', 'ov_zstd.c', 'ov_inflate.c', 'cpu_check.c'}
LIB_NAME = 'libxc2rt.a'   # --cpu v2: libxc2rt-v2.a (lib_name), so both levels' libraries can sit side by side


def lib_name(level):
    if PS5:
        return 'libxc2rt-ps5.a'
    return LIB_NAME if level == 'v3' else f'libxc2rt-{level}.a'


AR = UCRT / 'llvm-ar.exe' if WIN else on_path('llvm-ar')
WINDRES = UCRT / 'windres.exe'   # runtime/xc2.rc: the manifest of xc2.exe
TOOLCHAIN_BIN = None   # llvm-mingw bin directory, set by main() for --toolchain
DEPS = None            # the deps directory of an llvm-mingw build
PS5 = None             # --target ps5: tools/ps5_build.py's Ps5 (the PS5 toolchain and libraries)


def runtime_archiver():
    """Find the archiver before compiling a runtime library. Its members are native objects, so GNU ar is suitable
    when LLVM ar is absent. An explicit toolchain stays within that toolchain rather than using a host archiver."""
    candidates = [AR]
    if not TOOLCHAIN_BIN:
        candidates.append(UCRT / 'ar.exe' if WIN else on_path('ar'))
    for candidate in candidates:
        if candidate.is_file():
            try:
                subprocess.run([str(candidate), '--version'], check=True, capture_output=True, timeout=5)
            except (OSError, subprocess.SubprocessError):
                continue
            return candidate
    searched = ', '.join(str(p) for p in candidates)
    sys.exit(f'runtime archiver not found or not runnable (checked {searched}): install llvm-ar'
             + (' in the selected toolchain' if TOOLCHAIN_BIN else ' or GNU ar (binutils)')
             + ' before building --make-runtime-lib (docs/building.md)')


# tools/data/expected-<display version>.json for each build version name.
DISPLAY_VERSIONS = {'v0': '1.0.0', 'v112': '1.1.2', 'v121': '1.2.1', 'v143': '1.4.3', 'v301': '3.0.1',
                    'v300jp': '3.0.0'}   # the Japanese release (tools/xc2_titles.py): expected-xc2-jp-3.0.0.json
# rt_game_version is TotK's 121/143 discriminator (host.h RT_V143 switches 1.4.3-only offsets and ABI details on).
# XCX 2.0.0 (upd) and XC2 3.0.1 keep 0: those branches must stay off for a different game.
GAME_VERSIONS = {'v0': 100, 'v112': 112, 'v121': 121, 'v143': 143}
# The game version the menu shows. A named game prints this instead of rt_game_version.
GAME_NAMES = {**DISPLAY_VERSIONS, 'upd': '2.0.0', 'v301': 'Xenoblade Chronicles 2 3.0.1',
              'v300jp': 'Xenoblade Chronicles 2 3.0.0 (Japan)'}

GiB = 1 << 30
# Peak commit of one compile, 1.2.1 at -O1 (2026-10-20): 120-180 MiB per ~3 MiB chunk, 568 MiB for main_table.c
# (295k-entry tables). 768 MiB leaves headroom for the largest file.
JOB_MEM = 768 << 20
MEM_BUDGET = 50 * GiB  # total for all compile jobs


def below_root(p):
    """Resolved p relative to ROOT, else to MAIN_ROOT (the same relative path through the worktree's junctions), else
    absolute."""
    p = Path(p).resolve()
    for root in (ROOT, MAIN_ROOT):
        if p.is_relative_to(root):
            return p.relative_to(root)
    return p


def ninja_path(p):
    """A path for a build line: relative to the repo root where possible, forward slashes, Ninja-escaped."""
    return below_root(p).as_posix().replace('$', '$$').replace(' ', '$ ').replace(':', '$:')


def flag_path(p):
    return below_root(p).as_posix()


def cmd_arg(s):
    """s for a Ninja command line: Ninja-escaped, and quoted when it holds a space (a user or folder name), as clang and
    lld split their Windows command line at unquoted spaces."""
    s = s.replace('$', '$$')
    return f'"{s}"' if ' ' in s else s


def cmd_path(p):
    return cmd_arg(flag_path(p))


def read_layout(gen):
    """[(name, base, size)] from layout.json (same format as recomp/layout.py read(), without its NSO dependency)."""
    data = json.loads((gen / 'layout.json').read_text())
    return [(m['name'], int(m['base'], 16), int(m['size'], 16)) for m in data]


def chunk_files(gen, mod):
    """The C files of one module: the chunks listed in <mod>/manifest.json, then <mod>_table.c."""
    d = gen / mod
    data = json.loads((d / 'manifest.json').read_text())
    entries = data if isinstance(data, list) else data.get('chunks', data.get('files'))
    if entries is None:
        sys.exit(f'{d / "manifest.json"}: no "chunks" or "files" list')
    names = []
    for e in entries:
        name = e if isinstance(e, str) else e.get('file', e.get('path', e.get('name')))
        names.append(Path(name).name)
    table = f'{mod}_table.c'
    if table not in names:
        names.append(table)
    files = [d / n for n in names]
    missing = [str(f) for f in files if not f.is_file()]
    if missing:
        sys.exit(f'{mod}: {len(missing)} files listed in manifest.json are missing, first {missing[0]}')
    return files


def write_if_changed(path, text):
    """Keep the mtime of an unchanged file so Ninja does not rebuild from it."""
    if path.exists() and path.read_text(encoding='utf-8', errors='replace') == text:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding='utf-8', newline='\n')   # Ninja and clang read UTF-8; paths may be non-ASCII


def copy_romfs_patches(version, out):
    """xc2.exe loads romfs-patches beside romfs-index.bin (runtime/romfs.c overlay_init). tools/make_romfs_patches.py
    writes them into build/<version> only, so a build in another directory ran without the 60 fps overlay (the quick
    menus' captured background turned black). Copies them when their manifest differs."""
    src = ROOT / 'build' / version / 'romfs-patches'
    dst = out / 'romfs-patches'
    if src.resolve() == dst.resolve() or not (src / 'manifest.tsv').is_file():
        return
    if (dst / 'manifest.tsv').is_file() and (dst / 'manifest.tsv').read_bytes() == (src / 'manifest.tsv').read_bytes():
        return
    shutil.rmtree(dst, ignore_errors=True)
    shutil.copytree(src, dst)
    print(f'romfs patches: copied from {src}')


def copy_prompts(version, out):
    """xc2.exe serves the button prompt layouts in prompts/ next to it (runtime/prompts.c); tools/xc2_prompts.py writes
    them into build/<version>. Copies them when their manifest differs."""
    src = ROOT / 'build' / version / 'prompts'
    dst = out / 'prompts'
    if src.resolve() == dst.resolve() or not (src / 'manifest.tsv').is_file():
        return
    if (dst / 'manifest.tsv').is_file() and (dst / 'manifest.tsv').read_bytes() == (src / 'manifest.tsv').read_bytes():
        return
    shutil.rmtree(dst, ignore_errors=True)
    shutil.copytree(src, dst)
    print(f'button prompts: copied from {src}')


def c_string(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'


RUNTIME = ROOT / 'runtime'   # --runtime: a copy of runtime/ lets a task build without touching the shared tree


def other_os(name):
    """A runtime file for another OS: Win32 ones (*_win.*, platform/win32.c, xc2.rc) off Windows, the SDL window's
    (*_sdl.*) and platform/linux.c on Windows. The PS5 layer (platform/ps5*.c) is for the PS5 build only, which takes
    the SDL files as Linux does and its own platform layer in place of linux.c."""
    stem = name.rsplit('.', 1)[0]
    if PS5:
        return stem.endswith('_win') or name in ('win32.c', 'linux.c', 'xc2.rc')
    if stem.startswith('ps5'):
        return True
    if WIN:
        return stem.endswith('_sdl') or name == 'linux.c'
    return stem.endswith('_win') or name in ('win32.c', 'xc2.rc')


def runtime_sources(skip=()):
    """Every runtime/*.c, *.cpp, platform/*.c, *.rc, the in-game menu (ui/*.cpp) and Dear ImGui of this OS except the
    names in skip, so a task adds a file without editing this script."""
    pats = ('*.c', '*.cpp', 'platform/*.c', '*.rc', 'ui/*.cpp', 'third_party/imgui/*.cpp',
            'third_party/imgui/backends/*.cpp')
    return sorted(p for pat in pats for p in RUNTIME.glob(pat) if p.name not in skip and not other_os(p.name))


def runtime_object(out, src):
    """obj/runtime/<path below runtime>.o, so platform/win32.c cannot collide with a top-level win32.c."""
    src = Path(src)
    rel = src.relative_to(RUNTIME) if src.is_relative_to(RUNTIME) else Path(src.name)
    return out / 'obj' / 'runtime' / rel.with_suffix('.o')


def mod_base(gen, out):
    """<out>/build-cache/mod-base: what the mods' code needs of this lift and this build (tools/mod_abi.py), the x86-64
    level (use_cpu) among it, so tools/mod_code.py compiles the mods' code for the processors this exe runs on. A lift
    from before patches.txt existed has no mod code: its key is empty."""
    base = out / 'build-cache' / 'mod-base'
    table, folded = gen / 'patches.txt', gen / 'main' / 'folded.txt'
    if not (table.is_file() and folded.is_file()):
        shutil.rmtree(base, ignore_errors=True)
        return ''
    base.mkdir(parents=True, exist_ok=True)
    write_if_changed(base / 'patches.txt', table.read_text())
    write_if_changed(base / 'folded.txt', folded.read_text())
    write_if_changed(base / mod_abi.LEVEL_FILE, f'{CPU_LEVELS[CPU]}\n')
    return mod_abi.mod_abi(RUNTIME, base)


def mod_command(version, out):
    """<out>/build-cache/modcode.txt of a source build: the command the game builds its mods' code with
    (runtime/modcode.c). It takes this checkout's patch table, so an edit of it reaches the game at its next start
    (XC2_MODS_BUILD=always) without a build."""
    table = ROOT / 'recomp' / f'patches-{version}.txt'
    cmd = [sys.executable, ROOT / 'tools' / 'mod_code.py', '--cache', 'build-cache', '--runtime', RUNTIME, '--clang',
           CLANG, *(['--patches', table] if table.is_file() else [])]
    write_if_changed(out / 'build-cache' / 'modcode.txt', '\n'.join(map(str, cmd)) + '\n')


def module_glue(layout, linked, hashes, paths, version, title_id, name=None, abi=''):
    """C for build/<version>/modules.c: the layout table, the linked modules' function tables (dispatch.h), the
    expected ExeFS hashes, the game version, the release's application id, the default game paths (host.h) and the key
    of the mods' code (tools/mod_abi.py)."""
    game_name = name or GAME_NAMES.get(version, '')
    out = [f'// Module glue written by tools/build_game.py; do not edit. {GENERATED_MARKER}',
           '#include "dispatch.h"', '#include "host.h"', '#include "layout.h"', '']
    for name, base, size in layout:
        u = name.upper()
        out.append(f'_Static_assert(MOD_{u}_BASE == {base:#x}ull && MOD_{u}_SIZE == {size:#x}ull, '
                   f'"layout.h and layout.json disagree on {name}");')
    out += ['_Static_assert(MOD_MAIN_BASE == RT_MAIN_BASE && MOD_COUNT <= RT_MODULES_MAX, '
            '"the layout breaks what the runtime library assumes (dispatch.h RT_MAIN_BASE, RT_MODULES_MAX)");']
    out += ['', 'const RtLayoutEntry rt_layout[] = {']
    out += [f'    {{"{n}", MOD_{n.upper()}_BASE, MOD_{n.upper()}_SIZE}},' for n, _, _ in layout]
    out += ['};', f'const int rt_layout_count = {len(layout)};', '']
    for name in linked:
        out += [f'extern const uint64_t {name}_fn_addrs[];', f'extern const GuestFn {name}_fn_ptrs[];',
                f'extern const uint64_t {name}_fn_count;']
    out += ['', 'int rt_linked_modules(RtModule *out, int max) {', '    int n = 0;']
    for name in linked:
        u = name.upper()
        out.append(f'    if (n < max) out[n++] = (RtModule){{"{name}", MOD_{u}_BASE, MOD_{u}_SIZE, {name}_fn_addrs, '
                   f'{name}_fn_ptrs, {name}_fn_count}};')
    out += ['    return n;', '}', '']
    out += ['const RtFileHash rt_exefs_sha256[] = {']
    out += [f'    {{{c_string(f)}, {c_string(h)}}},' for f, h in sorted(hashes.items())]
    out += ['};', f'const int rt_exefs_sha256_count = {len(hashes)};', '']
    for name in ('exefs', 'romfs', 'profile'):
        out.append(f'const char rt_default_{name}[] = {c_string(paths[name].as_posix())};')
    number = GAME_VERSIONS.get(version, 0)   # 1.4.3 -> 143; XCX 2.0.0 and XC2 3.0.1 -> 0
    out += [f'const int rt_game_version = {number};', f'const char rt_port_version[] = {c_string(port_version())};',
            f'const char rt_game_name[] = {c_string(game_name)};',
            f'const uint64_t rt_title_id = {title_id:#018x}ull;', f'const char rt_mod_abi[] = {c_string(abi)};', '']
    return '\n'.join(out)


def port_version():
    """VERSION at the root: the repository's semver, or in a release folder the release string (make_release.py
    version)."""
    path = ROOT / 'VERSION'
    return path.read_text(encoding='utf-8').strip() if path.is_file() else 'unknown'


def ninja_file(gen, out, mods, pool_depth, skip=(), prebuilt=False, runtime_lib=None, make_lib=False,
               glslang=None):
    """build.ninja text, and the object lists per module. With prebuilt True the generated objects already exist in
    out/obj and are link inputs without a compile edge; a set names the objects for which that holds (object cache
    hits). runtime_lib: a prebuilt library replaces the runtime objects
    except INSTALL_SIDE. make_lib: build only that library, from the runtime objects except INSTALL_SIDE."""
    # No generated headers for the library: one of them slipping back into the runtime then fails here, not in CI
    inc = f'-I {cmd_path(RUNTIME)}' + ('' if make_lib else f' -I {cmd_path(gen)}')
    vma = f'{cmd_path(DEPS / "include")} -I {cmd_path(DEPS / "include" / "vma")}' if DEPS else cmd_path(vma_include())
    imgui = cmd_path(RUNTIME / 'third_party' / 'imgui')
    rt_inc = f'{inc} -I {cmd_path(out)} -I {vma} -I {imgui}'   # romfs_config.h, vk_mem_alloc.h (+ deps headers), imgui.h
    ffx, ffx_inc, ffx_sources = None, '', []
    if not runtime_lib:   # AMD's FidelityFX SDK, whose sources compile with the rule cc_ffx; a runtime library has them
        import ffx_sdk   # not in the releases' tools/, which always link one
        ffx = ffx_sdk.ensure(glslang)
        ffx_inc = ' '.join(f'-isystem {cmd_path(ffx / d)}' for d in ffx_sdk.INCLUDES)
        ffx_sources = ffx_sdk.sources(ffx)
    libs = [f'-L {cmd_path(DEPS / "lib")}'] + (LLVM_LINK_LIBS if WIN else LINK_LIBS) if DEPS else LINK_LIBS
    lines = [
        '# Written by tools/build_game.py; do not edit.',
        'ninja_required_version = 1.10',
        f'builddir = {ninja_path(out)}',
        f'cc = {PS5.compiler() if PS5 else cmd_arg(CLANG.as_posix())}',
        f'genflags = {" ".join(GEN_FLAGS)} {inc}',
        f'rtflags = {" ".join(RT_FLAGS)} {rt_inc}',
        f'ldflags = {" ".join(LINK_FLAGS)}',
        f'libs = {" ".join(libs)}',
        '',
        'pool gen',
        f'  depth = {pool_depth}',
        '',
        'rule cc_gen',
        '  command = $cc $genflags -MD -MF $out.d -c $in -o $out',
        '  deps = gcc',
        '  depfile = $out.d',
        '  description = CC $in',
        '',
        'rule cc_rt',
        '  command = $cc $rtflags -MD -MF $out.d -c $in -o $out',
        '  deps = gcc',
        '  depfile = $out.d',
        '  description = CC $in',
        '',
        # AMD's SDK is written for MSVC: ffx_compat.h brings what its headers have on their own; -w as its warnings are
        # not ours to fix
        'rule cc_ffx',
        f'  command = $cc $rtflags {ffx_inc} ' + (f'-I {cmd_path(ffx / "sdk" / "src" / "shared")} ' if ffx else '') +
        '-include ffx_compat.h -w -MD -MF $out.d -c $in -o $out',
        '  deps = gcc',
        '  depfile = $out.d',
        '  description = CC $in',
        '',
        'rule rc',
        f'  command = {cmd_arg(WINDRES.as_posix())} -I {cmd_path(RUNTIME)} -O coff $in -o $out',
        '  description = RC $in',
        '',
        'rule link',
        '  command = $cc $ldflags @$out.rsp $libs -o $out',
        '  rspfile = $out.rsp',
        '  rspfile_content = $in_newline',
        '  description = LINK $out',
        '',
    ]
    objs = {}
    for mod, files in mods.items():
        objs[mod] = []
        for f in files:
            o = out / 'obj' / mod / (f.stem + '.o')
            if prebuilt is not True and o not in (prebuilt or ()):
                lines.append(f'build {ninja_path(o)}: cc_gen {ninja_path(f)}')
                lines.append('  pool = gen')
            objs[mod].append(o)
    rt = []
    sources = runtime_sources(skip)
    if PS5 and not runtime_lib:   # the title's entry point, libc answers, pad and sound layer, Vulkan dispatch
        sources += PS5.extra_sources(out)
    if make_lib:
        sources = [p for p in sources if p.name not in INSTALL_SIDE]
    elif runtime_lib:
        sources = [p for p in sources if p.name in INSTALL_SIDE]
        # A missing one still links (nothing calls its host functions by name), but the patched guest code then
        # branches to a patch page address nobody registered and the game stops in rt_dispatch.
        missing = sorted(INSTALL_SIDE - set(skip) - {p.name for p in sources})
        if missing:
            sys.exit(f'build_game: {RUNTIME} lacks the install-side sources {", ".join(missing)}')
        sources += [out / 'modules.c']
    else:
        sources += [out / 'modules.c']
    for src in sources + ffx_sources:
        o = runtime_object(out, src)
        if src.suffix == '.rc':   # windres writes no depfile: the files xc2.rc embeds are listed by hand
            lines.append(f'build {ninja_path(o)}: rc {ninja_path(src)} | {ninja_path(RUNTIME / "xc2.manifest")} '
                         f'{ninja_path(RUNTIME / "xc2.ico")}')
        else:
            lines.append(f'build {ninja_path(o)}: {"cc_ffx" if src in ffx_sources else "cc_rt"} {ninja_path(src)}')
            if PS5 and src.suffix == '.cpp':
                lines.append(f'  cc = {PS5.compiler(cxx=True)}')
            if src.name == 'vk_ffx.cpp':
                lines.append(f'  rtflags = $rtflags {ffx_inc}')
            if src.name in BASELINE_FILES:
                lines.append(f'  rtflags = $rtflags {BASELINE_FILES[src.name]}')
        rt.append(o)
    objs['runtime'] = rt
    every = [o for v in objs.values() for o in v]
    exe = out / EXE
    if make_lib:
        exe = out / lib_name(CPU)
        lines += ['', 'rule ar', f'  command = {cmd_arg(AR.as_posix())} rcs $out $in', '  description = AR $out', '', f'build {ninja_path(exe)}: ar ' + ' '.join(ninja_path(o) for o in every),
                  'build objects: phony ' + ' '.join(ninja_path(o) for o in every), f'default {ninja_path(exe)}', '']
        return '\n'.join(lines), objs, exe
    rule = 'link'
    if PS5:
        # PS5_Vulkan's link recipe (ps5/tools/link-title.sh); a prebuilt runtime library goes in whole, as below
        rule = 'link_ps5'
        lines += [''] + PS5.link_rule(out)
        if runtime_lib:
            lines += [f'build {ninja_path(out / EXE)}: link_ps5 ' + ' '.join(ninja_path(o) for o in every) +
                      f' --whole-archive {ninja_path(runtime_lib)} --no-whole-archive | {ninja_path(runtime_lib)}',
                      'build objects: phony ' + ' '.join(ninja_path(o) for o in every),
                      f'default {ninja_path(out / EXE)}', '']
            return '\n'.join(lines), objs, out / EXE
    elif runtime_lib:
        # Whole archive: the runtime's weak defaults (nvn_procs.c, nvn_api_core.c, vk_sync.c) would otherwise satisfy
        # references before the linker pulls the members with the strong definitions, which would stay out of xc2.exe.
        rule = 'link_lib'
        lines += ['', 'rule link_lib',
                  f'  command = $cc $ldflags @$out.rsp -Wl,--whole-archive {cmd_path(runtime_lib)} -Wl,--no-whole-archive $libs -o $out',
                  '  rspfile = $out.rsp', '  rspfile_content = $in_newline', '  description = LINK $out']
    implicit = [runtime_lib] if runtime_lib else []
    if PS5:
        implicit += PS5.link_inputs()
    lines += ['', f'build {ninja_path(exe)}: {rule} ' + ' '.join(ninja_path(o) for o in every) +
              (' | ' + ' '.join(ninja_path(p) for p in implicit) if implicit else ''),
              'build objects: phony ' + ' '.join(ninja_path(o) for o in every), f'default {ninja_path(exe)}', '']
    return '\n'.join(lines), objs, exe


def main_objects(gen, main_out, rt_dir, mods):
    """({relative object path: the main build's object}, '') when the main build's generated objects can stand in for
    ours, else (None, why). That holds when the main build.ninja compiles the same sources with the same flags, its
    objects are up to date, and every header they include from runtime/ is byte-identical in rt_dir."""
    main_ninja = main_out / 'build.ninja'
    if not main_ninja.is_file():
        return None, f'{flag_path(main_ninja)} not found'
    if gen != (ROOT / 'generated' / main_out.name).resolve():
        return None, 'generated C directory is not the main one'
    lines = main_ninja.read_text(encoding='utf-8').splitlines()
    sources = dict(l[6:].split(': cc_gen ') for l in lines if l.startswith('build ') and ': cc_gen ' in l)
    flags = next((l for l in lines if l.startswith('genflags = ')), '')
    if not flags.startswith('genflags = ' + ' '.join(GEN_FLAGS) + ' -I '):
        return None, 'main build uses other compile flags'
    pairs = {}
    for mod, files in mods.items():
        for f in files:
            o = Path('obj') / mod / (f.stem + '.o')
            theirs = main_out / o
            if sources.get(ninja_path(theirs)) != ninja_path(f):
                return None, f'main build has no edge for {f.name}'
            if not theirs.is_file():
                return None, f'main object {flag_path(theirs)} is missing'
            pairs[o] = theirs
    # Ninja runs in the main checkout: the main build.ninja is relative to it, and the worktree's runtime/ files carry newer
    # mtimes that would make every object look stale. Header equality is checked byte for byte below.
    env = dict(os.environ, PATH=str(UCRT) + os.pathsep + os.environ.get('PATH', '')) if WIN else dict(os.environ)
    targets = [ninja_path(t) for t in pairs.values()]
    for i in range(0, len(targets), 200):
        r = subprocess.run([str(NINJA), '-f', str(main_ninja), '-n', '-d', 'explain'] + targets[i:i + 200], cwd=MAIN_ROOT,
                           env=env, capture_output=True, text=True)
        if r.returncode or 'no work to do' not in r.stdout:
            return None, f'main generated objects are stale ({flag_path(main_out)} needs a build)'
    r = subprocess.run([str(NINJA), '-f', str(main_ninja), '-t', 'deps'], cwd=MAIN_ROOT, env=env, capture_output=True,
                       text=True)
    ours = {flag_path(t) for t in pairs.values()}
    headers, cur = set(), False
    for l in r.stdout.splitlines():
        if l.startswith(' '):
            if cur:
                headers.add(l.strip())
        else:
            cur = l.split(': #deps')[0] in ours
    main_rt = MAIN_ROOT / 'runtime'
    for h in sorted(headers):
        p = Path(h) if Path(h).is_absolute() else MAIN_ROOT / h
        try:
            rel = p.resolve().relative_to(main_rt)
        except ValueError:
            continue
        mine = rt_dir / rel
        if not mine.is_file() or mine.read_bytes() != p.read_bytes():
            return None, f'header {rel.as_posix()} differs in {flag_path(rt_dir)}'
    return pairs, ''


def link_objects(out, pairs):
    """Hardlink the main build's objects into out. Clang and Ninja replace an object by renaming a new file over it,
    so a link keeps the old bytes after a main rebuild. Copies where linking fails."""
    for o, theirs in pairs.items():
        dst = out / o
        dst.parent.mkdir(parents=True, exist_ok=True)
        if dst.exists():
            if os.path.samefile(dst, theirs):
                continue
            dst.unlink()
        try:
            os.link(theirs, dst)
        except OSError:
            shutil.copy2(theirs, dst)


def translator_id(d):
    """The identity a built translator in directory d was stamped with, '' when it has none."""
    f = d / 'xc2_xlate.id'
    return f.read_text(encoding='ascii').strip() if f.is_file() else ''


def fallback_translator(exe_dir):
    """The build/xlate the runtime uses when no translator sits beside xc2.exe: that of the nearest parent of exe_dir
    holding build/xlate/xc2_xlate (gfx_shader.c, the repository root). None when there is none. A worktree has no
    build/ of its own, so a build there into the main checkout's build/ falls back to the main checkout's translator."""
    name = 'xc2_xlate' + ('.exe' if WIN else '')
    for d in (exe_dir, *exe_dir.parents):
        if (d / 'build' / 'xlate' / name).is_file():
            return d / 'build' / 'xlate'
    return None


def check_translator(exe_dir, allow_stale):
    """Stops the build when the translator it will use was built from other sources than this checkout's: build/xlate's,
    or without one exe_dir's, or without either the one the runtime falls back to (fallback_translator), unless exe_dir
    already holds a matching one (a task build's own translator). A stale
    translator fails nothing: the runtime asks it for what the current sources implement and it silently leaves that
    out. One from before transform feedback left the feedback
    outputs out of the shaders, so nothing wrote the animated vertices of the hanging foliage in Uraya: those draws read
    the bone matrices sharing that scratch memory as positions and came out as long black spikes. Checkouts without the
    translator's sources (an unpacked release) have nothing to compare with."""
    src = ROOT / 'build' / 'xlate'
    used = src if translator_id(src) else exe_dir if translator_id(exe_dir) else fallback_translator(exe_dir)
    if not (ROOT / 'tools' / 'vendor' / 'ryujinx').is_dir() or not used or not translator_id(used):
        return
    from build_xlate import identity
    want = identity()
    if want in (translator_id(src), translator_id(exe_dir)) or used not in (src, exe_dir) and translator_id(used) == want:
        return
    what = f'{below_root(used)} is {translator_id(used)[:16]}, these sources are {want[:16]}'
    if allow_stale:
        print(f'build_game: warning: stale shader translator: {what}', file=sys.stderr)
        return
    sys.exit(f'build_game: stale shader translator: {what}. Shaders would silently lose what the sources added since. '
             'Run tools/build_xlate.py, or pass --allow-stale-translator to build with it anyway.')


def copy_translator(exe_dir):
    """Put xc2_xlate.exe and its .id next to xc2.exe, where gfx_shader.c looks first. Without a translator every
    shader fails and the game draws nothing (black screen, sound plays). Source: build/xlate (tools/build_xlate.py),
    else the bin directory of the setup whose llvm-mingw --toolchain names: an unpacked XCX-Setup release names its
    translator xcx_xlate, which is copied under this project's name."""
    suffix = '.exe' if WIN else ''
    found = [(d, stem) for d in [ROOT / 'build' / 'xlate', TOOLCHAIN_BIN and TOOLCHAIN_BIN.parent.parent / 'bin']
             if d for stem in ('xc2_xlate', 'xcx_xlate') if (d / f'{stem}{suffix}').is_file()]
    if not found:
        if not (exe_dir / f'xc2_xlate{suffix}').is_file():
            print('build_game: warning: no xc2_xlate translator found (tools/build_xlate.py builds one); the game '
                  'will draw nothing unless XC2_XLATE names one', file=sys.stderr)
        return
    src_dir, stem = found[0]
    if src_dir == ROOT / 'build' / 'xlate' and translator_id(exe_dir) not in ('', translator_id(src_dir)):
        from build_xlate import identity
        if translator_id(exe_dir) == identity():
            return   # a task build's own translator, built from these sources; build/xlate is not
    for ext in (suffix, '.id'):
        if (src_dir / f'{stem}{ext}').is_file():
            shutil.copy2(src_dir / f'{stem}{ext}', exe_dir / f'xc2_xlate{ext}')
    print(f'build_game: translator from {src_dir}')


def copy_fsr3(exe_dir):
    """Put AMD's signed FSR libraries next to xc2.exe, where runtime/vk_fsr3.c and runtime/vk_fg.c look for them: the FSR
    SDK 2.4 Vulkan loader with the upscaler and the frame generation effect, and FidelityFX SDK 1.1.4's single
    amd_fidelityfx_vk.dll when it is unpacked too (the older path, also the name OptiScaler replaces). Without them the
    game uses the FSR 3.1 built into it (runtime/vk_ffx.cpp)."""
    dirs = (ROOT / 'build' / 'ffx-sdk-2.4.0' / 'Kits' / 'FidelityFX' / 'signedbin', ROOT / 'build' / 'ffx-dlls',
            ROOT / 'build' / 'ffx-sdk-1.1.4' / 'PrebuiltSignedDLL')
    names = ('amd_fidelityfx_loader_vk.dll', 'amd_fidelityfx_upscaler_vk.dll', 'amd_fidelityfx_framegeneration_vk.dll',
             'amd_fidelityfx_vk.dll')
    if not WIN:
        return
    for d in dirs:
        for n in names:
            src = d / n
            if src.is_file():
                shutil.copy2(src, exe_dir / n)


def unlink_shared(out, mods):
    """Drop generated objects still hardlinked to another build, so the next compile writes a new file."""
    for mod, files in mods.items():
        for f in files:
            o = out / 'obj' / mod / (f.stem + '.o')
            if o.exists() and o.stat().st_nlink > 1:
                o.unlink()


MANIFEST = 'objects.sha256'


def file_sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb', buffering=0) as f:
        buf = bytearray(1 << 20)
        while n := f.readinto(buf):
            h.update(memoryview(buf)[:n])
    return h.hexdigest()


def read_manifest(path):
    """{object path below obj/: (sha256, size, mtime_ns)}; empty when the file is missing."""
    man = {}
    if path.is_file():
        for line in path.read_text(encoding='utf-8').splitlines():
            sha, size, mtime, rel = line.split(' ', 3)
            man[rel] = (sha, int(size), int(mtime))
    return man


def write_manifest(path, man):
    write_if_changed(path, ''.join(f'{sha} {size} {mtime} {rel}\n' for rel, (sha, size, mtime) in sorted(man.items())))


def hash_files(paths):
    """{path: SHA-256 hex} of many files on several threads (hashlib and file reads release the GIL)."""
    paths = list(paths)
    if len(paths) < 2:
        return {p: file_sha256(p) for p in paths}
    with ThreadPoolExecutor(min(16, os.cpu_count() or 2)) as pool:
        return dict(zip(paths, pool.map(file_sha256, paths)))


def check_objects(out, objects, man, record):
    """Compare objects with the manifest man. An object whose size and mtime match its entry is hashed and must equal
    it; any other object was just (re)built, so with record its hash enters man. Returns (verified, bad, unrecorded):
    the objects with a wrong hash, and with record False the ones without a current entry."""
    verified, bad, unrecorded = 0, [], []
    stats = {o: o.stat() for o in objects}
    rels = {o: o.relative_to(out / 'obj').as_posix() for o in objects}
    known = {o for o in objects
             if (e := man.get(rels[o])) and e[1] == stats[o].st_size and e[2] == stats[o].st_mtime_ns}
    digests = hash_files(o for o in objects if o in known or record)
    for o in objects:
        rel, st = rels[o], stats[o]
        if o in known:
            if digests[o] == man[rel][0]:
                verified += 1
            else:
                bad.append(o)
        elif record:
            man[rel] = (digests[o], st.st_size, st.st_mtime_ns)
            verified += 1
        else:
            unrecorded.append(o)
    return verified, bad, unrecorded


class ObjectCache:
    """Objects of the generated C kept between builds in another directory (--object-cache), so a build in a fresh
    directory compiles only the chunks that changed. The installer keeps it in the install folder: an update with a
    newer release builds in that release's own temp folder, where Ninja has no earlier state, and still reuses every
    object whose inputs are unchanged.

    An entry is <key>.o and <key>.json in <dir>/<key[:2]>/. The key is the SHA-256 of the source's contents, the
    compiler's version text and the generated-code flags (folders replaced by names, so moving the release or the
    temp folder keeps the entries). The JSON lists every header the compile read (from Ninja's deps log) with its
    SHA-256, each named relative to the folder it lives in (generated C, runtime, toolchain, deps, sysroot), and the
    object's SHA-256. A lookup hits only when every header still hashes the same and the object still matches its
    hash, so a changed runtime header recompiles the chunks that include it and a damaged entry is never linked.
    After a build the directory holds exactly that build's objects."""

    FORMAT = 'xc2-object-cache-1'

    def __init__(self, root, gen, sysroot):
        self.root = root
        toolchain = TOOLCHAIN_BIN.parent if TOOLCHAIN_BIN else CLANG.resolve().parent.parent
        named = [('gen', gen), ('rt', RUNTIME), ('tc', toolchain), ('deps', DEPS), ('sys', sysroot)]
        self.roots = sorted(((t, Path(p).resolve()) for t, p in named if p), key=lambda r: -len(str(r[1])))
        version = subprocess.run([str(CLANG), '--version'], capture_output=True, text=True).stdout
        # llvm-mingw's clang also names its configuration file, in the folder it runs from
        version = '\n'.join(l for l in version.splitlines()
                            if not l.startswith(('InstalledDir:', 'Configuration file:')))
        flags = ' '.join(GEN_FLAGS)
        for t, p in self.roots:
            for form in (cmd_path(p), flag_path(p), str(p), p.as_posix()):
                flags = flags.replace(form, f'<{t}>')
        self.salt = hashlib.sha256(f'{self.FORMAT}\0{version}\0{flags}\0'.encode()).digest()
        self.header_hashes = {}
        self.tokens = {}

    def key(self, src_sha):
        return hashlib.sha256(self.salt + bytes.fromhex(src_sha)).hexdigest()

    def entry(self, key):
        return self.root / key[:2] / key

    def token(self, name):
        """A header path from the deps log as '<root name>:<path below it>' ('abs:<path>' outside every root)."""
        t = self.tokens.get(name)
        if t is None:
            p = Path(name)
            p = (p if p.is_absolute() else ROOT / p).resolve()
            t = 'abs:' + p.as_posix()
            for n, r in self.roots:
                if p.is_relative_to(r):
                    t = f'{n}:{p.relative_to(r).as_posix()}'
                    break
            self.tokens[name] = t
        return t

    def header_sha(self, token):
        if token not in self.header_hashes:
            n, rel = token.split(':', 1)
            base = dict(self.roots).get(n) if n != 'abs' else None
            p = Path(rel) if n == 'abs' else base / rel if base else None
            self.header_hashes[token] = file_sha256(p) if p and p.is_file() else None
        return self.header_hashes[token]

    def lookup(self, keys):
        """{object: key} of the hits among keys ({object: key}), each placed at its object path."""
        found = {}
        for o, key in keys.items():
            meta = self.entry(key).with_suffix('.json')
            try:
                data = json.loads(meta.read_text(encoding='utf-8'))
            except (OSError, ValueError):
                continue
            if data.get('format') == self.FORMAT and \
                    all(self.header_sha(t) == sha for t, sha in data.get('headers', {}).items()):
                found[o] = (key, data)
        cached = hash_files(self.entry(key).with_suffix('.o') for key, _ in found.values()
                            if self.entry(key).with_suffix('.o').is_file())
        hits = {}
        for o, (key, data) in found.items():
            obj = self.entry(key).with_suffix('.o')
            if cached.get(obj) != data.get('sha256'):
                obj.unlink(missing_ok=True)
                obj.with_suffix('.json').unlink(missing_ok=True)
                continue
            o.parent.mkdir(parents=True, exist_ok=True)
            o.unlink(missing_ok=True)
            try:
                # clang writes its output under a temporary name and renames it, so the link is a snapshot
                os.link(obj, o)
            except OSError:
                shutil.copy2(obj, o)
            hits[o] = key
        return hits

    def store(self, out, keys, base, env):
        """Add the objects of keys ({object: key}) that Ninja compiled, with the headers its deps log lists."""
        if not keys:
            return
        deps, cur = {}, None
        targets = {flag_path(o): o for o in keys}
        names = list(targets)
        for i in range(0, len(names), 200):
            r = subprocess.run(base + ['-t', 'deps'] + names[i:i + 200], cwd=ROOT, env=env, capture_output=True,
                               text=True, encoding='utf-8', errors='replace')
            for line in r.stdout.splitlines():
                if not line.strip():
                    continue
                if line.startswith((' ', '\t')):
                    if cur is not None:
                        deps[cur].append(line.strip())
                    continue
                target, _, rest = line.partition(': #deps')
                cur = targets.get(target) if rest and '(VALID)' in rest else None
                if cur is not None:
                    deps[cur] = []
        digests = hash_files(o for o in keys if o in deps)
        for o, key in keys.items():
            if o not in deps:   # no valid deps record: not cacheable this time
                continue
            src = deps[o][0] if deps[o] else ''
            headers = {}
            for name in deps[o][1:]:
                if name == src:
                    continue
                t = self.token(name)
                headers[t] = self.header_sha(t)
            if any(sha is None for sha in headers.values()):
                continue
            entry = self.entry(key)
            entry.parent.mkdir(parents=True, exist_ok=True)
            tmp = entry.with_name(f'{entry.name}.{os.getpid()}.tmp')
            try:
                os.link(o, tmp)
            except OSError:
                shutil.copy2(o, tmp)
            os.replace(tmp, entry.with_suffix('.o'))
            meta = {'format': self.FORMAT, 'sha256': digests[o], 'headers': headers}
            tmp.write_text(json.dumps(meta, separators=(',', ':')), encoding='utf-8')
            os.replace(tmp, entry.with_suffix('.json'))

    def prune(self, keep):
        """Delete every entry and leftover file whose key is not in keep."""
        if not self.root.is_dir():
            return
        for d in self.root.iterdir():
            if not d.is_dir():
                continue
            for f in d.iterdir():
                if f.name.split('.')[0] not in keep or f.name.endswith('.tmp'):
                    f.unlink(missing_ok=True)
            with contextlib.suppress(OSError):
                d.rmdir()   # only when empty


def ninja_build(base, targets, env):
    for i in range(0, len(targets), 200):
        code = subprocess.run(base + targets[i:i + 200], cwd=ROOT, env=env).returncode
        if code:
            sys.exit(code)


def verify_objects(out, objs, borrowed, main_out, pairs, base, env):
    """Verify every object before the link; see the module docstring. borrowed: the hardlinked generated objects of
    main_out (checked against its manifest, never recorded); the others belong to out."""
    t0 = time.monotonic()
    owned = [o for mod, v in objs.items() for o in v if not (borrowed and mod != 'runtime')]
    shared = [o for mod, v in objs.items() for o in v if borrowed and mod != 'runtime']
    man_path = out / 'obj' / MANIFEST
    man = read_manifest(man_path)
    verified, bad, _ = check_objects(out, owned, man, True)
    recompiled = 0
    if bad:
        for o in bad:
            print(f'build_game: object {flag_path(o)} does not match its hash; deleting it to recompile')
            o.unlink()
        ninja_build(base, [ninja_path(o) for o in bad], env)
        recompiled = len(bad)
        verified += check_objects(out, bad, man, True)[0]
    write_manifest(man_path, man)
    if shared:
        main_man = read_manifest(main_out / 'obj' / MANIFEST)
        theirs = [pairs[o.relative_to(out)] for o in shared]
        v, bad, unrecorded = check_objects(main_out, theirs, main_man, False)
        verified += v
        if bad:
            for b in bad:
                print(f'build_game: shared object {flag_path(b)} does not match its hash in '
                      f'{flag_path(main_out / "obj" / MANIFEST)}', file=sys.stderr)
            sys.exit(f'build_game: run tools/build_game.py for {flag_path(main_out)} (it recompiles them), then rebuild '
                     f'{flag_path(out)}')
        if unrecorded:
            print(f'build_game: warning: {len(unrecorded)} shared objects have no current hash in '
                  f'{flag_path(main_out / "obj" / MANIFEST)}; build {flag_path(main_out)} once to record them')
    print(f'objects verified: {verified}, recompiled after a hash mismatch: {recompiled} ({time.monotonic() - t0:.1f} s)')


# ---- Windows job object: peak memory of a process tree
class IoCounters(ctypes.Structure):
    _fields_ = [(n, ctypes.c_ulonglong) for n in ('r_ops', 'w_ops', 'o_ops', 'r_bytes', 'w_bytes', 'o_bytes')]


class BasicLimits(ctypes.Structure):
    _fields_ = [('PerProcessUserTimeLimit', ctypes.c_longlong), ('PerJobUserTimeLimit', ctypes.c_longlong),
                ('LimitFlags', wt.DWORD), ('MinimumWorkingSetSize', ctypes.c_size_t),
                ('MaximumWorkingSetSize', ctypes.c_size_t), ('ActiveProcessLimit', wt.DWORD),
                ('Affinity', ctypes.c_size_t), ('PriorityClass', wt.DWORD), ('SchedulingClass', wt.DWORD)]


class ExtendedLimits(ctypes.Structure):
    _fields_ = [('BasicLimitInformation', BasicLimits), ('IoInfo', IoCounters),
                ('ProcessMemoryLimit', ctypes.c_size_t), ('JobMemoryLimit', ctypes.c_size_t),
                ('PeakProcessMemoryUsed', ctypes.c_size_t), ('PeakJobMemoryUsed', ctypes.c_size_t)]


JOB_OBJECT_EXTENDED_LIMIT_INFORMATION = 9
JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x2000
CREATE_SUSPENDED = 0x4


def run_measured(cmd, env):
    """Run cmd in its own job object. Returns (exit code, seconds, peak bytes of one process, peak bytes of all).
    Off Windows: the largest resident set of one child process, and 0 for all of them (no job accounting)."""
    if not WIN:
        t0 = time.monotonic()
        code = subprocess.call(cmd, cwd=ROOT, env=env)
        peak = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss * 1024   # KiB on Linux
        return code, time.monotonic() - t0, peak, 0
    k32 = ctypes.WinDLL('kernel32', use_last_error=True)
    k32.CreateJobObjectW.restype = wt.HANDLE
    k32.CreateJobObjectW.argtypes = [ctypes.c_void_p, wt.LPCWSTR]
    k32.SetInformationJobObject.argtypes = [wt.HANDLE, ctypes.c_int, ctypes.c_void_p, wt.DWORD]
    k32.QueryInformationJobObject.argtypes = [wt.HANDLE, ctypes.c_int, ctypes.c_void_p, wt.DWORD, ctypes.c_void_p]
    k32.AssignProcessToJobObject.argtypes = [wt.HANDLE, wt.HANDLE]
    k32.CloseHandle.argtypes = [wt.HANDLE]
    ntdll = ctypes.WinDLL('ntdll')
    ntdll.NtResumeProcess.argtypes = [wt.HANDLE]

    job = k32.CreateJobObjectW(None, None)
    info = ExtendedLimits()
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE   # Ctrl+C stops every compile
    k32.SetInformationJobObject(job, JOB_OBJECT_EXTENDED_LIMIT_INFORMATION, ctypes.byref(info), ctypes.sizeof(info))
    t0 = time.monotonic()
    # Suspended until it is in the job, so the compilers it starts are counted from the first one.
    proc = subprocess.Popen(cmd, cwd=ROOT, env=env, creationflags=CREATE_SUSPENDED)
    if not k32.AssignProcessToJobObject(job, int(proc._handle)):
        print(f'build_game: cannot track memory (error {ctypes.get_last_error()})', file=sys.stderr)
    ntdll.NtResumeProcess(int(proc._handle))
    try:
        code = proc.wait()
    except KeyboardInterrupt:
        k32.CloseHandle(job)
        raise
    dt = time.monotonic() - t0
    k32.QueryInformationJobObject(job, JOB_OBJECT_EXTENDED_LIMIT_INFORMATION, ctypes.byref(info),
                                  ctypes.sizeof(info), None)
    k32.CloseHandle(job)
    return code, dt, info.PeakProcessMemoryUsed, info.PeakJobMemoryUsed


def total_ram():
    if not WIN:
        return os.sysconf('SC_PAGE_SIZE') * os.sysconf('SC_PHYS_PAGES')

    class MemStatus(ctypes.Structure):
        _fields_ = [('dwLength', wt.DWORD), ('dwMemoryLoad', wt.DWORD)] + \
                   [(n, ctypes.c_ulonglong) for n in ('total', 'avail', 'tpf', 'apf', 'tv', 'av', 'aev')]
    s = MemStatus()
    s.dwLength = ctypes.sizeof(s)
    ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(s))
    return s.total


def pe_sections(path):
    """{section name: virtual size} and SizeOfImage of a PE32+ file."""
    with open(path, 'rb') as f:   # the headers only: the image can pass 1 GiB
        data = f.read(4096)
    pe = int.from_bytes(data[0x3C:0x40], 'little')
    nsec = int.from_bytes(data[pe + 6:pe + 8], 'little')
    opt = pe + 24
    image = int.from_bytes(data[opt + 56:opt + 60], 'little')
    table = opt + int.from_bytes(data[pe + 20:pe + 22], 'little')
    out = {}
    for i in range(nsec):
        s = data[table + 40 * i:table + 40 * (i + 1)]
        out[s[:8].rstrip(b'\0').decode(errors='replace')] = int.from_bytes(s[8:12], 'little')
    return out, image


def elf_sections(path):
    """{section name: size} of the allocated sections of an ELF64 file, and the extent they span in memory."""
    with open(path, 'rb') as f:
        head = f.read(64)
        shoff = int.from_bytes(head[0x28:0x30], 'little')
        shentsize, shnum, shstrndx = (int.from_bytes(head[o:o + 2], 'little') for o in (0x3A, 0x3C, 0x3E))
        f.seek(shoff)
        table = f.read(shentsize * shnum)
        sh = [table[i * shentsize:(i + 1) * shentsize] for i in range(shnum)]
        f.seek(int.from_bytes(sh[shstrndx][0x18:0x20], 'little'))
        names = f.read(int.from_bytes(sh[shstrndx][0x20:0x28], 'little'))
    out, lo, hi = {}, None, 0
    for s in sh:
        flags = int.from_bytes(s[0x08:0x10], 'little')
        addr, size = int.from_bytes(s[0x10:0x18], 'little'), int.from_bytes(s[0x20:0x28], 'little')
        if not flags & 2 or not size:   # SHF_ALLOC
            continue
        name = names[int.from_bytes(s[0:4], 'little'):].split(b'\0', 1)[0].decode(errors='replace')
        out[name] = out.get(name, 0) + size
        lo = addr if lo is None else min(lo, addr)
        hi = max(hi, addr + size)
    return out, hi - (lo or 0)


def mib(n):
    return f'{n / (1 << 20):,.1f} MiB'


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--version', default='v301', help='game version (default v301, Xenoblade Chronicles 2 3.0.1)')
    ap.add_argument('--gen', type=Path, help='generated C directory (default generated/<version>)')
    ap.add_argument('--out', type=Path, help='build directory (default build/<version>)')
    ap.add_argument('--modules', help='comma-separated subset of the layout modules (default all)')
    ap.add_argument('--jobs', type=int, help='parallel compiles (default: by memory budget and CPU count)')
    ap.add_argument('--compile-only', action='store_true', help='compile, do not link')
    ap.add_argument('--runtime', type=Path, help='runtime source directory (default runtime)')
    ap.add_argument('--full-build', action='store_true',
                    help="compile the generated C even where build/<version>'s objects could be reused")
    ap.add_argument('--skip-runtime', default='',
                    help='comma-separated runtime/*.c names to leave out (the link needs another definition of what they '
                         'define)')
    ap.add_argument('--exefs', type=Path,
                    help="xc2.exe's default ExeFS directory (default build/extracted/<version>/exefs)")
    ap.add_argument('--romfs', type=Path, help="xc2.exe's default RomFS directory with romfs.bin and index.json "
                                               '(default build/extracted/<version>/romfs)')
    ap.add_argument('--profile', type=Path, help="xc2.exe's default profile directory (default build/profile for v121, "
                                                 "build/profile-<version> otherwise, so trying another version leaves "
                                                 "the main profile alone; saves load on 1.2.1 and 1.4.3 alike)")
    ap.add_argument('--toolchain', type=Path, help='llvm-mingw directory (with bin/clang.exe) to build with instead of '
                                                   'MSYS2 UCRT64 clang; on Linux an LLVM directory (bin/clang, '
                                                   'bin/llvm-ar) instead of the clang on PATH')
    ap.add_argument('--ninja', type=Path, help='ninja.exe to build with (default: MSYS2 UCRT64, else bin/ninja.exe of the '
                                               'release folder)')
    ap.add_argument('--glslang', type=Path, help='glslangValidator for the shaders of the built-in FSR (default: MSYS2 '
                    'UCRT64 or PATH; needed once, tools/ffx_sdk.py)')
    ap.add_argument('--sysroot', type=Path, help='Linux: the glibc headers and libraries to compile and link against '
                                                 'instead of the host\'s (the release\'s llvm/sysroot)')
    ap.add_argument('--deps', type=Path, help=f'with --toolchain: include/, lib/ and bin/ of Vulkan, SDL3, Opus, libvpx '
                                              f'and VMA (default {DEFAULT_DEPS.relative_to(ROOT).as_posix()})')
    ap.add_argument('--make-runtime-lib', action='store_true',
                    help=f'build only <out>/{LIB_NAME} from runtime/ (no generated C, no xc2.exe)')
    ap.add_argument('--runtime-lib', type=Path, help=f'link against this {LIB_NAME} instead of compiling runtime/ '
                                                    f'({", ".join(sorted(INSTALL_SIDE))} and modules.c still compile)')
    ap.add_argument('--object-cache', type=Path,
                    help='keep the generated objects in this directory between builds and reuse those whose source and '
                         'headers are unchanged (the installer keeps it in the install folder; see ObjectCache)')
    ap.add_argument('--expected', type=Path,
                    help='expected hashes (default tools/data/expected-<display version>.json)')
    ap.add_argument('--cpu', choices=sorted(CPU_LEVELS), default='v3',
                    help='x86-64 level of the build: v3 (default; AVX2, FMA, BMI2) or v2 (SSE4.2, POPCNT; processors '
                         'without AVX2)')
    ap.add_argument('--no-lto', action='store_true',
                    help='compile the generated C to machine code per file, without ThinLTO at the link (faster links, '
                         'slower game: see use_lto)')
    pgo = ap.add_mutually_exclusive_group()
    pgo.add_argument('--pgo-generate', action='store_true',
                     help='instrument the generated C for profile-guided optimization; the game writes LLVM_PROFILE_FILE '
                          'at exit (see use_pgo)')
    pgo.add_argument('--pgo-use', type=Path, metavar='PROFDATA',
                     help='compile the generated C with this profile (llvm-profdata merge of --pgo-generate runs); default '
                          f'{DEFAULT_PGO.relative_to(ROOT).as_posix()} when that file exists')
    pgo.add_argument('--no-pgo', action='store_true', help=f'do not use {DEFAULT_PGO.relative_to(ROOT).as_posix()}')
    ap.add_argument('--allow-stale-translator', action='store_true',
                    help='build although build/xlate does not match the sources (shaders may silently lose features)')
    ap.add_argument('--target', choices=('host', 'ps5'), default='host',
                    help='host (default): this machine\'s OS; ps5: a PS5 title (tools/ps5_build.py, docs/ps5.md)')
    ap.add_argument('--ps5-vulkan', type=Path, help='--target ps5: the PS5_Vulkan checkout with its SDK and RADV built '
                                                    f'(default {ps5_build.DEFAULT_TOOLCHAIN}/PS5_Vulkan)')
    ap.add_argument('--ps5-deps', type=Path, help='--target ps5: the libraries ps5/kit/build_deps.sh built')
    ap.add_argument('--ps5-icon', type=Path, help='--target ps5: a 512x512 PNG for the home screen in place of the '
                                                  'repository\'s (for a title you build for yourself)')
    ap.add_argument('--ps5-art', type=Path, help='--target ps5: a folder with pic0.dds and pic1.dds, the home-screen art '
                                                 '(for a title you build for yourself)')
    ap.add_argument('--ps5-lto', action='store_true',
                    help='--target ps5: ThinLTO over the generated code, in the SDK linker (prospero-lld); off by '
                         'default until measured on the console')
    ap.add_argument('--ps5-label', default='XC2PS5-dev',
                    help='--target ps5: the build\'s name in the start-up notification and the log')
    args = ap.parse_args()
    global EXE, PS5, GEN_FLAGS, RT_FLAGS, PS5_OUT
    if args.target == 'ps5':
        if WIN:
            sys.exit('build_game --target ps5: build on Linux or WSL2 (docs/ps5.md)')
        if args.toolchain or args.sysroot or args.cpu != 'v3':
            sys.exit('build_game --target ps5: --toolchain, --sysroot and --cpu do not apply')
        PS5 = ps5_build.Ps5(args.ps5_vulkan, args.ps5_deps, args.ps5_label, args.ps5_icon, args.ps5_art)
        EXE = 'eboot.elf'
        # ThinLTO only when asked (--ps5-lto): the SDK's lld links the bitcode, the console has not measured it yet
        # PGO only when asked (--pgo-generate, --pgo-use): build/pgo/default.profdata is the PC's
        args.no_lto, args.no_pgo = not args.ps5_lto, not (args.pgo_generate or args.pgo_use)
        GEN_FLAGS = GEN_FLAGS + PS5.flags()
        RT_FLAGS = RT_FLAGS + PS5.rt_flags()

    gen = (args.gen or ROOT / 'generated' / args.version).resolve()
    out = (args.out or ROOT / 'build' / (args.version + ('-ps5' if PS5 else ''))).resolve()
    extracted = ROOT / 'build' / 'extracted' / args.version
    paths = {'exefs': (args.exefs or extracted / 'exefs').resolve(),
             'romfs': (args.romfs or extracted / 'romfs').resolve(),
             'profile': (args.profile or ROOT / 'build' / ('profile' if args.version == 'v121'
                                                           else f'profile-{args.version}')).resolve()}
    expected = args.expected
    if not expected:
        if args.version not in DISPLAY_VERSIONS:
            sys.exit(f'no expected hashes known for {args.version}; pass --expected')
        expected = xc2_titles.of_tag(args.version).expected(DISPLAY_VERSIONS[args.version])
    expected_json = json.loads(Path(expected).read_text())
    hashes = expected_json['exefs_sha256']
    # The release's application id (tools/xc2_titles.py): runtime/fs_host.c checks the save data against it and
    # runtime/svc.c reports it as the program id
    title_id = int(expected_json.get('base_title_id', xc2_titles.DEFAULT.title), 16)
    region = xc2_titles.of_title(f'{title_id:016X}')
    # A release's update the table above does not name (another release's numbering): named from its expected file
    game_name = None if args.version in GAME_NAMES or not region else \
        f'Xenoblade Chronicles 2 {expected_json.get("display_version", "")}' + ('' if region is xc2_titles.DEFAULT
                                                                               else f' ({region.name})')
    global CLANG, AR, WINDRES, NINJA, TOOLCHAIN_BIN, DEPS
    if PS5:
        CLANG = PS5.sdk / 'bin' / 'prospero-clang'
        AR = PS5.sdk / 'bin' / 'llvm-ar'
    if args.ninja:
        NINJA = args.ninja.resolve()
    elif not NINJA.is_file() and (ROOT / 'bin' / ('ninja' + ('.exe' if WIN else ''))).is_file():
        NINJA = ROOT / 'bin' / ('ninja' + ('.exe' if WIN else ''))   # the release folder (tools/make_release.py)
    dlls = SDL3_DLLS
    suffix = '.exe' if WIN else ''
    if args.toolchain:
        TOOLCHAIN_BIN = (args.toolchain / 'bin').resolve()
        CLANG = TOOLCHAIN_BIN / f'clang{suffix}'
        AR = TOOLCHAIN_BIN / f'llvm-ar{suffix}'
        WINDRES = TOOLCHAIN_BIN / 'llvm-windres.exe'
    if args.toolchain and WIN or args.deps and (args.toolchain or not WIN):   # Linux: --deps only, never deps-mingw
        DEPS = (args.deps or DEFAULT_DEPS).resolve()
        dlls = sorted((DEPS / 'bin').glob('*.dll')) if WIN else []
    if DEPS and not WIN:
        # A release (--deps): Opus, libvpx and zstd go into the executable, so it needs no more than libc, Vulkan and
        # the libSDL3.so.0 beside it
        for lib in ('opus', 'vpx', 'zstd'):
            LINK_LIBS[LINK_LIBS.index(f'-l{lib}')] = f'-l:lib{lib}.a'
    if args.sysroot and not WIN:
        # Every compile and the link: the game then needs no newer glibc than the sysroot's (the Steam Runtime's)
        sysroot = ['--target=x86_64-linux-gnu', f'--sysroot={cmd_path(args.sysroot.resolve())}']
        GEN_FLAGS[:0] = sysroot
        RT_FLAGS[:0] = sysroot
        LINK_FLAGS[:0] = sysroot
    for tool in (CLANG, NINJA):
        if not tool.is_file():
            sys.exit(f'{tool} not found: install ' + ('MSYS2 UCRT64 clang, lld and ninja' if WIN else 'clang, lld and ninja')
                     + ' (docs/building.md)')
    if args.make_runtime_lib and not args.compile_only:
        AR = runtime_archiver()
    use_cpu(args.cpu)
    cpus = os.cpu_count() or 1
    budget = min(MEM_BUDGET, int(total_ram() * 0.8))
    jobs = args.jobs or max(1, min(cpus, budget // JOB_MEM))
    if not args.no_lto:
        use_lto(jobs)
        if PS5:
            PS5.lto_jobs = jobs   # the PS5 link (ps5/tools/link-title.sh) runs lld itself, without LINK_FLAGS
    if args.pgo_generate and args.runtime_lib:
        # The prebuilt library was compiled without XC2_PGO_GENERATE, so plat_exit would never write the profile
        sys.exit('--pgo-generate needs the runtime compiled here, not --runtime-lib')
    if not (args.pgo_generate or args.pgo_use or args.no_pgo or args.make_runtime_lib) and DEFAULT_PGO.is_file() \
            and args.version == 'v301':
        args.pgo_use = DEFAULT_PGO
        print(f'build_game: profile-guided optimization with {flag_path(DEFAULT_PGO)} (--no-pgo builds without it)')
    if args.pgo_generate or args.pgo_use:
        PS5_OUT = out
        use_pgo(args.pgo_generate, args.pgo_use.resolve() if args.pgo_use else None)
    global RUNTIME
    RUNTIME = (args.runtime or RUNTIME).resolve()
    if args.make_runtime_lib:
        # The library reads nothing of the game (dispatch.h RT_MAIN_BASE, RT_MODULES_MAX stand in for layout.h), so it
        # builds without generated/ or extracted files: CI builds the release from a bare checkout
        layout, linked, mods = [], [], {}
    else:
        if not (gen / 'layout.json').is_file():
            sys.exit(f'{gen / "layout.json"} not found: run the generator first')
        layout = read_layout(gen)
        names = [n for n, _, _ in layout]
        wanted = args.modules.split(',') if args.modules else names
        unknown = [m for m in wanted if m not in names]
        if unknown:
            sys.exit(f'unknown modules {unknown}; the layout has {names}')
        linked = [m for m in names if m in wanted]
        mods = {m: chunk_files(gen, m) for m in linked}
        missing = [n for n in names if n not in hashes]
        if missing:
            sys.exit(f'{expected}: no exefs_sha256 for {missing}')
        # A PS5 title finds the game's files on the console (ps5_build.DATA), not where this machine keeps them
        baked = {k: Path(f'{ps5_build.DATA}/{k}') for k in paths} if PS5 else paths
        write_if_changed(out / 'modules.c',
                         module_glue(layout, linked, hashes, baked, args.version, title_id, game_name,
                                     mod_base(gen, out)))
        if (paths['romfs'] / 'index.json').is_file():
            count, size, dt = romfs_index.write(paths['romfs'], out)
            print(f'romfs index: {count} files, {mib(size)}, {dt:.1f} s')
        else:
            romfs_index.write_placeholder(out)
            print(f'build_game: warning: no {paths["romfs"] / "index.json"}; {EXE} will have no RomFS', file=sys.stderr)
        copy_romfs_patches(args.version, out)
        copy_prompts(args.version, out)
    stale = stale_shaders(RUNTIME)
    if stale:
        sys.exit(f'{stale[0]}: its SPIR-V header no longer matches; run python tools/build_shaders.py')
    skip = {s for s in args.skip_runtime.split(',') if s}
    if not args.make_runtime_lib and not PS5:   # before the compile: this stops the build; a library and a PS5 title
                                                # hold no translator (the PS5 reads the shader cache the PC prepared)
        check_translator(out, args.allow_stale_translator)
    main_out = (ROOT / 'build' / (args.version + ('-ps5' if PS5 else ''))).resolve()
    pairs = None
    if args.make_runtime_lib:
        mods, linked, why = {}, [], ''
    elif args.full_build:
        why = '--full-build'
    elif args.toolchain:
        why = f'--toolchain {flag_path(args.toolchain)}'
    elif PS5:
        why = '' if out == main_out else '--target ps5'
    elif out == main_out:
        why = ''
    else:
        pairs, why = main_objects(gen, main_out, RUNTIME, mods)
    if pairs is not None:
        link_objects(out, pairs)
        print(f'build_game: reusing {len(pairs)} generated objects of {flag_path(main_out)} (hardlinks)')
    else:
        if out != main_out:   # forks hold hardlinks to the main build's objects; the main build keeps its own
            unlink_shared(out, mods)
        if why:
            print(f'build_game: compiling all generated C: {why}')
    runtime_lib = args.runtime_lib.resolve() if args.runtime_lib else None
    if runtime_lib and not runtime_lib.is_file():
        sys.exit(f'{runtime_lib} not found: build it with --make-runtime-lib')
    cache, cache_keys, prebuilt = None, {}, pairs is not None
    if args.object_cache and pairs is None and mods:
        t0 = time.monotonic()
        cache = ObjectCache(args.object_cache.resolve(), gen, args.sysroot if not WIN else None)
        sources = {out / 'obj' / mod / (f.stem + '.o'): f for mod, files in mods.items() for f in files}
        src_sha = hash_files(sources.values())
        cache_keys = {o: cache.key(src_sha[f]) for o, f in sources.items()}
        prebuilt = set(cache.lookup(cache_keys))
        print(f'object cache: {len(prebuilt)} of {len(cache_keys)} generated objects reused '
              f'({time.monotonic() - t0:.1f} s)', flush=True)
    text, objs, exe = ninja_file(gen, out, mods, jobs, skip, prebuilt, runtime_lib, args.make_runtime_lib,
                               args.glslang)
    write_if_changed(out / 'build.ninja', text)

    env = dict(os.environ)
    if WIN or TOOLCHAIN_BIN:
        env['PATH'] = str(TOOLCHAIN_BIN or UCRT) + os.pathsep + os.environ.get('PATH', '')
    base = [str(NINJA), '-f', str(out / 'build.ninja'), '-j', str(jobs)]
    nfiles = sum(len(v) for v in mods.values())
    print(f'build_game: {nfiles} generated files in {len(linked)} modules ({", ".join(linked)}), {jobs} jobs', flush=True)

    code, dt, peak_one, peak_all = run_measured(base + ['objects'], env)
    print(f'compile: {dt:.1f} s, peak {mib(peak_one)} per process' + (f', {mib(peak_all)} all processes' if WIN else ''))
    if code:
        sys.exit(code)
    for mod, files in objs.items():
        size = sum(o.stat().st_size for o in files)
        print(f'  {mod:8} {len(files):5} objects {mib(size):>14}')
    verify_objects(out, objs, pairs is not None, main_out, pairs, base, env)
    if CPU != 'v3':
        check_runtime_isa(objs['runtime'])
    if cache:
        t0 = time.monotonic()
        cache.store(out, {o: k for o, k in cache_keys.items() if o not in prebuilt}, base, env)
        cache.prune(set(cache_keys.values()))
        print(f'object cache: updated ({time.monotonic() - t0:.1f} s)', flush=True)
    if args.compile_only:
        return
    if args.make_runtime_lib:
        exe.unlink(missing_ok=True)   # ar rcs would keep members of deleted sources
    code, dt, peak_one, _ = run_measured(base + [flag_path(exe)], env)
    print(f'link: {dt:.1f} s, peak {mib(peak_one)}')
    if code:
        print(f'build_game: link failed, {flag_path(exe)} is the old one (a running xc2.exe from this dir locks it)',
              file=sys.stderr)
        sys.exit(code)
    if args.make_runtime_lib:
        print(f'{below_root(exe)}: {mib(exe.stat().st_size)}')
        return
    if PS5:
        PS5.stage(out, exe)
        sections, image = elf_sections(exe)
        print(f'{below_root(exe)}: file {mib(exe.stat().st_size)}, image {mib(image)}')
        return
    if not args.runtime_lib:   # the setup writes its own (installer/steps.py mod_command)
        mod_command(args.version, out)
    for dll in dlls:   # dynamic SDL3 (zlib) and its libiconv (LGPL, unmodified DLL), found next to xc2.exe
        shutil.copy2(dll, exe.parent / dll.name)
    copy_translator(exe.parent)
    copy_fsr3(exe.parent)
    sections, image = pe_sections(exe) if WIN else elf_sections(exe)
    print(f'{below_root(exe)}: file {mib(exe.stat().st_size)}, '
          f'image {mib(image)}; ' + ', '.join(f'{k} {mib(v)}' for k, v in sections.items() if k.startswith('.') and v))
    if image > 3 * GiB // 2:
        print('build_game: warning: image over 1.5 GiB; RIP-relative code reaches only 2 GiB', file=sys.stderr)


if __name__ == '__main__':
    main()
