"""The PS5 target of tools/build_game.py (--target ps5): its compiler and flags, the extra sources a PS5 title links,
the Vulkan dispatch it needs, the link, and the title folder.

What a PS5 build needs (docs/ps5.md, "Building the title"):
  - PS5_Vulkan with its payload SDK, RADV release archive, ps5-native-tool and libc.prx built (ps5/kit and the
    cloud environment's setup script make them), and LLVM 22 (LLVM_CONFIG names its llvm-config);
  - the third-party libraries built for the console (ps5/kit/build_deps.sh: SDL3 with ps5/sdl's drivers, Opus, zstd,
    libvpx).

The build writes build/<version>-ps5/: eboot.elf (the linked title, with symbols: keep it to read crash reports),
title/<TITLE_ID>/ (the title folder for /data/homebrew/) and title/XC2/ (what goes into /data/XC2/ beside the game's
files: the RomFS index and the files the build made for this install). Neither may leave the player's machine: both
hold game-derived code or data.

Standard library only.
"""
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PS5 = ROOT / 'ps5'
DEFAULT_TOOLCHAIN = Path('/opt/ps5-toolchain')   # the cloud environment's setup script puts it there
TITLE_ID = 'PPSA94038'    # 04038 from XC2's Switch title id 0100E95004038000
CONCEPT_ID = '94038'
CONTENT_SUFFIX = 'XC2RECOMPPS5GAME'
TITLE_NAME = 'XC2 Recomp'
# The game's files on the console (the runtime's defaults; xc2.ini can name others)
DATA = '/data/XC2'
# Loader and container constants of ps5-native-app-boilerplate (validated on firmware 6.02 and 12.70)
MODULE_SDK, COMPANION_SDK, FSELF_MAGIC = '0x02000009', '0x08050001', '0x1D3D154F'


