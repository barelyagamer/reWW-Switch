# reSOT for Nintendo Switch (Horizon, aarch64): a homebrew NRO of one Xbox
# target, built with devkitPro (devkitA64, libnx, deko3d).
#
# Modelled on street2-nx's switch/ host (xsaja), adapted to reSOT's runtime:
#
#   - the lifted C (source/<target>/gen) and the shared Xbox runtime
#     (port/third_party/xboxrecomp) are compiled exactly as for Android, the
#     other arm64 host;
#   - the runtime's Win32 primitives run on libnx: guest memory is one 4 GB
#     virtmem reservation backed by heap blocks mapped as code memory
#     (src/memory_switch.c), as street2-nx's runtime does;
#   - the native NV2A renderer (kernel/nv2a_hw_native.inc) is unchanged: it is
#     written against SDL3's GPU API, which this host implements on deko3d
#     (src/sdl_gpu_deko3d.cpp). Its SPIR-V becomes GLSL (SPIRV-Cross) and DKSH
#     (uam) at run time, cached on the SD card;
#   - input is libnx HID, audio the audio renderer (audren).
#
# Configure (port/switch/build.sh does this):
#   cmake -S port/switch -B build-switch -G Ninja \
#     -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Switch.cmake -DRESOT_TARGET=xbox-retail
#
# The default.xbe is not embedded: the NRO reads and checks the user's own
# from the game folder on the SD card (sdmc:/switch/reWW/game).
cmake_minimum_required(VERSION 3.22)

# ccache for every compiler, before project() so it reaches try_compile too.
find_program(RESOT_CCACHE ccache)
if(RESOT_CCACHE)
    set(CMAKE_C_COMPILER_LAUNCHER "${RESOT_CCACHE}" CACHE STRING "")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${RESOT_CCACHE}" CACHE STRING "")
endif()

project(reSOT_switch C CXX ASM)

if(NOT NINTENDO_SWITCH)
    message(FATAL_ERROR "Configure with -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Switch.cmake")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

get_filename_component(RESOT_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(HOST "${CMAKE_CURRENT_LIST_DIR}")
set(RT "${RESOT_ROOT}/port/third_party/xboxrecomp/src")

set(RESOT_TARGET "xbox-retail" CACHE STRING "Target to build: xbox-demo or xbox-retail")
set_property(CACHE RESOT_TARGET PROPERTY STRINGS xbox-demo xbox-retail)
if(NOT RESOT_TARGET MATCHES "^(xbox-demo|xbox-retail)$")
    message(FATAL_ERROR "Set -DRESOT_TARGET=xbox-demo or -DRESOT_TARGET=xbox-retail")
endif()
if(RESOT_TARGET STREQUAL "xbox-demo")
    set(RESOT_RUNTIME_DEFINE RESOT_RUNTIME_DEMO)
else()
    set(RESOT_RUNTIME_DEFINE RESOT_RUNTIME_RETAIL)
endif()

# Third-party sources for the deko3d path. The defaults are the copies
# street2-nx vendors (switch-reference/third_party, beside this checkout):
# SDL3's headers (the API the renderer is written against; no SDL code is
# linked), SPIRV-Cross, glslang and uam.
set(RESOT_SWITCH_THIRD_PARTY "${RESOT_ROOT}/../switch-reference/third_party" CACHE PATH
    "Folder with sdl3, SPIRV-Cross, glslang and uam sources")
set(THIRD "${RESOT_SWITCH_THIRD_PARTY}")
foreach(dep sdl3/include/SDL3/SDL_gpu.h SPIRV-Cross/spirv_glsl.cpp glslang/CMakeLists.txt uam/uam_api.h)
    if(NOT EXISTS "${THIRD}/${dep}")
        message(FATAL_ERROR "Missing ${THIRD}/${dep}: set -DRESOT_SWITCH_THIRD_PARTY")
    endif()
endforeach()

# The host shaders: SPIR-V from the shared HLSL (tools/build-native-shaders.py
# --spirv-only), compiled by a host glslangValidator. build.sh builds that tool
# from the same glslang sources and passes its path.
set(RESOT_GLSLANG_VALIDATOR "" CACHE FILEPATH "Host glslangValidator with HLSL (build.sh builds one)")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(native_shaders "${CMAKE_BINARY_DIR}/native-shaders")
if(NOT RESOT_GLSLANG_VALIDATOR)
    message(FATAL_ERROR "Set -DRESOT_GLSLANG_VALIDATOR (port/switch/build.sh builds it)")
endif()
add_custom_command(OUTPUT "${native_shaders}/nv2a_native_shaders.h"
    COMMAND "${Python3_EXECUTABLE}" "${RESOT_ROOT}/tools/build-native-shaders.py"
            --spirv-only --glslang "${RESOT_GLSLANG_VALIDATOR}" --output "${native_shaders}"
    DEPENDS "${RESOT_ROOT}/tools/build-native-shaders.py"
            "${RESOT_ROOT}/tools/native-vertex-source.py"
            "${RESOT_ROOT}/tools/check-hlsl.py"
            "${RT}/kernel/nv2a_hw_d3d11.inc"
    VERBATIM)
add_custom_target(resot_native_shaders DEPENDS "${native_shaders}/nv2a_native_shaders.h")

# ── deko3d shader toolchain: SPIRV-Cross (SPIR-V to GLSL), uam (GLSL to DKSH),
# glslang (GLSL to SPIR-V for the renderer's translated vertex programs) ─────
set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)
add_subdirectory("${THIRD}/glslang" "${CMAKE_BINARY_DIR}/glslang" EXCLUDE_FROM_ALL)
add_subdirectory("${THIRD}/uam" "${CMAKE_BINARY_DIR}/uam" EXCLUDE_FROM_ALL)
set(SPVC "${THIRD}/SPIRV-Cross")
add_library(resot_spirv_cross STATIC
    ${SPVC}/spirv_cross.cpp ${SPVC}/spirv_parser.cpp ${SPVC}/spirv_cross_parsed_ir.cpp
    ${SPVC}/spirv_cfg.cpp ${SPVC}/spirv_glsl.cpp)
target_include_directories(resot_spirv_cross PUBLIC "${SPVC}")
target_compile_options(resot_spirv_cross PRIVATE -O2 -w)

# reWW's shader compiler front (port/render), with the Switch's glslang and
# no SPIRV-Tools optimiser (resot_optimize_fragment returns NULL: the
# reference fragment path, which shader_compiler.h allows).
add_library(resot_shader_compiler STATIC "${HOST}/src/shader_compiler_switch.cpp")
target_include_directories(resot_shader_compiler PUBLIC "${RESOT_ROOT}/port/render")
target_include_directories(resot_shader_compiler PRIVATE "${THIRD}/glslang")
target_link_libraries(resot_shader_compiler PRIVATE glslang glslang-default-resource-limits)

