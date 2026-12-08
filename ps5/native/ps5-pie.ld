/*
 * ps5-native-app-boilerplate - Intermediate PIE linker layout.
 * Copyright (C) 2026 BlackBearReloaded
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Keeps code, immutable data, RELRO, and writable data in distinct address
 * ranges. The native converter replaces LLVM's generic dynamic metadata.
 */

OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)

PHDRS {
    text PT_LOAD FLAGS (0x5);
    ro PT_LOAD FLAGS (0x4);
    relro PT_LOAD FLAGS (0x6);
    data PT_LOAD FLAGS (0x6);
    dynamic PT_DYNAMIC FLAGS (0x6);
}

SECTIONS {
    .text 0 : ALIGN(CONSTANT(MAXPAGESIZE)) {
        /* XC2: where the image starts and ends, for the crash report and
         * the unwind table (runtime/platform/ps5_mem.c plat_exe_base). */
        PROVIDE_HIDDEN(__xc2_image_start = .);
        QUAD(0xcccccccccccccccc)
        QUAD(0xcccccccccccccccc)
        *(.text .text.*)
        *(.plt .plt.*)
    } : text

    /* The start/end markers are read by the SDK's libunwind, which C++
     * exceptions need; the same markers as the SDK's own linker script.
     * (ReiPan placed this at 128 MB to keep its statics out of the PS2's
     * address range; XC2's guest lives far above the title, and its lifted
     * code alone is larger than 128 MB, so it follows the code here.) */
    .eh_frame_hdr : ALIGN(CONSTANT(MAXPAGESIZE)) {
        PROVIDE_HIDDEN(__eh_frame_hdr_start = .);
        KEEP(*(.eh_frame_hdr))
        PROVIDE_HIDDEN(__eh_frame_hdr_end = .);
    } : ro
    .eh_frame : {
        PROVIDE_HIDDEN(__eh_frame_start = .);
        KEEP(*(.eh_frame))
        PROVIDE_HIDDEN(__eh_frame_end = .);
    } : ro
    .gcc_except_table : { *(.gcc_except_table .gcc_except_table.*) } : ro
    .rodata : { *(.rodata .rodata.*) } : ro
    /* XC2: the names of the functions a --pgo-generate build counts (the other profile sections are with .data):
     * read-only, so in the read-only segment, which ps5-native-tool requires of every read-only section. */
    __llvm_prf_names : {
        PROVIDE_HIDDEN(__start___llvm_prf_names = .);
        KEEP(*(__llvm_prf_names))
        PROVIDE_HIDDEN(__stop___llvm_prf_names = .);
    } : ro

    /* .got must open the RELRO segment or the console refuses to
     * start the title (CE-107750-0); the OpenLF2 PS5 port found the same.
     * The boilerplate's own sample has no .data.rel.ro, so its .got already
     * came first; a C++ runtime with vtables fills .data.rel.ro. */
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    .got : { *(.got) } : relro
    .got.plt : { *(.got.plt) } : relro
    .data.rel.ro : {
        *(.data.rel.ro .data.rel.ro.*)
    } : relro
    .preinit_array : {
        PROVIDE_HIDDEN(__preinit_array_start = .);
        KEEP(*(.preinit_array))
        PROVIDE_HIDDEN(__preinit_array_end = .);
    } : relro
    .init_array : {
        PROVIDE_HIDDEN(__init_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
        KEEP(*(.init_array .ctors))
        PROVIDE_HIDDEN(__init_array_end = .);
    } : relro
    .fini_array : {
        PROVIDE_HIDDEN(__fini_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*) SORT_BY_INIT_PRIORITY(.dtors.*)))
        KEEP(*(.fini_array .dtors))
        PROVIDE_HIDDEN(__fini_array_end = .);
    } : relro
    /* XC2: the runtime's tables gathered from every object (runtime/host.h HOST_OVERRIDE and HOST_OBSERVER,
     * runtime/fnhook.c's keys), with their bounds always defined: an empty table (a build without game code has
     * no keys) would otherwise leave __start_ and __stop_ as weak imports, which the title converter refuses.
     * Named .data.rel.ro.*: ps5-native-tool tells RELRO from data by the section name (sce_module_writer.cpp
     * relro_section), and data inside RELRO leaves it no room for the process parameters. */
    .data.rel.ro.xc2_ovr : {
        PROVIDE_HIDDEN(__start_xc2_ovr = .);
        KEEP(*(xc2_ovr))
        PROVIDE_HIDDEN(__stop_xc2_ovr = .);
    } : relro
    .data.rel.ro.xc2_obs : {
        PROVIDE_HIDDEN(__start_xc2_obs = .);
        KEEP(*(xc2_obs))
        PROVIDE_HIDDEN(__stop_xc2_obs = .);
    } : relro
    .data.rel.ro.fnkey : {
        PROVIDE_HIDDEN(__start_fnkey = .);
        KEEP(*(fnkey))
        PROVIDE_HIDDEN(__stop_fnkey = .);
    } : relro

    /* Kept only long enough for the converter to read and rewrite them. */
    .dynsym : { *(.dynsym) } : relro
    .gnu.hash : { *(.gnu.hash) } : relro
    .dynstr : { *(.dynstr) } : relro
    .rela.dyn : { *(.rela.dyn) } : relro
    .rela.plt : { *(.rela.plt) } : relro

    . = ALIGN(CONSTANT(MAXPAGESIZE));
    .dynamic : {
        *(.dynamic)
    } : data : dynamic
    .data : { *(.data .data.*) } : data
    /* XC2: LLVM's profile counters and their tables, in a build made with build_game.py --pgo-generate (the profile
     * runtime finds them by their __start_ and __stop_ bounds, tools/ps5_build.py profile_runtime). Each is placed
     * here with its bounds always defined, as the runtime's tables above: an undefined bound would be a weak import,
     * which the title converter refuses. In other builds they are empty. */
    __llvm_prf_cnts : {
        PROVIDE_HIDDEN(__start___llvm_prf_cnts = .);
        KEEP(*(__llvm_prf_cnts))
        PROVIDE_HIDDEN(__stop___llvm_prf_cnts = .);
    } : data
    __llvm_prf_data : {
        PROVIDE_HIDDEN(__start___llvm_prf_data = .);
        KEEP(*(__llvm_prf_data))
        PROVIDE_HIDDEN(__stop___llvm_prf_data = .);
    } : data
    __llvm_prf_vnds : {
        PROVIDE_HIDDEN(__start___llvm_prf_vnds = .);
        KEEP(*(__llvm_prf_vnds))
        PROVIDE_HIDDEN(__stop___llvm_prf_vnds = .);
    } : data
    __llvm_prf_vns : {
        PROVIDE_HIDDEN(__start___llvm_prf_vns = .);
        KEEP(*(__llvm_prf_vns))
        PROVIDE_HIDDEN(__stop___llvm_prf_vns = .);
    } : data
    __llvm_prf_vtab : {
        PROVIDE_HIDDEN(__start___llvm_prf_vtab = .);
        KEEP(*(__llvm_prf_vtab))
        PROVIDE_HIDDEN(__stop___llvm_prf_vtab = .);
    } : data
    __llvm_prf_bits : {
        PROVIDE_HIDDEN(__start___llvm_prf_bits = .);
        KEEP(*(__llvm_prf_bits))
        PROVIDE_HIDDEN(__stop___llvm_prf_bits = .);
    } : data
    __llvm_covinit : {
        PROVIDE_HIDDEN(__start___llvm_covinit = .);
        KEEP(*(__llvm_covinit))
        PROVIDE_HIDDEN(__stop___llvm_covinit = .);
    } : data
    .tdata : { *(.tdata .tdata.*) } : data
    .tbss : { *(.tbss .tbss.*) } : data
    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    } : data
    PROVIDE_HIDDEN(__xc2_image_end = .);
}