class Ps5:
    """Where the PS5 toolchain and libraries are, from the command line."""

    def __init__(self, vulkan, deps, label, icon=None, art=None):
        self.vulkan = Path(vulkan or DEFAULT_TOOLCHAIN / 'PS5_Vulkan').resolve()
        self.sdk = self.vulkan / '.deps' / 'native' / 'ps5-payload-sdk'
        self.radv = self.vulkan / '.deps' / 'native' / 'radv-release'
        self.tool = self.vulkan / 'build' / 'runtime-shim' / 'ps5-native-tool'
        self.libc_prx = self.vulkan / 'runtime' / 'libc.prx'
        self.deps = Path(deps).resolve() if deps else None
        self.label = label
        # A home-screen icon of the player's own (512x512 PNG), for a title they build for themselves: art with the
        # game's logo or key art never goes into the repository or the public kit, whose icon is ps5/sce_sys's
        self.icon = Path(icon).resolve() if icon else PS5 / 'sce_sys' / 'icon0.png'
        if not self.icon.is_file():
            sys.exit(f'build_game --target ps5: --ps5-icon {self.icon} not found')
        # Home-screen art of the player's own: pic0.dds (behind the title) and pic1.dds (while it starts), 3840x2160
        # BC7 DDS (ReiPan-PZ's ps5/tools/png-to-title-dds.py makes them from a picture). Never in the public kit.
        self.art = [p for p in (Path(art).resolve() / n for n in ('pic0.dds', 'pic1.dds')) if p.is_file()] if art else []
        for need, what in ((self.sdk / 'bin' / 'prospero-clang', 'the payload SDK'),
                           (self.radv / 'lib' / 'libvulkan_radeon.ps5.a', "RADV's release archive"),
                           (self.tool, 'ps5-native-tool'), (self.libc_prx, 'libc.prx')):
            if not need.is_file():
                sys.exit(f'build_game --target ps5: {what} not found ({need}); see docs/ps5.md, "Toolchain"')
        if not self.deps or not (self.deps / 'lib' / 'libSDL3.a').is_file():
            sys.exit('build_game --target ps5: --ps5-deps must name the output of ps5/kit/build_deps.sh '
                     '(include/ and lib/ with libSDL3.a, libopus.a, libvpx.a, libzstd.a)')
        if not os.environ.get('LLVM_CONFIG'):
            llvm = next(iter(sorted(DEFAULT_TOOLCHAIN.glob('LLVM-22*/bin/llvm-config'))), None)
            if not llvm:
                sys.exit('build_game --target ps5: export LLVM_CONFIG=<LLVM 22>/bin/llvm-config (the SDK compiles '
                         'and links with it)')
            os.environ['LLVM_CONFIG'] = str(llvm)

    def compiler(self, cxx=False):
        """The compiler command: the SDK's clang (clang++ for C++, which adds libc++'s headers) behind
        ps5/tools/cc-init-array.sh, so static initializers run in source order (Clang's PS5 target would emit them
        backwards)."""
        driver = self.sdk / 'bin' / ('prospero-clang++' if cxx else 'prospero-clang')
        return f'sh {(PS5 / "tools" / "cc-init-array.sh").as_posix()} {driver.as_posix()}'

    def flags(self):
        """Flags for every compile: frame pointers (the crash report walks them), instruction scheduling for the
        console's Zen 2 cores (-mtune only: the instruction set stays the build's -march level), the libraries'
        headers, RADV's Vulkan headers, and ps5/include (headers the SDK refuses, such as <malloc.h>, made to work)."""
        return ['-fno-omit-frame-pointer', '-mtune=znver2', f'-I{(PS5 / "include").as_posix()}', f'-I{(self.deps / "include").as_posix()}',
                f'-I{(self.radv / "include").as_posix()}', '-DXC2_PS5=1']

    def rt_flags(self):
        return self.flags() + [f'-DXC2_PS5_BUILD_LABEL=\\"{self.label}\\"']

    def extra_sources(self, out):
        """The title's own sources beside runtime/: its entry point, the libc answers, the console's pad and sound
        layer the SDL drivers call, and the Vulkan dispatch (written into out)."""
        dispatch = out / 'ps5_vk_dispatch.c'
        write_if_changed(dispatch, vk_dispatch(self.radv / 'include' / 'vulkan' / 'vulkan_core.h'))
        return [PS5 / 'native' / 'app_crt.cpp', PS5 / 'platform' / 'shims.c', PS5 / 'platform' / 'libc_extras.c',
                PS5 / 'platform' / 'platform.c', dispatch]

    def link_inputs(self):
        """What the link reads beside the objects: a change to any of them relinks."""
        return [PS5 / 'native' / 'ps5-pie.ld', PS5 / 'native' / 'app-symbols.map', PS5 / 'tools' / 'link-title.sh',
                *map(Path, self.libs())]

    def libs(self):
        return [(self.deps / 'lib' / f'lib{n}.a').as_posix() for n in ('SDL3', 'opus', 'vpx', 'zstd')]

    def radv_isolated(self, out):
        """RADV as one object whose only global definitions are its loader entry points (vk_icd*). The archive is linked
        whole, and Mesa's own names (vk_sync_finish, vk_format_*, util_*, ...) would otherwise meet the runtime's and the
        game's: the runtime's vk_sync_finish was the first. Made once per RADV archive."""
        llvm = Path(subprocess.run([os.environ['LLVM_CONFIG'], '--bindir'], capture_output=True, text=True,
                                   check=True).stdout.strip())
        src = self.radv / 'lib' / 'libvulkan_radeon.ps5.a'
        dst = out / 'ps5link' / 'radv-isolated.a'
        if dst.is_file() and dst.stat().st_mtime >= src.stat().st_mtime:
            return dst
        dst.parent.mkdir(parents=True, exist_ok=True)
        whole, iso = dst.with_suffix('.whole.o'), dst.with_suffix('.o')
        run([str(llvm / 'ld.lld'), '-r', '--whole-archive', str(src), '-o', str(whole)])
        run([str(llvm / 'llvm-objcopy'), '--wildcard', '--keep-global-symbol=vk_icd*', str(whole), str(iso)])
        whole.unlink()
        dst.unlink(missing_ok=True)
        run([str(llvm / 'llvm-ar'), 'rcs', str(dst), str(iso)])
        iso.unlink()
        return dst

    def link_rule(self, out):
        """A Ninja rule that links the title's ELF with PS5_Vulkan's recipe (ps5/tools/link-title.sh), with the
        isolated RADV."""
        script = (PS5 / 'tools' / 'link-title.sh').as_posix()
        radv = self.radv_isolated(out)
        # --ps5-lto: lld's ThinLTO options, as build_game.py use_lto gives the PC link through the compiler driver
        lto = getattr(self, 'lto_jobs', 0)
        env = (f'XC2_LINK_LTO="--thinlto-jobs={lto} --thinlto-cache-dir=$builddir/lto-cache --lto-O2" '
               if lto else '')
        return ['rule link_ps5',
                f'  command = {env}RADV_ARCHIVE={radv.as_posix()} bash {script} $out $builddir/ps5link '
                f'{self.vulkan.as_posix()} {self.sdk.as_posix()} $in {" ".join(self.libs())}',
                '  description = LINK $out', '']

    def stage(self, out, elf):
        """The title folder and the data folder from the linked ELF."""
        title = out / 'title' / TITLE_ID
        data = out / 'title' / 'XC2'
        (title / 'sce_sys').mkdir(parents=True, exist_ok=True)
        (title / 'sce_module').mkdir(parents=True, exist_ok=True)
        conv = out / 'eboot.conv.elf'
        run([str(self.tool), 'link', '--in', str(elf), '--out', str(conv), '--stub-dir', str(self.sdk / 'target' / 'lib'),
             '--stub', str(out / 'ps5link' / 'stubs' / 'libSceAgc.so'),
             '--stub', str(out / 'ps5link' / 'stubs' / 'libSceAgcDriver.so'),
             '--module-sdk', MODULE_SDK, '--companion-sdk', COMPANION_SDK, '--file-name', 'eboot.elf'])
        run([str(self.tool), 'self', '--sign', '--in', str(conv), '--out', str(title / 'eboot.bin'),
             '--magic', FSELF_MAGIC])
        conv.unlink()
        param = (PS5 / 'sce_sys' / 'param.json.in').read_text()
        for k, v in {'XC2_PS5_CONCEPT_ID': CONCEPT_ID, 'XC2_PS5_CONTENT_ID': f'UP9000-{TITLE_ID}_00-{CONTENT_SUFFIX}',
                     'XC2_PS5_TITLE_NAME': TITLE_NAME, 'XC2_PS5_TITLE_ID': TITLE_ID}.items():
            param = param.replace(f'@{k}@', v)
        json.loads(param)
        (title / 'sce_sys' / 'param.json').write_text(param)
        shutil.copy2(self.icon, title / 'sce_sys' / 'icon0.png')
        for pic in self.art:
            shutil.copy2(pic, title / 'sce_sys' / pic.name)
        shutil.copy2(self.libc_prx, title / 'sce_module' / 'libc.prx')
        # What the runtime reads beside its executable, which is reported in the data folder (ps5.c plat_exe_path)
        data.mkdir(parents=True, exist_ok=True)
        for name in ('romfs-index.bin',):
            if (out / name).is_file():
                shutil.copy2(out / name, data / name)
        for name in ('romfs-patches', 'prompts'):
            if (out / name).is_dir():
                shutil.rmtree(data / name, ignore_errors=True)
                shutil.copytree(out / name, data / name)
        empty = [p for p in (out / 'title').rglob('*') if p.is_file() and p.stat().st_size == 0]
        if empty:
            sys.exit(f'build_game: empty files in the title: {", ".join(map(str, empty))}')
        if self.label.encode() not in (title / 'eboot.bin').read_bytes():
            sys.exit(f'build_game: the build label {self.label} is not in eboot.bin')
        print(f'PS5 title: {title} ({self.label}); data folder for {DATA}/: {data}')
        print('  Copy the title folder to /data/homebrew/ and the data folder\'s contents to /data/XC2/, next to\n'
              '  exefs/, romfs/ and the shader cache. Both hold game-derived code or data: keep them on your machine\n'
              '  and your console.')


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'build_game: {" ".join(cmd[:2])} failed:\n{r.stdout}{r.stderr}')