# ── the shared runtime, as the Android build lists it ─────────
set(RUNTIME_SOURCES
    # first: the lifted code's thread-locals (-mtls-size=12) must sit in the first 4 KB
    # of the TLS block, ahead of the LTO partitions' thread-locals (RESOT_PIN_REGS build)
    ${RT}/kernel/xbox_memory_layout.c
    ${RT}/platform/win32_compat.c
    ${RT}/kernel/kernel_path.c ${RT}/kernel/kernel_pool.c ${RT}/kernel/kernel_rtl.c
    ${RT}/kernel/kernel_memory.c ${RT}/kernel/kernel_file.c ${RT}/kernel/kernel_thread.c
    ${RT}/kernel/kernel_sync.c ${RT}/kernel/kernel_hal.c ${RT}/kernel/kernel_xbox.c
    ${RT}/kernel/kernel_ob.c ${RT}/kernel/kernel_io.c ${RT}/kernel/kernel_crypto.c
    ${RT}/kernel/kernel_thunks.c ${RT}/kernel/kernel_bridge.c
    ${RT}/kernel/guest_vmem.c ${RT}/kernel/icall_feedback.c ${RT}/kernel/recomp_trace.c
    ${RT}/kernel/nv2a_pb_scan.c ${RT}/kernel/nv2a_pb_exec.c ${RT}/kernel/nv2a_vsh_interp.c
    ${RT}/kernel/nv2a_vsh_prep.c
    ${RT}/kernel/nv2a_combiner.c
    ${RT}/audio/dsound_device.c ${RT}/audio/wma_decoder.c
    ${RT}/apu/apu_core.c ${RT}/apu/apu_vp.c ${RT}/apu/apu_dsp.c ${RT}/apu/apu_mmio_hook.c
    ${RT}/usb/ohci.c ${RT}/usb/usb_gamepad.c
    ${RT}/video/video_player.c ${RT}/video/video_pump.c ${RT}/video/fb_present.c)

# The surface programs prepared before the game starts: the full list when the
# builder made one from their own game (tools/make_combiner_list.py), else the
# programs met while playing.
set(COMBINER_LIST "${HOST}/src/combiner_list.c")
if(EXISTS "${RESOT_ROOT}/source/${RESOT_TARGET}/gen/combiner_list_full.inc")
    configure_file("${RESOT_ROOT}/source/${RESOT_TARGET}/gen/combiner_list_full.inc" "${CMAKE_BINARY_DIR}/combiner_list_full.c" COPYONLY)
    set(COMBINER_LIST "${CMAKE_BINARY_DIR}/combiner_list_full.c")
endif()

# The Switch host; the scene reader, the manual overrides and the options
# (Android's: no JNI or SDL in it) are shared.
set(HOST_SOURCES
    ${HOST}/src/main_switch.c
    ${HOST}/src/memory_switch.c
    ${HOST}/src/code_blocks_switch.cpp   # the program's code and data on 2 MB pages (from renut_nx_ultimate_base)
    ${HOST}/src/mmio_switch.S
    ${HOST}/src/apu_probe_switch.c
    ${HOST}/src/mmio_direct.c
    ${HOST}/src/input_switch.c
    ${HOST}/src/audio_switch.c
    ${HOST}/src/font_switch.c
    ${HOST}/src/menu_switch.c
    ${HOST}/src/splash_switch.c
    ${HOST}/src/splash_data.S
    ${HOST}/src/prepare_switch.c
    ${HOST}/src/saverepair_switch.c
    ${HOST}/src/calltree_switch.c
    ${COMBINER_LIST}
    ${HOST}/src/pgo_switch.c
    ${HOST}/src/newlib_switch.c
    ${HOST}/src/sdl_switch.c
    ${HOST}/src/sdl_gpu_deko3d.cpp
    ${RESOT_ROOT}/port/android/src/options_android.c
    ${RESOT_ROOT}/port/android/src/host_files.c
    ${RESOT_ROOT}/port/android/src/sha256.c
    ${RESOT_ROOT}/port/windows/src/scene.c
    ${RESOT_ROOT}/port/game/recomp_manual.c
    ${RESOT_ROOT}/port/game/resot_menu_pointer.c)

set(GAME_DIR "${RESOT_ROOT}/source/${RESOT_TARGET}")
set(RESOT_INCLUDES
    "${HOST}/compat"
    "${GAME_DIR}" "${GAME_DIR}/gen"
    "${RT}" "${RT}/kernel" "${RT}/platform" "${RT}/apu" "${RT}/nv2a" "${RT}/usb"
    "${RT}/input" "${RT}/audio" "${RT}/video" "${RT}/d3d"
    "${RESOT_ROOT}/port/third_party/xboxrecomp/include/xbox"
    "${RESOT_ROOT}/port/third_party/sdl-gpu-query"
    "${RESOT_ROOT}/port/android/src"
    "${RESOT_ROOT}/port/render"
    "${THIRD}/sdl3/include"
    "${native_shaders}")
# The lifted x86 code and the runtime assume x86's arithmetic: wrapping signed
# overflow, signed char, no fused multiply-add between the guest's separate
# x87/SSE operations, and pointer type punning through MEM*().
set(RESOT_GUEST_FLAGS -fwrapv -fsigned-char -ffp-contract=off -fno-strict-aliasing)
set(RESOT_DEFINES ${RESOT_RUNTIME_DEFINE}=1 REWW_RUNTIME=1 RESOT_SWITCH=1 _GNU_SOURCE
    "RESOT_DEFAULT_ASPECT=\"16:9\"")
# reWW (2026-12-15): the guest's eax..edi and esp live in x19..x25 for good (global
# register variables, compat/switch_prelude.h) instead of thread-locals: no copies
# around the lifted code's calls and returns (console run 11: 11.5% of the lifted
# code's samples were those loads and stores). Everything compiled here keeps its
# hands off x19..x25; the libraries save and restore them like any callee-saved
# register and never call guest code. -DRESOT_PIN_REGS=OFF: thread-locals again.
option(RESOT_PIN_REGS "guest eax..edi/esp in x19..x25 (global register variables)" OFF)
set(RESOT_PIN_ARG "")
set(RESOT_PIN_FLAGS "")
if(RESOT_PIN_REGS)
    # reWW (pgopin26): x26 = the guest memory's base address; and only the files that
    # touch guest registers reserve them (RESOT_PIN_FILES below, and the lifted code).
    # The rest of the runtime, the graphics thread with it, has x19..x28 as usual
    # (nv2a_pb_exec.c: 10% fewer loads, 14% fewer stores) and saves them like a library.
    # 2026-12-28 (found in the Driv3r port): GCC 16.1's late-combine step can delete a store
    # to a pinned register that a later join of several ways still reads, in builds with a
    # profile. Off for every file that holds the guest's registers.
    set(RESOT_PIN_FLAGS -ffixed-x19 -ffixed-x20 -ffixed-x21 -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 -DRESOT_PIN_TU=1
        -fno-late-combine-instructions)
    list(APPEND RESOT_DEFINES RESOT_PIN_REGS=1)
    set(RESOT_PIN_ARG "--pinned" "--pin-base")
    message(STATUS "reWW: guest registers pinned to x19..x25, memory base to x26")
endif()

