cmake_minimum_required(VERSION 3.25)
project(spidermansd_switch2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)

# Paths can be overridden on the cmake command line, e.g. -DREX_SDK_DIR=/path/to/rexglue-sdk
if (NOT DEFINED REX_SDK_DIR)
  set(REX_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../rexglue-sdk")
endif ()
get_filename_component(REX_SDK_DIR "${REX_SDK_DIR}" ABSOLUTE)
if (NOT DEFINED REX_SDK_BUILD_DIR)
  set(REX_SDK_BUILD_DIR "${REX_SDK_DIR}/out/build-switch2-arm64")
endif ()
get_filename_component(REX_SDK_BUILD_DIR "${REX_SDK_BUILD_DIR}" ABSOLUTE)
set(REX_SDK_LIB_DIR "${REX_SDK_DIR}/out/switch2-arm64")

include("${CMAKE_CURRENT_SOURCE_DIR}/generated/default/sources.cmake")
set(DEFAULT_RECOMP_SOURCES ${GENERATED_SOURCES})

include("${CMAKE_CURRENT_SOURCE_DIR}/generated/gamelogic/sources.cmake")
set(GAMELOGIC_RECOMP_SOURCES ${GENERATED_SOURCES})

# Common include dirs for recompiled PPC code
set(RECOMP_INCLUDES
  "${REX_SDK_DIR}/include"
  "${REX_SDK_BUILD_DIR}/include"
  "${REX_SDK_DIR}/thirdparty/simde"
  "${REX_SDK_DIR}/thirdparty/simde/simde"
  "${REX_SDK_DIR}/thirdparty/spdlog/include"
  "${REX_SDK_DIR}/thirdparty/xxHash"
  "${REX_SDK_DIR}/thirdparty/imgui"
)

# 1. default.xex recompiled library + game_fixes.cpp
add_library(spidermansd_default STATIC
  ${DEFAULT_RECOMP_SOURCES}
  src/game_fixes.cpp
)
target_include_directories(spidermansd_default PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/generated/default"
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  ${RECOMP_INCLUDES}
)
target_compile_definitions(spidermansd_default PRIVATE
  REX_PHYSICAL_OFFSET_IN_CODE=0
  NDEBUG
)
target_compile_options(spidermansd_default PRIVATE
  -O3 -fno-math-errno -fno-strict-aliasing -fno-char8_t -Wno-attributes -Wno-unused-variable
  "-include" "${CMAKE_CURRENT_SOURCE_DIR}/src/gcc_compat.h" -Wno-unused-but-set-variable
  -Wno-unused-label -Wno-shadow -Wno-sign-compare -Wno-overflow -Wno-shift-count-overflow
)
target_precompile_headers(spidermansd_default PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/generated/default/spidermansd_pch.h"
)

# 2. data/gamelogic.dll recompiled library (statically linked into the NRO!)
add_library(spidermansd_gamelogic STATIC
  ${GAMELOGIC_RECOMP_SOURCES}
)
target_include_directories(spidermansd_gamelogic PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/generated/gamelogic"
  ${RECOMP_INCLUDES}
)
target_compile_definitions(spidermansd_gamelogic PRIVATE
  REX_PHYSICAL_OFFSET_IN_CODE=0
  NDEBUG
)
target_compile_options(spidermansd_gamelogic PRIVATE
  -O3 -fno-math-errno -fno-strict-aliasing -fno-char8_t -Wno-attributes -Wno-unused-variable
  "-include" "${CMAKE_CURRENT_SOURCE_DIR}/src/gcc_compat.h" -Wno-unused-but-set-variable
  -Wno-unused-label -Wno-shadow -Wno-sign-compare -Wno-overflow -Wno-shift-count-overflow
)
target_precompile_headers(spidermansd_gamelogic PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/generated/gamelogic/spidermansd_gamelogic_pch.h"
)

# 3. Main Switch 2 ELF
# v1.1: dxbc-spirv (MIT, https://github.com/doitsujin/dxbc-spirv) translates Lossless.dll DXBC
# shaders to SPIR-V at runtime on the console. Clone it next to this repo or pass -DDXBC_SPIRV_DIR=...
if (NOT DEFINED DXBC_SPIRV_DIR)
  set(DXBC_SPIRV_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../dxbc-spirv")
endif ()
file(GLOB DXBC_SPV_SRCS
  "${DXBC_SPIRV_DIR}/dxbc/*.cpp"
  "${DXBC_SPIRV_DIR}/ir/*.cpp"
  "${DXBC_SPIRV_DIR}/ir/passes/*.cpp"
  "${DXBC_SPIRV_DIR}/spirv/*.cpp"
  "${DXBC_SPIRV_DIR}/util/*.cpp"
)
add_library(dxbc_spv STATIC ${DXBC_SPV_SRCS})
target_include_directories(dxbc_spv PUBLIC "${DXBC_SPIRV_DIR}")
target_compile_definitions(dxbc_spv PUBLIC DXBC_SPV_ENABLE_SM5 DXBC_SPV_ENABLE_SPIRV NDEBUG)
target_compile_options(dxbc_spv PRIVATE -O3 -fno-exceptions -Wno-unused-variable -Wno-sign-compare)

add_executable(spidermansd
  src/main_switch2.cpp
  src/boot_trace.cpp
  src/switch2_shims.cpp
  src/heap_shrink_switch2.cpp
  src/lsfg_shader_loader.cpp
)
target_include_directories(spidermansd PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/generated/default"
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  ${RECOMP_INCLUDES}
)
target_compile_definitions(spidermansd PRIVATE
  REX_PHYSICAL_OFFSET_IN_CODE=0
  NDEBUG
)
target_compile_options(spidermansd PRIVATE
  -O3 -fno-math-errno -fno-strict-aliasing -fno-char8_t
)

target_link_options(spidermansd PRIVATE
  -L/opt/devkitpro/portlibs/switch2/lib
  -L/opt/devkitpro/portlibs/switch/lib
  -L/opt/devkitpro/libounce/lib
  -Wl,--allow-multiple-definition
  -Wl,--wrap=abort
  -Wl,--wrap=pthread_detach
  -Wl,--wrap=close
  -Wl,--wrap=realloc
  -Wl,--wrap=calloc
  -Wl,--wrap=malloc
  -Wl,--wrap=aligned_alloc
  -Wl,--wrap=__assert_func
)

# CRITICAL FIX FOR "rexxam has no body for the export rexshim_lstrlenA" (and all static registrars):
# Wrap all SDK modules that use static self-registration (XAMBodyRegistrar x230, XBDMBodyRegistrar x255,
# REX_DECLARE_MODULE static module registrars) in --whole-archive so GNU ld keeps every .o!
target_link_libraries(spidermansd PRIVATE
  -Wl,--whole-archive
    spidermansd_default
    spidermansd_gamelogic
    "${REX_SDK_LIB_DIR}/librexxam.a"
    "${REX_SDK_LIB_DIR}/librexxbdm.a"
    "${REX_SDK_LIB_DIR}/librexkernel.a"
    "${REX_SDK_LIB_DIR}/librexfilesystem.a"
    "${REX_SDK_LIB_DIR}/librexui.a"
    "${REX_SDK_LIB_DIR}/librexui-switch2.a"
    "${REX_SDK_LIB_DIR}/librexhid.a"
    "${REX_SDK_LIB_DIR}/librexhid-switch2.a"
    "${REX_SDK_LIB_DIR}/librexapu.a"
    "${REX_SDK_LIB_DIR}/librexapu-switch2.a"
    "${REX_SDK_LIB_DIR}/librexgpu.a"
    "${REX_SDK_LIB_DIR}/librexgpu-xenos-vulkan.a"
    "${REX_SDK_LIB_DIR}/librexapp.a"
  -Wl,--no-whole-archive
  "${REX_SDK_LIB_DIR}/librexgpu-xenos-base.a"
  "${REX_SDK_LIB_DIR}/librexxenos.a"
  "${REX_SDK_LIB_DIR}/librexppc.a"
  "${REX_SDK_LIB_DIR}/librexbase.a"
  "${REX_SDK_LIB_DIR}/libglslang.a"
  "${REX_SDK_LIB_DIR}/libMachineIndependent.a"
  "${REX_SDK_LIB_DIR}/libGenericCodeGen.a"
  "${REX_SDK_LIB_DIR}/libOGLCompiler.a"
  "${REX_SDK_LIB_DIR}/libSPIRV.a"
  "${REX_SDK_LIB_DIR}/libspdlog.a"
  "${REX_SDK_LIB_DIR}/libexcrypt.a"
  "${REX_SDK_LIB_DIR}/libmspack.a"
  "${REX_SDK_LIB_DIR}/libtlsf.a"
  "${REX_SDK_LIB_DIR}/libxxhash.a"
  "${REX_SDK_LIB_DIR}/libdisasm.a"
  # BUILD_V17: rexglue FFmpeg fork (xmaframes) built by the SDK, not devkitPro portlibs libavcodec.
  "${REX_SDK_LIB_DIR}/liblibavcodec.a" "${REX_SDK_LIB_DIR}/liblibavutil.a" -lz
  dxbc_spv
  -lvulkan -lkaihen -lnx -lm
)