def write_if_changed(path, text):
    if path.exists() and path.read_text() == text:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def vk_dispatch(header):
    """C for the title's Vulkan entry points. RADV is linked in and exports only vk_icdGetInstanceProcAddr, while the
    runtime calls vkCreateInstance and the rest by name: each becomes a jump through a table, filled for the global
    commands at start-up and for everything else when vkCreateInstance returns (Mesa's instance lookup also returns
    the physical-device and device commands, as trampolines through the object's own table). A command the driver
    does not have stays on a stub that reports it."""
    names = sorted(set(re.findall(r'typedef \S+ \(VKAPI_PTR \*PFN_(vk\w+)\)', header.read_text())))
    names = [n for n in names if n not in ('vkGetInstanceProcAddr', 'vkCreateInstance')]
    out = ['// The PS5 title\'s Vulkan entry points, written by tools/ps5_build.py; do not edit.',
           '#include <stdio.h>', '#include <stdlib.h>', '#include <vulkan/vulkan.h>', '',
           'VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);', '',
           f'#define N {len(names)}', 'static const char *const names[N] = {']
    out += [f'    "{n}",' for n in names]
    out += ['};', '',
            '// A command the driver does not have: say which, and stop (it would otherwise jump to 0).',
            'static void missing(void) {',
            '    fprintf(stderr, "FATAL: Vulkan command called that the driver does not provide\\n");',
            '    abort();',
            '}',
            'void *ps5_vk_slots[N];', '',
            'static void resolve(VkInstance instance) {',
            '    for (int i = 0; i < N; i++) {',
            '        PFN_vkVoidFunction f = vk_icdGetInstanceProcAddr(instance, names[i]);',
            '        if (f) ps5_vk_slots[i] = (void *)f;',
            '        else if (!ps5_vk_slots[i]) ps5_vk_slots[i] = (void *)missing;',
            '    }',
            '}', '',
            '__attribute__((constructor)) static void ps5_vk_init(void) { resolve(VK_NULL_HANDLE); }', '',
            'VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name) {',
            '    return vk_icdGetInstanceProcAddr(instance, name);',
            '}', '',
            'VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo *info,',
            '                                                const VkAllocationCallbacks *allocator, VkInstance *instance) {',
            '    PFN_vkCreateInstance create = (PFN_vkCreateInstance)vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");',
            '    VkResult r = create(info, allocator, instance);',
            '    if (r == VK_SUCCESS) resolve(*instance);',
            '    return r;',
            '}', '',
            '// One jump each through its slot',
            '__asm__(".text\\n"']
    for i, n in enumerate(names):
        out.append(f'        ".globl {n}\\n.type {n}, @function\\n{n}:\\n    jmp *ps5_vk_slots+{8 * i}(%rip)\\n"')
    out += ['        );', '']
    return '\n'.join(out)