# The runtime and host alone: their compile errors before the long build of
# the lifted code (ninja resot_host_check).
add_library(resot_host_check OBJECT ${RUNTIME_SOURCES} ${HOST_SOURCES} "${GAME_DIR}/target_hooks.c" "${GAME_DIR}/direct_hooks.c" "${GAME_DIR}/native_math.c")
add_dependencies(resot_host_check resot_native_shaders)
# The runtime files that read or write guest registers, or run guest code.
set(RESOT_PIN_FILES
    "${RT}/kernel/kernel_bridge.c"
    "${RT}/kernel/xbox_memory_layout.c"
    "${RT}/kernel/recomp_trace.c"
    "${RT}/kernel/kernel_hal.c"
    "${RT}/kernel/kernel_rtl.c"
    "${RT}/kernel/kernel_sync.c"
    "${RT}/usb/ohci.c"
    "${RT}/apu/apu_core.c"
    "${HOST}/src/main_switch.c"
    "${GAME_DIR}/target_hooks.c"
    "${GAME_DIR}/direct_hooks.c"
    "${GAME_DIR}/native_math.c"
    "${RESOT_ROOT}/port/game/recomp_manual.c")
if(RESOT_PIN_REGS)
    set_property(SOURCE ${RESOT_PIN_FILES} TARGET_DIRECTORY resot_host_check APPEND PROPERTY COMPILE_OPTIONS ${RESOT_PIN_FLAGS})
endif()
target_compile_definitions(resot_host_check PRIVATE ${RESOT_DEFINES})
target_include_directories(resot_host_check PRIVATE ${RESOT_INCLUDES})
target_include_directories(resot_host_check PRIVATE "${THIRD}/uam" "${SPVC}")
# -mtp=el0 (run 24): the runtime reads the thread pointer in one instruction
# too. Every thread sets TPIDR_EL0 first (newlib_switch.c, resot_nx_set_tp:
# main and the wrapped pthread_create, which SDL's threads also use); the
# soft read was __aarch64_read_tp, 0.6% of the title thread plus the call
# around each access to the emulated registers from the kernel bridge.
target_compile_options(resot_host_check PRIVATE ${RESOT_GUEST_FLAGS} -mtp=el0 -O2
    "$<$<COMPILE_LANGUAGE:C>:-include;${HOST}/compat/switch_prelude.h>"
    "$<$<COMPILE_LANGUAGE:C>:-Wno-implicit-function-declaration>"
    "$<$<COMPILE_LANGUAGE:C>:-Wno-int-conversion>"
    "$<$<COMPILE_LANGUAGE:C>:-Wno-incompatible-pointer-types>"
    -w)

# ── the NRO ───────────────────────────────────────────────────
file(GLOB_RECURSE GEN_SOURCES CONFIGURE_DEPENDS "${GAME_DIR}/gen/*.c")
if(NOT GEN_SOURCES)
    message(WARNING "reSOT: ${RESOT_TARGET} has no lifted sources; only resot_host_check is defined")
    return()
endif()
# Lifted code: x86 arithmetic, no warnings (generated), -O2. Each file is a
# large translation unit; build.sh keeps the job count at 2 so GCC fits in RAM.
# The lifted DirectSound files are compiled from rewritten copies whose memory
# accesses go through compat/mmio_switch.h, so the audio registers reach the
# APU and AC'97 models without page-fault traps (tools/mmio_rewrite.py).
set(MMIO_DIR "${CMAKE_BINARY_DIR}/mmio-rewritten")
file(GLOB DSOUND_SOURCES "${GAME_DIR}/gen/xdk/dsound/*.c")
# Direct3D too: its register handshakes with the NV2A (vblank acknowledge,
# flush, FIFO idle) get the hardware's behaviour in src/mmio_direct.c instead
# of waiting for the runtime's polling ack thread.
file(GLOB D3D8_SOURCES "${GAME_DIR}/gen/xdk/d3d8/*.c")
list(APPEND DSOUND_SOURCES ${D3D8_SOURCES})
foreach(src ${DSOUND_SOURCES})
    get_filename_component(name "${src}" NAME)
    set(out "${MMIO_DIR}/${name}")
    add_custom_command(OUTPUT "${out}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${MMIO_DIR}"
        COMMAND "${Python3_EXECUTABLE}" -I "${HOST}/tools/mmio_rewrite.py" "${src}" "${out}"
                "${GAME_DIR}/gen/recomp_funcs.h"
        DEPENDS "${src}" "${HOST}/tools/mmio_rewrite.py"
        VERBATIM)
    list(REMOVE_ITEM GEN_SOURCES "${src}")
    list(APPEND GEN_SOURCES "${out}")
endforeach()

# The tiled aperture (0xF0000000 + P) is the contiguous window (0x80000000 + P)
# a second time; titles write GPU surfaces through one and read them through
# the other. Horizon gives no aliased mappings, so the lifted code folds the
# one onto the other in XBOX_PTR. The generated headers define XBOX_PTR, and
# their inline helpers (XMM_MEM, MMX_MEM, ...) use it as they are defined, so
# the lifted sources are compiled against a copy of recomp_types.h with that
# one line changed, written here; source/<target>/gen is not modified.
set(GENHDR "${CMAKE_BINARY_DIR}/gen-headers")
set(XBOX_PTR_LINE "#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + g_xbox_mem_offset)")
file(READ "${GAME_DIR}/gen/recomp_types.h" RECOMP_TYPES)
string(FIND "${RECOMP_TYPES}" "${XBOX_PTR_LINE}" XBOX_PTR_AT)
if(XBOX_PTR_AT LESS 0)
    message(FATAL_ERROR "recomp_types.h: the XBOX_PTR definition changed; update port/switch/CMakeLists.txt")
