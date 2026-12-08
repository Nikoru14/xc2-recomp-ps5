# XC2 Recomp for the PlayStation 5 - the console probe title (no game code).
#
#   export LLVM_CONFIG=<LLVM 22>/bin/llvm-config
#   cmake -S ps5/probe -B build/ps5-probe -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=<PS5_Vulkan>/.deps/native/ps5-payload-sdk/toolchain/prospero.cmake \
#         -DXC2_PS5_VULKAN_DIR=<PS5_Vulkan> -DXC2_PS5_BUILD_LABEL=XC2PS5-probe-1
#   cmake --build build/ps5-probe
#
# The title folder is build/ps5-probe/app/<TITLE_ID>: copy it to /data/homebrew/ for ShadowMount+.
# The link and packaging follow ReiPan's PS5 build (cmake/ps5.cmake there), with PS5_Vulkan's RADV linked whole.
cmake_minimum_required(VERSION 3.24)
project(xc2_ps5_probe C CXX)

if(NOT PS5)
    message(FATAL_ERROR "configure with the payload SDK's prospero.cmake toolchain")
endif()

set(XC2_PS5_DIR "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(XC2_PS5_VULKAN_DIR "" CACHE PATH "PS5_Vulkan checkout with its RADV release archive and native tool built")
if(NOT EXISTS "${XC2_PS5_VULKAN_DIR}/tools/radv-link.sh")
    message(FATAL_ERROR "set XC2_PS5_VULKAN_DIR to a PS5_Vulkan checkout with RADV built")
endif()
set(XC2_PS5_TITLE_ID "PPSA94038" CACHE STRING "PS5 title ID (04038 from XC2's Switch title ID)")
set(XC2_PS5_CONCEPT_ID "94038" CACHE STRING "PS5 concept ID: five digits")
set(XC2_PS5_CONTENT_SUFFIX "XC2RECOMPPS5PRB1" CACHE STRING "Last part of the content ID: 16 characters A-Z or 0-9")
set(XC2_PS5_TITLE_NAME "XC2 PS5 Probe" CACHE STRING "Name shown on the PS5 home screen")
set(XC2_PS5_BUILD_LABEL "XC2PS5-probe-dev" CACHE STRING "Build name in the notifications and the log")
set(XC2_PS5_CONTENT_ID "UP9000-${XC2_PS5_TITLE_ID}_00-${XC2_PS5_CONTENT_SUFFIX}")
string(LENGTH "${XC2_PS5_CONTENT_SUFFIX}" suffix_length)
if(NOT XC2_PS5_TITLE_ID MATCHES "^PPSA[0-9][0-9][0-9][0-9][0-9]$" OR NOT suffix_length EQUAL 16)
    message(FATAL_ERROR "XC2_PS5_TITLE_ID must be PPSA + five digits and the content suffix 16 characters")
endif()

# Clang's PS5 target writes constructors to .ctors, backwards; compile with an init array.
set(CMAKE_C_COMPILER_LAUNCHER sh "${XC2_PS5_DIR}/tools/cc-init-array.sh")
set(CMAKE_CXX_COMPILER_LAUNCHER sh "${XC2_PS5_DIR}/tools/cc-init-array.sh")
set(CMAKE_CXX_LINK_EXECUTABLE
    "bash ${XC2_PS5_DIR}/tools/link-title.sh <TARGET> ${CMAKE_BINARY_DIR}/link ${XC2_PS5_VULKAN_DIR} ${PS5_PAYLOAD_SDK} <OBJECTS> <LINK_LIBRARIES>")

# device: what the console offers (xc2_probe.c); platform: runtime/platform/ps5*.c through platform.h.
set(XC2_PS5_PROBE "device" CACHE STRING "Which probe: device or platform")
if(XC2_PS5_PROBE STREQUAL "platform")
    set(runtime_platform "${XC2_PS5_DIR}/../runtime/platform")
    set(probe_sources platform_probe.c "${runtime_platform}/ps5.c" "${runtime_platform}/ps5_mem.c"
        "${runtime_platform}/common.c" "${runtime_platform}/eh_frame.c")
else()
    set(probe_sources xc2_probe.c)
endif()
add_executable(xc2_probe
    ${probe_sources}
    "${XC2_PS5_DIR}/native/app_crt.cpp"
    "${XC2_PS5_DIR}/platform/shims.c"
    "${XC2_PS5_DIR}/platform/libc_extras.c")
set_target_properties(xc2_probe PROPERTIES LINKER_LANGUAGE CXX C_STANDARD 11 C_EXTENSIONS ON)
target_include_directories(xc2_probe PRIVATE "${XC2_PS5_VULKAN_DIR}/.deps/native/radv-release/include")
target_compile_definitions(xc2_probe PRIVATE "XC2_PS5_BUILD_LABEL=\"${XC2_PS5_BUILD_LABEL}\"")
target_compile_options(xc2_probe PRIVATE -O2 -fno-omit-frame-pointer -Wall -Wno-unused-result)
set_property(TARGET xc2_probe APPEND PROPERTY LINK_DEPENDS
    "${XC2_PS5_DIR}/native/app-symbols.map" "${XC2_PS5_DIR}/native/ps5-pie.ld" "${XC2_PS5_DIR}/tools/link-title.sh"
    "${XC2_PS5_VULKAN_DIR}/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a")

set(tool "${XC2_PS5_VULKAN_DIR}/build/runtime-shim/ps5-native-tool")
set(libc_prx "${XC2_PS5_VULKAN_DIR}/runtime/libc.prx")
set(app "${CMAKE_BINARY_DIR}/app/${XC2_PS5_TITLE_ID}")
configure_file("${XC2_PS5_DIR}/sce_sys/param.json.in" "${CMAKE_BINARY_DIR}/param.json" @ONLY)
# Loader and container constants of ps5-native-app-boilerplate (validated on firmware 6.02 and 12.70).
add_custom_command(TARGET xc2_probe POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${app}/sce_sys" "${app}/sce_module"
    COMMAND "${tool}" link --in "$<TARGET_FILE:xc2_probe>" --out "${CMAKE_BINARY_DIR}/eboot.elf"
            --stub-dir "${PS5_PAYLOAD_SDK}/target/lib"
            --stub "${CMAKE_BINARY_DIR}/link/stubs/libSceAgc.so"
            --stub "${CMAKE_BINARY_DIR}/link/stubs/libSceAgcDriver.so"
            --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name eboot.elf
    COMMAND "${tool}" self --sign --in "${CMAKE_BINARY_DIR}/eboot.elf" --out "${app}/eboot.bin" --magic 0x1D3D154F
    COMMAND "${tool}" self --inspect --file "${app}/eboot.bin"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_BINARY_DIR}/param.json" "${app}/sce_sys/param.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${XC2_PS5_DIR}/sce_sys/icon0.png" "${app}/sce_sys/icon0.png"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${libc_prx}" "${app}/sce_module/libc.prx"
    COMMENT "Staging PS5 title folder ${app}"
    VERBATIM)
