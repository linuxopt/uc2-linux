cmake_minimum_required(VERSION 3.24)
project(uc2rt LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
option(UC2_BUILD_TESTS "Build the Catch2 tests (fetches Catch2)" ON)

# Build directories live outside the checkout (R11); cargo's target dirs sit
# inside this CMake build dir, one per feature set so they never clobber.
set(UC2_REPO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
find_program(UC2_CARGO cargo REQUIRED)

file(GLOB_RECURSE UC2_RUST_SOURCES CONFIGURE_DEPENDS
    ${UC2_REPO_ROOT}/crates/uc2fs-ffi/src/*.rs
    ${UC2_REPO_ROOT}/crates/xdvdfs/src/*.rs
    ${UC2_REPO_ROOT}/crates/xbe/src/*.rs)
set(UC2_RUST_MANIFESTS
    ${UC2_REPO_ROOT}/Cargo.toml ${UC2_REPO_ROOT}/Cargo.lock
    ${UC2_REPO_ROOT}/crates/uc2fs-ffi/Cargo.toml
    ${UC2_REPO_ROOT}/crates/xdvdfs/Cargo.toml
    ${UC2_REPO_ROOT}/crates/xbe/Cargo.toml)

# uc2_cargo_staticlib(<variant> [<cargo feature args>...]) defines the IMPORTED
# static library uc2fs_ffi_<variant>, built by cargo into its own target dir.
function(uc2_cargo_staticlib variant)
  set(tdir ${CMAKE_BINARY_DIR}/cargo-${variant})
  set(lib ${tdir}/release/libuc2fs_ffi.a)
  add_custom_command(
    OUTPUT ${lib}
    COMMAND ${UC2_CARGO} build --release -p uc2fs-ffi ${ARGN}
            --manifest-path ${UC2_REPO_ROOT}/Cargo.toml --target-dir ${tdir}
    DEPENDS ${UC2_RUST_SOURCES} ${UC2_RUST_MANIFESTS}
    COMMENT "cargo build uc2fs-ffi (${variant})"
    VERBATIM)
  add_custom_target(uc2fs_ffi_${variant}_build DEPENDS ${lib})
  add_library(uc2fs_ffi_${variant} STATIC IMPORTED GLOBAL)
  set_target_properties(uc2fs_ffi_${variant} PROPERTIES
      IMPORTED_LOCATION ${lib}
      INTERFACE_INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/include
      INTERFACE_LINK_LIBRARIES "gcc_s;util;rt;pthread;m;dl;c")
  add_dependencies(uc2fs_ffi_${variant} uc2fs_ffi_${variant}_build)
endfunction()

uc2_cargo_staticlib(prod)
if(UC2_BUILD_TESTS)
  uc2_cargo_staticlib(test --features test-builders)
endif()

function(uc2_warnings target)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Werror)
endfunction()

# The runtime library the generated game links against. Everything is hidden
# except what carries UC2RT_API and the guest hooks (hooks.cpp, below).
set(UC2RT_SOURCES
    src/log.cpp src/config.cpp src/game.cpp src/hooks.cpp src/profiler.cpp
    src/mem/guest_memory.cpp src/mem/phys_alloc.cpp src/mem/xbe_loader.cpp
    src/kernel/dispatch.cpp src/kernel/data_exports.cpp src/kernel/objects.cpp src/kernel/wait.cpp
    src/kernel/dpc.cpp src/kernel/handles.cpp src/kernel/critsec.cpp src/cpu/indirect.cpp src/cpu/eh.cpp
    src/cpu/token.cpp src/cpu/thread.cpp src/cpu/irql.cpp src/cpu/time.cpp src/cpu/cpuid.cpp
    src/cpu/ports.cpp src/cpu/fpstate.cpp src/fs/paths.cpp src/fs/vfs.cpp src/fs/ini_tweaks.cpp src/kernel/file_io.cpp
    src/kernel/mm.cpp src/kernel/rtl.cpp src/kernel/hal.cpp src/kernel/xc_crypto.cpp src/kernel/des.cpp src/kernel/bignum.cpp src/boot.cpp src/hw/mmio.cpp src/hw/apu.cpp src/hw/ac97.cpp src/hle/registry.cpp
  src/hle/movies.cpp src/hle/xapi.cpp src/hle/dsound.cpp src/hle/xinput.cpp src/hle/widescreen.cpp src/hle/content.cpp src/input/input.cpp src/hw/nic.cpp src/net/relay.cpp
    src/gpu/display.cpp src/gpu/pfifo.cpp src/gpu/kelvin.cpp src/gpu/vsh.cpp src/gpu/psh.cpp
    src/gpu/texture.cpp src/gpu/texpack.cpp src/gpu/vk_render.cpp src/gpu/gfx_settings.cpp src/gpu/scaler.cpp src/gpu/ssao.cpp src/gpu/bloom.cpp)
set(UC2RT_SOURCES_ABS "")
foreach(f ${UC2RT_SOURCES})
  list(APPEND UC2RT_SOURCES_ABS ${CMAKE_CURRENT_SOURCE_DIR}/${f})
endforeach()
add_library(uc2rt SHARED ${UC2RT_SOURCES})
target_include_directories(uc2rt PUBLIC include PRIVATE src)
# The window and renderer (M3): SDL3 and the Vulkan loader. Tests that build
# the runtime sources directly link uc2rt_deps too.
find_package(SDL3 REQUIRED CONFIG)
find_package(Vulkan REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SHADERC REQUIRED IMPORTED_TARGET shaderc)
# Settings (the launcher's settings.toml), the same library the launcher uses.
include(FetchContent)
FetchContent_Declare(tomlplusplus
    GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
    GIT_TAG v3.4.0)
FetchContent_MakeAvailable(tomlplusplus)
# AMD FidelityFX Super Resolution 1 (MIT): its GLSL headers are compiled by
# the runtime into the upscaling and sharpening passes (gpu/scaler.cpp).
FetchContent_Declare(fidelityfx_fsr
    GIT_REPOSITORY https://github.com/GPUOpen-Effects/FidelityFX-FSR.git
    GIT_TAG v1.0.2
    SOURCE_SUBDIR no-cmake)
FetchContent_MakeAvailable(fidelityfx_fsr)
file(READ ${fidelityfx_fsr_SOURCE_DIR}/ffx-fsr/ffx_a.h UC2_FFX_A)
file(READ ${fidelityfx_fsr_SOURCE_DIR}/ffx-fsr/ffx_fsr1.h UC2_FFX_FSR1)
configure_file(src/gpu/ffx_embed.h.in ${CMAKE_CURRENT_BINARY_DIR}/gen/ffx_embed.h @ONLY)
include_directories(${CMAKE_CURRENT_BINARY_DIR}/gen)  # the runtime and its tests
add_library(uc2rt_deps INTERFACE)
target_link_libraries(uc2rt_deps INTERFACE SDL3::SDL3 Vulkan::Vulkan PkgConfig::SHADERC tomlplusplus::tomlplusplus)
target_link_libraries(uc2rt PRIVATE uc2fs_ffi_prod uc2rt_deps ${CMAKE_DL_LIBS})
# Keep the Rust staticlib's symbols internal; only the hooks and UC2RT_API are exported.
target_link_options(uc2rt PRIVATE -Wl,--exclude-libs,ALL)
uc2_warnings(uc2rt)
# The hooks must be visible to the game library; keep C linkage from guest.h.
set_source_files_properties(src/hooks.cpp src/cpu/indirect.cpp src/cpu/eh.cpp PROPERTIES COMPILE_OPTIONS -fvisibility=default)

add_executable(uc2-run src/main.cpp)
target_link_libraries(uc2-run PRIVATE uc2rt)
target_include_directories(uc2-run PRIVATE src)
uc2_warnings(uc2-run)

if(UC2_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