endif()
string(REPLACE "${XBOX_PTR_LINE}" "/* RE-SoT (Switch, port/switch/CMakeLists.txt): the tiled aperture folded onto the contiguous window. */
static inline uint32_t resot_fold_va(uint32_t a)
{
    return (a - 0xF0000000u) < 0x04000000u ? a - 0x70000000u : a;
}
#ifdef RESOT_REGS_PINNED
#define g_xbox_mem_base_ro g_pin_membase
#else
extern const uintptr_t g_xbox_mem_base_ro;
#endif
#define XBOX_PTR(addr) ((uintptr_t)resot_fold_va((uint32_t)(addr)) + g_xbox_mem_base_ro)" RECOMP_TYPES "${RECOMP_TYPES}")
# reT2T: indirect calls in a dozen instructions (compat/icall_short.h), in all three variants of the header.
option(RESOT_ICALL_SHORT "short indirect calls in the lifted code" ON)
set(ICALL_SHORT "")
if(RESOT_ICALL_SHORT)
    set(ICALL_SHORT "\n#include \"${HOST}/compat/icall_short.h\"\n")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${HOST}/compat/icall_short.h")
endif()
string(APPEND RECOMP_TYPES "${ICALL_SHORT}")
file(WRITE "${GENHDR}/recomp_types.h" "${RECOMP_TYPES}")
# Both variants read the base through g_xbox_mem_base_ro, declared const here
# (defined writable in xbox_memory_layout.c, set once before any lifted code
# runs): every guest store is volatile, and with a writable base the compiler
# reloaded it after each store. files/engine_0008.c: 331 -> 311 KB of text.
file(READ "${GAME_DIR}/gen/recomp_types.h" RECOMP_TYPES_PLAIN)
string(REPLACE "${XBOX_PTR_LINE}" "#ifdef RESOT_REGS_PINNED
#define g_xbox_mem_base_ro g_pin_membase
#else
extern const uintptr_t g_xbox_mem_base_ro;
#endif
#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + g_xbox_mem_base_ro)" RECOMP_TYPES_PLAIN "${RECOMP_TYPES_PLAIN}")
string(APPEND RECOMP_TYPES_PLAIN "${ICALL_SHORT}")
configure_file("${GAME_DIR}/gen/recomp_funcs.h" "${GENHDR}/recomp_funcs.h" COPYONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GAME_DIR}/gen/recomp_types.h")
# Force-included first: the include guards make each file's own
# #include "../recomp_funcs.h" a no-op.
# The fold made the lifted code 41% larger (files_0000.c: 404 KB of text
# against 287 KB without), an add, compare and select on every guest access,
# and the title thread runs nothing but lifted code (console run 18 profile:
# game code 52.5%, XDK libraries 19.7% of its samples). Only Direct3D, D3DX and
# XGraphics -- the code that writes GPU surfaces through the tiled aperture --
# keep it. Everything else is compiled against the original header; an access
# of theirs to the aperture finds it unmapped, and the exception handler
# (main_switch.c, resot_nx_exception) performs it at the contiguous window.
# -DRESOT_FOLD_ALL=ON folds everything again.
option(RESOT_FOLD_ALL "fold the tiled aperture in all lifted code" OFF)
# Run 28: plain (not volatile) guest memory in the unfolded files. A volatile
# access may not be kept in a register, merged or forwarded, so every x86
# stack spill and reload stayed a memory round trip; the title thread (93-97%
# busy in fights, console run 28) runs mostly this code. Loops still read
# memory each time round: tools/localize_regs.py --label-barrier makes every
# jump target a compiler barrier. Needs RESOT_LOCALIZE_REGS (the barriers are
# added there). The folded files (Direct3D, D3DX, XGraphics, MMIO-rewritten)
# keep volatile. -DRESOT_PLAIN_MEM=OFF: volatile everywhere again.
option(RESOT_PLAIN_MEM "plain (non-volatile) guest memory accesses in the unfolded lifted files" ON)
if(RESOT_PLAIN_MEM)
    foreach(m "MEM8(addr)   (*(volatile uint8_t  *)" "MEM16(addr)  (*(volatile uint16_t *)"
              "MEM32(addr)  (*(volatile uint32_t *)" "SMEM8(addr)  (*(volatile int8_t   *)"
              "SMEM16(addr) (*(volatile int16_t  *)" "SMEM32(addr) (*(volatile int32_t  *)"
              "SMEM64(addr) (*(volatile int64_t  *)" "MEMF(addr)   (*(volatile float    *)"
              "MEMD(addr)   (*(volatile double   *)")
        string(FIND "${RECOMP_TYPES_PLAIN}" "#define ${m}" at)
        if(at LESS 0)
            message(FATAL_ERROR "recomp_types.h: '#define ${m}' changed; update RESOT_PLAIN_MEM in port/switch/CMakeLists.txt")
        endif()
        string(REPLACE "(*(volatile " "(*(" plain "${m}")
        string(REPLACE "#define ${m}" "#define ${plain}" RECOMP_TYPES_PLAIN "${RECOMP_TYPES_PLAIN}")
    endforeach()
endif()
# reWW (console run 7): Direct3D/D3DX/XGraphics (18-19% of the title thread in the
# deck fight) keep the aperture fold but lose volatile: the fold header with the
# plain MEM forms, and localize_regs.py --label-barrier on them as on the unfolded
# files (loops re-read memory). The MMIO-rewritten copies (Direct3D, DirectSound)
# too: their device registers go through MMIO_R*/W* calls (compat/mmio_switch.h),
# out-of-line functions the compiler cannot move guest accesses across.
# -DRESOT_PLAIN_FOLD=OFF: the folded files volatile again.
# reWW: tools/localize_regs.py --split-mem on the plain unfolded files: MEMn(reg + off)
# as base + reg + off (one add per register value) instead of base + (uint32)(reg + off).
# -DRESOT_SPLIT_MEM=OFF: the old form.
option(RESOT_SPLIT_MEM "split guest reg+offset addressing in the plain lifted files" ON)
option(RESOT_PLAIN_FOLD "plain guest memory in the folded (Direct3D/D3DX/XGraphics) lifted files" ON)
set(GENHDR_FOLDPLAIN "${CMAKE_BINARY_DIR}/gen-headers-foldplain")
set(RECOMP_TYPES_FOLDPLAIN "${RECOMP_TYPES}")
foreach(m "MEM8(addr)   (*(volatile uint8_t  *)" "MEM16(addr)  (*(volatile uint16_t *)"
          "MEM32(addr)  (*(volatile uint32_t *)" "SMEM8(addr)  (*(volatile int8_t   *)"
          "SMEM16(addr) (*(volatile int16_t  *)" "SMEM32(addr) (*(volatile int32_t  *)"
          "SMEM64(addr) (*(volatile int64_t  *)" "MEMF(addr)   (*(volatile float    *)"
          "MEMD(addr)   (*(volatile double   *)")
    string(REPLACE "(*(volatile " "(*(" plain "${m}")
    string(REPLACE "#define ${m}" "#define ${plain}" RECOMP_TYPES_FOLDPLAIN "${RECOMP_TYPES_FOLDPLAIN}")
endforeach()
file(WRITE "${CMAKE_BINARY_DIR}/recomp_types_foldplain.tmp" "${RECOMP_TYPES_FOLDPLAIN}")
configure_file("${CMAKE_BINARY_DIR}/recomp_types_foldplain.tmp" "${GENHDR_FOLDPLAIN}/recomp_types.h" COPYONLY)
configure_file("${GAME_DIR}/gen/recomp_funcs.h" "${GENHDR_FOLDPLAIN}/recomp_funcs.h" COPYONLY)
set(GENHDR_PLAIN "${CMAKE_BINARY_DIR}/gen-headers-plain")
file(WRITE "${CMAKE_BINARY_DIR}/recomp_types_plain.tmp" "${RECOMP_TYPES_PLAIN}")
configure_file("${CMAKE_BINARY_DIR}/recomp_types_plain.tmp" "${GENHDR_PLAIN}/recomp_types.h" COPYONLY)
configure_file("${GAME_DIR}/gen/recomp_funcs.h" "${GENHDR_PLAIN}/recomp_funcs.h" COPYONLY)
set(FOLD_SOURCES "")
foreach(src ${GEN_SOURCES})
    if(RESOT_FOLD_ALL OR src MATCHES "/mmio-rewritten/" OR src MATCHES "/gen/xdk/(d3d8|d3dx8|xgraphics)/")
        list(APPEND FOLD_SOURCES "${src}")
    endif()
endforeach()
set(PLAIN_SOURCES ${GEN_SOURCES})
if(FOLD_SOURCES)
    list(REMOVE_ITEM PLAIN_SOURCES ${FOLD_SOURCES})
endif()
# Register localization (tools/localize_regs.py): the unfolded lifted sources
# are compiled from copies whose functions keep eax..edi in locals, stored
# to the thread-local globals around calls and returns. With the registers in
# globals every volatile guest store forced them back to memory and reloaded
# (3-5 memory operations per x86 instruction; console run 20: title ~22 ms a
# frame in the heaviest area). The copies mirror gen/'s folders so their own
# relative #include of recomp_funcs.h resolves. -DRESOT_LOCALIZE_REGS=OFF: off.
option(RESOT_LOCALIZE_REGS "keep x86 registers in locals in lifted functions" ON)
# Run 48 (reWW): host-replaced guest routines (see the rename block below).
set(RESOT_HLE_RENAMES "xdk/xdk_0002.c:sub_00480326" "xdk/xdk_0002.c:sub_00480280" "xdk/xdk_0002.c:sub_0047E911" "sound/sound_0001.c:sub_000D5C70" "sound/sound_0000.c:sub_000BE610")
# reWW (2026-12-23): native routines of source/xbox-retail/native_math.c, proven to leave
# the same guest memory and registers as the lifted body and to touch no register the body
# does not touch, so callers keep syncing only that body's set. tools/rename_def.py renames
# the definition alone: calls from the same file reach the native routine too.
set(RESOT_NATIVE_RENAMES "xdk/libc/libc_0003.c:sub_004893DE" "xdk/libc/libc_0003.c:sub_00489527" "sound/sound_0002.c:sub_000DE040" "unsorted/unsorted_0003.c:sub_000585F0" "unsorted/unsorted_0010.c:sub_003A3F70" "unsorted/unsorted_0006.c:sub_000A65D0" "xdk/libc/libc_0003.c:sub_004894DC" "xdk/libc/libc_0003.c:sub_00489A33" "xdk/libc/libc_0003.c:sub_0048929F" "unsorted/unsorted_0007.c:sub_000B4240" "unsorted/unsorted_0003.c:sub_0005F890" "sound/sound_0000.c:sub_000BF750" "_ext/d3d8_0000.c:sub_00490360" "_ext/d3d8_0000.c:sub_00490510" "unsorted/unsorted_0010.c:sub_003A7B50" "sound/sound_0002.c:sub_000DDBE0" "main/main_0004.c:sub_0004E280" "main/main_0004.c:sub_00048B20" "sound/sound_0002.c:sub_000DE7F0"
    # from The Two Thrones' port (2026-12-26): float to integer, a sprite's fade; the sprite buffers and the glow's limits (target_hooks.c)
    "xdk/xdk_0002.c:sub_0047F548" "unsorted/unsorted_0016.c:sub_0045B770" "sound/sound_0000.c:sub_000C67A0" "sound/sound_0001.c:sub_000D1B90")
# reWW (2026-12-14): native routines in the MMIO-rewritten Direct3D copy
# (localized/_ext/<file>), source/xbox-retail/target_hooks.c.
set(RESOT_HLE_EXT_RENAMES "d3d8_0000.c:sub_00492330" "d3d8_0001.c:sub_0049AD90" "d3d8_0000.c:sub_00493F80")
if(RESOT_PLAIN_MEM AND NOT RESOT_LOCALIZE_REGS)
    message(FATAL_ERROR "RESOT_PLAIN_MEM needs RESOT_LOCALIZE_REGS (its label barriers keep loops reading memory)")
endif()
if(RESOT_LOCALIZE_REGS)
    set(LOCAL_DIR "${CMAKE_BINARY_DIR}/localized")
    configure_file("${GENHDR_PLAIN}/recomp_funcs.h" "${LOCAL_DIR}/recomp_funcs.h" COPYONLY)
    configure_file("${GENHDR_PLAIN}/recomp_types.h" "${LOCAL_DIR}/recomp_types.h" COPYONLY)
    # Run 23: the folded files (Direct3D, D3DX, XGraphics, the MMIO-rewritten
    # DirectSound/Direct3D copies) too -- Direct3D was 13% of the title
    # thread's samples (console run 22). Copies from outside gen/ go to
    # localized/_ext/, whose parent holds recomp_funcs.h for their include.
    set(LOCALIZED_SOURCES "")
    set(LOCALIZED_FOLD "")
    set(FOLDPLAIN_SOURCES "")
    # reWW (console run 8 profile): tools/callsum.py lists the registers each lifted
    # function's whole call tree can touch; a direct call to one of those syncs only
    # them instead of all seven (localize_regs.py --call-summary). Hook targets,
    # indirect calls and host callees keep the full sync. -DRESOT_CALL_SUMMARY=OFF: off.
    option(RESOT_CALL_SUMMARY "sync only the registers a direct callee can touch" ON)
    option(RESOT_PREFETCH_RULES "memory look-ahead rules in lifted loops" ON)
    set(PF_DEP "")
    if(RESOT_PREFETCH_RULES AND EXISTS "${GAME_DIR}/prefetch_rules.txt")
        set(PF_DEP "${GAME_DIR}/prefetch_rules.txt")
    endif()
    set(CALLSUM_ARG "")
    set(CALLSUM_DEP "")
    if(RESOT_CALL_SUMMARY)
        set(CALLSUM "${CMAKE_BINARY_DIR}/callsum.txt")
        file(GLOB_RECURSE CALLSUM_GEN "${GAME_DIR}/gen/*.c")
        set(CALLSUM_RENAMED "")
        foreach(pair ${RESOT_HLE_RENAMES})
            string(REGEX REPLACE "^.*:" "" fn "${pair}")
            list(APPEND CALLSUM_RENAMED "${fn}")
        endforeach()
        # Native routines that run either the lifted body or a fast path touching
        # only registers the body touches as well.
        foreach(pair ${RESOT_HLE_EXT_RENAMES} ${RESOT_NATIVE_RENAMES})
            string(REGEX REPLACE "^.*:" "" fn "${pair}")
            list(APPEND CALLSUM_RENAMED "${fn}+esp")
        endforeach()
        add_custom_command(OUTPUT "${CALLSUM}"
            COMMAND "${Python3_EXECUTABLE}" -I "${HOST}/tools/callsum.py" "${GAME_DIR}/gen" "${CALLSUM}" ${CALLSUM_RENAMED}
            DEPENDS "${HOST}/tools/callsum.py" "${HOST}/tools/localize_regs.py" ${CALLSUM_GEN}
            VERBATIM)
        set(CALLSUM_ARG "--call-summary=${CALLSUM}")
        set(CALLSUM_DEP "${CALLSUM}")
    endif()
    # reWW (ship fight): tools/xmmlive.py finds, for the whole program, which xmm
    # registers anybody still reads after each call and return; localize_regs.py then
    # leaves out the other stores and loads. It reads the pointers and jump tables in
    # the player's own default.xbe; without that file the step is off.
    # RESOT_XMM_TRAP (test builds): dropped values become marked NaNs, uses are checked.
    option(RESOT_XMM_LIVE "leave out xmm stores nobody reads (OFF until the trap build has passed)" OFF)
    option(RESOT_XMM_TRAP "test build: trap any use of a left-out xmm value" OFF)
    set(RESOT_XBE_FILE "${RESOT_ROOT}/../devdata/ww-game/default.xbe" CACHE FILEPATH "default.xbe, read by tools/xmmlive.py")
    if(RESOT_XMM_LIVE AND RESOT_CALL_SUMMARY AND EXISTS "${RESOT_XBE_FILE}")
        set(XMMLIVE "${CMAKE_BINARY_DIR}/xmmlive.txt")
        file(GLOB_RECURSE XMMLIVE_GEN "${GAME_DIR}/gen/*.c")
        file(GLOB XMMLIVE_HOOKS "${GAME_DIR}/*.c" "${RESOT_ROOT}/port/game/*.c")
        add_custom_command(OUTPUT "${XMMLIVE}"
            COMMAND "${Python3_EXECUTABLE}" -I "${HOST}/tools/xmmlive.py" "${XMMLIVE}" --gen "${GAME_DIR}/gen"
                    --host ${XMMLIVE_HOOKS} "${HOST}/src" "${RT}" --xbe "${RESOT_XBE_FILE}"
            DEPENDS "${HOST}/tools/xmmlive.py" ${XMMLIVE_GEN} ${XMMLIVE_HOOKS}
            VERBATIM)
        set(CALLSUM_ARG ${CALLSUM_ARG} "--xmm-live=${XMMLIVE}")
        if(RESOT_XMM_TRAP)
            list(APPEND CALLSUM_ARG "--xmm-trap")
        endif()
        set(CALLSUM_DEP ${CALLSUM_DEP} "${XMMLIVE}" "${HOST}/tools/xmmlive.py")
    else()
        message(STATUS "xmm liveness: off")
    endif()
    # reWW: tools/fpdelta.py gives each function's x87 stack depth change, so the
    # whole-function x87 rewrite (--fp-cfg) also takes functions with direct calls:
    # the stack is written back before a call and the callee's results read after.
    option(RESOT_FP_CALLS "fp-cfg across direct calls (tools/fpdelta.py)" ON)
    if(RESOT_FP_CALLS)
        set(FPDELTA "${CMAKE_BINARY_DIR}/fpdelta.txt")
        file(GLOB_RECURSE FPDELTA_GEN "${GAME_DIR}/gen/*.c")
        file(GLOB FPDELTA_HOST "${GAME_DIR}/*.c" "${GAME_DIR}/fp_depths.txt")
        set(FPDELTA_NATIVE "")
        foreach(f ${FPDELTA_HOST})
            file(STRINGS "${f}" defs REGEX "^void sub_[0-9A-Fa-f]+\\(void\\)")
            foreach(d ${defs})
                string(REGEX MATCH "sub_[0-9A-Fa-f]+" fn "${d}")
                list(APPEND FPDELTA_NATIVE "${fn}")
            endforeach()
        endforeach()
        add_custom_command(OUTPUT "${FPDELTA}"
            COMMAND "${Python3_EXECUTABLE}" -I "${HOST}/tools/fpdelta.py" "${GAME_DIR}/gen" "${FPDELTA}" ${FPDELTA_NATIVE}
            DEPENDS "${HOST}/tools/fpdelta.py" "${HOST}/tools/fp_static.py" ${FPDELTA_GEN} ${FPDELTA_HOST}
            VERBATIM)
        set(CALLSUM_ARG ${CALLSUM_ARG} "--fp-deltas=${FPDELTA}")
        set(CALLSUM_DEP ${CALLSUM_DEP} "${FPDELTA}")
    endif()
    foreach(src ${PLAIN_SOURCES} ${FOLD_SOURCES})
        list(FIND FOLD_SOURCES "${src}" is_fold)
        file(RELATIVE_PATH rel "${GAME_DIR}/gen" "${src}")
        if(rel MATCHES "^recomp_(dispatch|stubs_unresolved)\\.c$" OR (NOT rel MATCHES "/" AND NOT rel MATCHES "^\\.\\."))
            if(is_fold GREATER -1)
                list(APPEND LOCALIZED_FOLD "${src}")
            else()
                list(APPEND LOCALIZED_SOURCES "${src}")
            endif()
            continue()
        endif()
        if(rel MATCHES "^\\.\\.")
            get_filename_component(name "${src}" NAME)
            set(rel "_ext/${name}")
        endif()
        set(out "${LOCAL_DIR}/${rel}")
        get_filename_component(outdir "${out}" DIRECTORY)
        set(barrier_arg "")
        if(RESOT_PLAIN_MEM AND is_fold EQUAL -1)
            set(barrier_arg "--label-barrier")
            if(RESOT_SPLIT_MEM)
                set(barrier_arg "--label-barrier;--split-mem")
            endif()
            # reWW: memory look-ahead rules (source/xbox-retail/prefetch_rules.txt;
            # -DRESOT_PREFETCH_RULES=OFF: none).
            if(RESOT_PREFETCH_RULES AND EXISTS "${GAME_DIR}/prefetch_rules.txt")
                list(APPEND barrier_arg "--prefetch-rules=${GAME_DIR}/prefetch_rules.txt")
            endif()
        endif()
        if(RESOT_PLAIN_FOLD AND is_fold GREATER -1)
            set(barrier_arg "--label-barrier;--keep-xbox-ptr")
            list(APPEND FOLDPLAIN_SOURCES "${out}")
        endif()
        set(rename_cmd "")
        foreach(pair ${RESOT_NATIVE_RENAMES})
            string(REPLACE ":" ";" parts "${pair}")
            list(GET parts 0 nrel)
            list(GET parts 1 nfn)
            if(nrel STREQUAL rel)
                list(APPEND rename_cmd ${nfn})
            endif()
        endforeach()
        if(rename_cmd)
            set(rename_cmd COMMAND "${Python3_EXECUTABLE}" -I "${HOST}/tools/rename_def.py" "${out}" ${rename_cmd})
        endif()
        add_custom_command(OUTPUT "${out}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${outdir}"
            COMMAND "${Python3_EXECUTABLE}" -I "${HOST}/tools/localize_regs.py" "${src}" "${out}" ${barrier_arg} --fp-static --fp-cfg --fp-fast-round --xmm --xmm-vec ${CALLSUM_ARG} ${RESOT_PIN_ARG}
            ${rename_cmd}
            DEPENDS "${src}" "${HOST}/tools/localize_regs.py" "${HOST}/tools/fp_static.py" "${HOST}/tools/fix_flag_joins.py" ${CALLSUM_DEP} ${PF_DEP}
            VERBATIM)
        if(is_fold GREATER -1)
            list(APPEND LOCALIZED_FOLD "${out}")
        else()
            list(APPEND LOCALIZED_SOURCES "${out}")
        endif()
    endforeach()
    list(REMOVE_ITEM GEN_SOURCES ${PLAIN_SOURCES} ${FOLD_SOURCES})
    list(APPEND GEN_SOURCES ${LOCALIZED_SOURCES} ${LOCALIZED_FOLD})
    set(PLAIN_SOURCES ${LOCALIZED_SOURCES})
    set(FOLD_SOURCES ${LOCALIZED_FOLD})
endif()
list(LENGTH FOLD_SOURCES FOLD_COUNT)
list(LENGTH PLAIN_SOURCES PLAIN_COUNT)
message(STATUS "lifted sources: ${FOLD_COUNT} with the aperture fold, ${PLAIN_COUNT} without")
# -mtls-size=12 (run 29): the lifted code's thread-locals (g_eax.., g_seh_ebp)
# are in the first 4 KB of the TLS block (kernel_bridge.c's 64 KB path buffer
# no longer in front of them), so each access is add+ldr, not add+add+ldr.
# The link fails ("relocation truncated") if one moves past 4 KB.
set_source_files_properties(${FOLD_SOURCES} PROPERTIES COMPILE_OPTIONS
    "-O2;-w;-fomit-frame-pointer;-fno-math-errno;-mtp=el0;-mtls-size=12;-DRECOMP_GENERATED_CODE;-include;${GENHDR}/recomp_funcs.h")
if(FOLDPLAIN_SOURCES)
    list(LENGTH FOLDPLAIN_SOURCES FOLDPLAIN_COUNT)
    message(STATUS "folded lifted sources with plain memory: ${FOLDPLAIN_COUNT}")
    set_source_files_properties(${FOLDPLAIN_SOURCES} PROPERTIES COMPILE_OPTIONS
        "-O2;-w;-fomit-frame-pointer;-fno-math-errno;-mtp=el0;-mtls-size=12;-DRECOMP_GENERATED_CODE;-include;${GENHDR_FOLDPLAIN}/recomp_funcs.h")
endif()
if(PLAIN_SOURCES)
    set_source_files_properties(${PLAIN_SOURCES} PROPERTIES COMPILE_OPTIONS
        "-O2;-w;-fomit-frame-pointer;-fno-math-errno;-mtp=el0;-mtls-size=12;-DRECOMP_GENERATED_CODE;-include;${GENHDR_PLAIN}/recomp_funcs.h")
endif()

# Run 48 (reWW): guest routines replaced by host code in target_hooks.c
# without a relift. The one lifted file that defines sub_X compiles it as
# sub_X_gen (a macro on that file only: its own calls go straight to the
# generated body); every other caller and the dispatch table reach the hook,
# which falls back to sub_X_gen. "file:function", file relative to gen/.
foreach(pair ${RESOT_HLE_RENAMES})
    string(REPLACE ":" ";" parts "${pair}")
    list(GET parts 0 rel)
    list(GET parts 1 fn)
    file(STRINGS "${GAME_DIR}/gen/${rel}" hit REGEX "^void ${fn}\\(void\\)$")
    if(NOT hit)
        message(FATAL_ERROR "RESOT_HLE_RENAMES: ${fn} is not defined in gen/${rel}")
    endif()
    if(RESOT_LOCALIZE_REGS)
        set(src "${LOCAL_DIR}/${rel}")
    else()
        set(src "${GAME_DIR}/gen/${rel}")
    endif()
    set_property(SOURCE "${src}" APPEND PROPERTY COMPILE_DEFINITIONS "${fn}=${fn}_gen")
endforeach()
if(RESOT_LOCALIZE_REGS)
    foreach(pair ${RESOT_HLE_EXT_RENAMES})
        string(REPLACE ":" ";" parts "${pair}")
        list(GET parts 0 file)
        list(GET parts 1 fn)
        set_property(SOURCE "${LOCAL_DIR}/_ext/${file}" APPEND PROPERTY COMPILE_DEFINITIONS "${fn}=${fn}_gen")
    endforeach()
endif()

# reWW: port/game/recomp_manual.c puts a memo in front of the generated lookup.
set_property(SOURCE "${GAME_DIR}/gen/recomp_dispatch.c" APPEND PROPERTY COMPILE_DEFINITIONS "recomp_lookup=recomp_lookup_search")
add_executable(reWW $<TARGET_OBJECTS:resot_host_check> ${GEN_SOURCES})
add_dependencies(reWW resot_native_shaders)
target_compile_definitions(reWW PRIVATE ${RESOT_DEFINES})
target_include_directories(reWW PRIVATE ${RESOT_INCLUDES})
target_compile_options(reWW PRIVATE ${RESOT_GUEST_FLAGS} ${RESOT_PIN_FLAGS}
    "-include;${HOST}/compat/switch_prelude.h")
find_library(RESOT_ZLIB NAMES z HINTS "$ENV{DEVKITPRO}/portlibs/switch/lib" /opt/devkitpro/portlibs/switch/lib REQUIRED)
target_link_libraries(reWW PRIVATE
    resot_shader_compiler resot_spirv_cross uamlib
    glslang glslang-default-resource-limits
    deko3d nx stdc++ m ${RESOT_ZLIB})
# The boot splash picture is assembled into the NRO (splash_data.S .incbin).
set_source_files_properties(${HOST}/src/splash_data.S PROPERTIES
    COMPILE_OPTIONS "-Wa,-I${HOST}"
    OBJECT_DEPENDS "${HOST}/splash.rgb.z")
get_filename_component(_resot_zlib_dir "${RESOT_ZLIB}" DIRECTORY)
set_source_files_properties(${HOST}/src/splash_switch.c PROPERTIES
    INCLUDE_DIRECTORIES "${_resot_zlib_dir}/../include")
# Keep the code of the lifted program near itself: no section GC needed, but
# a link map helps place crash addresses (logs give PC offsets from the NRO).
# A deko3d or libnx abort is logged with the last GPU commands and exits
# cleanly (sdl_gpu_deko3d.cpp __wrap_diagAbortWithResult).
option(RESOT_MEMSTAT "diagnostic: memcmp/memcpy bytes per call site" OFF)
if(RESOT_MEMSTAT)
    target_compile_definitions(resot_host_check PRIVATE RESOT_MEMSTAT=1)
    target_link_options(reWW PRIVATE "-Wl,--wrap=memcmp" "-Wl,--wrap=memcpy" "-Wl,--wrap=memmove")
endif()
option(RESOT_LOCKSTAT "diagnostic: the title thread's blocked lock takes" OFF)
if(RESOT_LOCKSTAT)
    target_compile_definitions(resot_host_check PRIVATE RESOT_LOCKSTAT=1)
    target_link_options(reWW PRIVATE "-Wl,--wrap=mutexLock" "-Wl,--wrap=rmutexLock")
endif()
target_link_options(reWW PRIVATE "-Wl,-Map,${CMAKE_BINARY_DIR}/reWW.map" "-Wl,--wrap=diagAbortWithResult" "-Wl,--wrap=condvarWaitTimeout" "-Wl,--wrap=nvGpuChannelGetErrorNotification" "-Wl,--wrap=nvGpuChannelGetErrorInfo" "-Wl,--wrap=nvGpuChannelKickoff" "-Wl,--wrap=nvGpuChannelAppendEntry" "-Wl,--wrap=pthread_create")

# Profile-guided optimisation (the method of the Renut 360 ports,
# renut_nx_ultimate_base docs/building.md section 4; their biggest single CPU
# gain: SASRT's render and game threads -20 %). One build folder of its own
# (build-switch-pgo), configured twice:
#   1. -DRESOT_PGO=generate: an instrumented NRO; play it (console or Ryujinx):
#      it streams its branch counts to sdmc:/switch/reWW/pgo/ (pgo_switch.c).
#   2. python3 port/switch/tools/pgo_merge.py <stream> : .gcda files in
#      RESOT_PGO_DIR (gcov-tool merge-stream, then the summary filled in).
#   3. -DRESOT_PGO=use in the same folder: the optimised NRO.
# The counts were taken without atomic updates (several threads run the same
# code): -fprofile-correction smooths the few lost increments. Code the session
# did not run is compiled as without a profile (-fprofile-partial-training);
# functions changed since the instrumented build keep no profile. With a
# profile the lifted code's inliner limits are raised as sa2-nx measured
# (max-inline-insns-auto 64, inline-unit-growth 12).
set(RESOT_PGO "" CACHE STRING "Profile-guided optimisation: empty, generate or use")
set(RESOT_PGO_DIR "${RESOT_ROOT}/pgo" CACHE PATH "Folder of the PGO profile (.gcda files)")
if(RESOT_PGO STREQUAL "generate")
    set(_resot_pgo "-fprofile-generate=${RESOT_PGO_DIR}" "-fprofile-prefix-path=${CMAKE_BINARY_DIR}"
                   -fno-profile-values -fprofile-update=single -fprofile-info-section=gcov_info)
    target_compile_definitions(resot_host_check PRIVATE RESOT_PGO_GENERATE=1)
elseif(RESOT_PGO STREQUAL "use")
    file(GLOB _resot_pgo_gcda "${RESOT_PGO_DIR}/*.gcda")
    if(NOT _resot_pgo_gcda)
        message(FATAL_ERROR "RESOT_PGO=use: no profile in ${RESOT_PGO_DIR}")
    endif()
    set(_resot_pgo "-fprofile-use=${RESOT_PGO_DIR}" "-fprofile-prefix-path=${CMAKE_BINARY_DIR}"
                   -fprofile-correction -fno-profile-values -fprofile-partial-training
                   -Wno-missing-profile -Wno-coverage-mismatch)
    set_property(SOURCE ${GEN_SOURCES} APPEND PROPERTY COMPILE_OPTIONS
                 --param=max-inline-insns-auto=64 --param=inline-unit-growth=12)
    # The blocks the sessions never ran moved out of each function
    # (.text.unlikely): the lifted functions are long and mostly cold paths,
    # so their hot parts sit closer together in the instruction cache. Off by
    # default on AArch64 even with a profile.
    option(RESOT_PGO_PARTITION "-freorder-blocks-and-partition on the lifted code (RESOT_PGO=use)" ON)
    if(RESOT_PGO_PARTITION)
        set_property(SOURCE ${GEN_SOURCES} APPEND PROPERTY COMPILE_OPTIONS -freorder-blocks-and-partition)
    endif()
elseif(RESOT_PGO)
    message(FATAL_ERROR "RESOT_PGO must be empty, generate or use (got ${RESOT_PGO})")
endif()
# Link-time optimisation of the runtime and the host (the executor, the
# kernel bridge, the APU, the options), from the Renut ports' release builds:
# compiled to GIMPLE and optimised as one program at the link. The lifted
# code stays out (its translation units are large for an 8 GB Mac). Two files
# define --wrap's __wrap_ functions, which the link must see as ordinary
# definitions: they stay out of LTO, as Renut's threading_switch.cpp and
# switch_perf.cpp do. The link repeats the guest flags (the LTRANS stage must
# not fuse what the compile stage kept apart).
option(RESOT_LTO "Link-time optimisation of the runtime and host" OFF)
if(RESOT_LTO)
    target_compile_options(resot_host_check PRIVATE "$<$<COMPILE_LANGUAGE:C,CXX>:-flto;-fno-fat-lto-objects>")
    set_property(SOURCE "${HOST}/src/newlib_switch.c" "${HOST}/src/sdl_gpu_deko3d.cpp"
                 TARGET_DIRECTORY resot_host_check APPEND PROPERTY COMPILE_OPTIONS -fno-lto)
    target_link_options(reWW PRIVATE -flto=2 -flto-partition=balanced -O2 -mtp=el0 ${RESOT_GUEST_FLAGS})
    # reWW (2026-12-15): with RESOT_PIN_REGS the LTO build stopped at the first guest
    # code (Ryujinx stack overflow, nested faults) while the same build without LTO ran.
    # The files that read or write the guest registers stay out of LTO.
    if(RESOT_PIN_REGS)
        set_property(SOURCE ${RESOT_PIN_FILES}
            TARGET_DIRECTORY resot_host_check APPEND PROPERTY COMPILE_OPTIONS -fno-lto)
    endif()
    message(STATUS "reSOT: LTO of the runtime and host")
endif()
if(RESOT_PGO)
    foreach(t resot_host_check reWW)
        target_compile_options(${t} PRIVATE "$<$<COMPILE_LANGUAGE:C,CXX>:${_resot_pgo}>")
    endforeach()
    target_link_options(reWW PRIVATE ${_resot_pgo})
    message(STATUS "reSOT: PGO ${RESOT_PGO} (${RESOT_PGO_DIR})")
endif()

# reT2T diagnosis: the memory accesses of the drawing code and of the title thread's Direct3D hooks (src/memtrace_switch.c).
option(RESOT_MEMTRACE "diagnostic: record the drawing code's memory accesses" OFF)
if(RESOT_MEMTRACE)
    target_sources(resot_host_check PRIVATE "${HOST}/src/memtrace_switch.c")
    set_property(SOURCE "${HOST}/src/memtrace_switch.c" TARGET_DIRECTORY resot_host_check APPEND PROPERTY COMPILE_OPTIONS -fno-lto)
    set_property(SOURCE "${RT}/kernel/nv2a_pb_scan.c" "${RT}/kernel/nv2a_pb_exec.c" "${RT}/kernel/nv2a_vsh_interp.c"
                 "${HOST}/src/sdl_gpu_deko3d.cpp" "${GAME_DIR}/direct_hooks.c" "${GAME_DIR}/native_math.c"
                 TARGET_DIRECTORY resot_host_check APPEND PROPERTY COMPILE_OPTIONS
                 -fsanitize=thread -fno-lto -g "-include${HOST}/compat/memtrace_pre.h")
    target_link_options(reWW PRIVATE "-Wl,--wrap=memcmp" "-Wl,--wrap=memcpy" "-Wl,--wrap=memmove" "-Wl,--wrap=memset")
    option(RESOT_MEMTRACE_ALL "diagnostic: the lifted code's memory accesses too" OFF)
    if(RESOT_MEMTRACE_ALL)
        set_property(SOURCE ${GEN_SOURCES} "${GAME_DIR}/target_hooks.c" APPEND PROPERTY COMPILE_OPTIONS -fsanitize=thread -O1 -g1 "-include${HOST}/compat/memtrace_pre.h")
    endif()
endif()

nx_generate_nacp(OUTPUT "${CMAKE_BINARY_DIR}/reWW.nacp"
    NAME "Warrior Within" AUTHOR "Barely A Gamer (port), based on reWW by FulGerNet" VERSION "2.2")
if(EXISTS "${HOST}/icon.jpg")
    nx_create_nro(reWW NACP "${CMAKE_BINARY_DIR}/reWW.nacp" ICON "${HOST}/icon.jpg")
else()
    nx_create_nro(reWW NACP "${CMAKE_BINARY_DIR}/reWW.nacp")
endif()
