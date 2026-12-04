cmake_minimum_required(VERSION 3.20)
project(projectwolf C CXX)

# ---------------------------------------------------------------------------------------------
# projectwolf: native PC port of the Wolfenstein (Feb 23 2013) Xbox 360 prototype.
#
# The executable code is recompiled from YOUR copy of Tungsten.xex while configuring:
#   cmake -S . -B build -G Ninja -DWOLF_XEX_PATH="C:/.../Tungsten.xex"
# Nothing from the game is stored in this repository.
# ---------------------------------------------------------------------------------------------

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if (NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "projectwolf must be built with Clang (clang-cl on Windows). Use build.bat.")
endif()

set(WOLF_XEX_PATH "" CACHE FILEPATH "Path to Tungsten.xex from the Feb 23 2013 dump")
option(WOLF_SKIP_RECOMP "Only build tools and runtime objects (CI, no game files)" OFF)

set(XENON_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/XenonRecomp)
set(THIRDPARTY_ROOT ${XENON_ROOT}/thirdparty)
set(WOLF_PPC_DIR ${CMAKE_BINARY_DIR}/ppc)
set(WOLF_TOOLS_DIR ${CMAKE_BINARY_DIR}/tools)

# ------------------------------------------------------------------ 1. host tool (XenonRecomp)
set(WOLF_HOST_RECOMP "" CACHE FILEPATH "Prebuilt XenonRecomp for the build machine (cross builds)")
if (WOLF_HOST_RECOMP)
    set(WOLF_RECOMP_EXE ${WOLF_HOST_RECOMP})
elseif (CMAKE_HOST_WIN32)
    set(WOLF_RECOMP_EXE ${WOLF_TOOLS_DIR}/XenonRecomp/XenonRecomp.exe)
else()
    set(WOLF_RECOMP_EXE ${WOLF_TOOLS_DIR}/XenonRecomp/XenonRecomp)
endif()

if (NOT EXISTS ${WOLF_RECOMP_EXE})
    message(STATUS "projectwolf: building the recompiler (XenonRecomp) ...")
    execute_process(
        COMMAND ${CMAKE_COMMAND} -S ${XENON_ROOT} -B ${WOLF_TOOLS_DIR} -G ${CMAKE_GENERATOR}
                -DCMAKE_BUILD_TYPE=Release
                -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER} -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
        RESULT_VARIABLE result)
    if (NOT result EQUAL 0)
        message(FATAL_ERROR "Configuring XenonRecomp failed")
    endif()
    execute_process(COMMAND ${CMAKE_COMMAND} --build ${WOLF_TOOLS_DIR} --target XenonRecomp --config Release
                    RESULT_VARIABLE result)
    if (NOT result EQUAL 0)
        message(FATAL_ERROR "Building XenonRecomp failed")
    endif()
endif()

# ------------------------------------------------------------------ 2. recompile Tungsten.xex
if (NOT WOLF_SKIP_RECOMP)
    if (NOT EXISTS "${WOLF_XEX_PATH}")
        message(FATAL_ERROR "Set WOLF_XEX_PATH to your Tungsten.xex (e.g. -DWOLF_XEX_PATH=C:/Users/you/Downloads/.../Tungsten.xex)")
    endif()
    file(TO_CMAKE_PATH "${WOLF_XEX_PATH}" WOLF_XEX_PATH_CMAKE)

    set(WOLF_RECOMP_CONFIG_DIR ${CMAKE_BINARY_DIR}/recomp)
    file(MAKE_DIRECTORY ${WOLF_RECOMP_CONFIG_DIR} ${WOLF_PPC_DIR})
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/config/tungsten_switch_tables.toml ${WOLF_RECOMP_CONFIG_DIR}/tungsten_switch_tables.toml COPYONLY)
    set(WOLF_XEX_PATH ${WOLF_XEX_PATH_CMAKE})
    set(WOLF_PPC_OUT_DIR ${WOLF_PPC_DIR})
    set(WOLF_SWITCH_TABLES tungsten_switch_tables.toml)
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/config/tungsten.toml.in ${WOLF_RECOMP_CONFIG_DIR}/tungsten.toml @ONLY)

    # Re-run the recompiler whenever the executable, the configuration or the recompiler changes.
    file(MD5 ${WOLF_XEX_PATH_CMAKE} xex_hash)
    file(MD5 ${WOLF_RECOMP_CONFIG_DIR}/tungsten.toml cfg_hash)
    file(MD5 ${WOLF_RECOMP_CONFIG_DIR}/tungsten_switch_tables.toml sw_hash)
    file(MD5 ${XENON_ROOT}/XenonRecomp/recompiler.cpp rc_hash)
    file(MD5 ${XENON_ROOT}/XenonUtils/ppc_context.h ctx_hash)
    set(stamp "${xex_hash}-${cfg_hash}-${sw_hash}-${rc_hash}-${ctx_hash}")
    set(stamp_file ${WOLF_PPC_DIR}/recomp.stamp)
    set(old_stamp "")
    if (EXISTS ${stamp_file})
        file(READ ${stamp_file} old_stamp)
    endif()

    if (NOT old_stamp STREQUAL stamp OR NOT EXISTS ${WOLF_PPC_DIR}/ppc_func_mapping.cpp)
        if (NOT xex_hash STREQUAL "${WOLF_EXPECTED_XEX_MD5}" AND WOLF_EXPECTED_XEX_MD5)
            message(WARNING "Tungsten.xex has an unexpected checksum (${xex_hash}); the jump tables may not match.")
        endif()
        message(STATUS "projectwolf: recompiling Tungsten.xex to C++ (takes a minute) ...")
        file(GLOB old_files ${WOLF_PPC_DIR}/*)
        if (old_files)
            file(REMOVE ${old_files})
        endif()
        execute_process(
            COMMAND ${WOLF_RECOMP_EXE} tungsten.toml ${XENON_ROOT}/XenonUtils/ppc_context.h
            WORKING_DIRECTORY ${WOLF_RECOMP_CONFIG_DIR}
            OUTPUT_FILE ${CMAKE_BINARY_DIR}/recomp.log
            ERROR_FILE ${CMAKE_BINARY_DIR}/recomp.log
            RESULT_VARIABLE result)
        if (NOT result EQUAL 0 OR NOT EXISTS ${WOLF_PPC_DIR}/ppc_func_mapping.cpp)
            message(FATAL_ERROR "Recompiling failed, see ${CMAKE_BINARY_DIR}/recomp.log")
        endif()
        file(WRITE ${stamp_file} "${stamp}")
    endif()
    file(GLOB WOLF_PPC_SOURCES ${WOLF_PPC_DIR}/ppc_recomp.*.cpp ${WOLF_PPC_DIR}/ppc_func_mapping.cpp)
    list(LENGTH WOLF_PPC_SOURCES n)
    message(STATUS "projectwolf: ${n} generated source files")
endif()

# ------------------------------------------------------------------ 3. libraries
add_subdirectory(${THIRDPARTY_ROOT}/disasm ${CMAKE_BINARY_DIR}/disasm)
add_library(WolfXenonUtils STATIC
    ${XENON_ROOT}/XenonUtils/xex.cpp
    ${XENON_ROOT}/XenonUtils/image.cpp
    ${XENON_ROOT}/XenonUtils/xex_patcher.cpp
    ${XENON_ROOT}/XenonUtils/memory_mapped_file.cpp
    ${THIRDPARTY_ROOT}/libmspack/libmspack/mspack/lzxd.c
    ${THIRDPARTY_ROOT}/tiny-AES-c/aes.c)
target_include_directories(WolfXenonUtils PUBLIC ${XENON_ROOT}/XenonUtils ${THIRDPARTY_ROOT}/simde ${THIRDPARTY_ROOT}/TinySHA1
    PRIVATE ${THIRDPARTY_ROOT}/libmspack/libmspack/mspack ${THIRDPARTY_ROOT}/tiny-AES-c)
target_compile_definitions(WolfXenonUtils PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_link_libraries(WolfXenonUtils PUBLIC disasm)

if (MSVC)
    set(WOLF_ARCH_FLAGS /clang:-march=x86-64-v2)
    set(WOLF_NOALIAS /clang:-fno-strict-aliasing)
else()
    set(WOLF_ARCH_FLAGS -march=x86-64-v2)
    set(WOLF_NOALIAS -fno-strict-aliasing)
endif()

# ------------------------------------------------------------------ 4. generated code
if (NOT WOLF_SKIP_RECOMP)
    add_library(WolfPPC STATIC ${WOLF_PPC_SOURCES})
    target_include_directories(WolfPPC PUBLIC ${WOLF_PPC_DIR} ${THIRDPARTY_ROOT}/simde)
    target_compile_options(WolfPPC PRIVATE ${WOLF_ARCH_FLAGS} ${WOLF_NOALIAS} -Wno-everything)
    if (MSVC)
        target_compile_options(WolfPPC PRIVATE /FI${CMAKE_CURRENT_SOURCE_DIR}/src/ppc/ppc_overrides.h)
    else()
        target_compile_options(WolfPPC PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/src/ppc/ppc_overrides.h)
    endif()
    target_precompile_headers(WolfPPC PRIVATE ${WOLF_PPC_DIR}/ppc_recomp_shared.h)
    if (MSVC)
        target_compile_options(WolfPPC PRIVATE /bigobj)
    endif()
endif()

# ------------------------------------------------------------------ 5. runtime
set(WOLF_RUNTIME_SOURCES
    src/main.cpp
    src/core/log.cpp
    src/core/memory.cpp
    src/core/platform.cpp
    src/core/crash.cpp
    src/kernel/objects.cpp
    src/kernel/threads.cpp
    src/kernel/module.cpp
    src/kernel/file_system.cpp
    src/kernel/imports_kernel.cpp
    src/kernel/imports_rtl.cpp
    src/kernel/imports_xam.cpp
    src/kernel/audio.cpp
    src/kernel/audio_output.cpp
    src/kernel/exports.cpp
    src/gpu/command_processor.cpp
    src/gpu/renderer_window.cpp
    src/gpu/soft_renderer.cpp
    src/gpu/xenos_shader.cpp
    src/gpu/texture_convert.cpp
    src/gpu/renderer_d3d12.cpp
    src/gpu/overlay.cpp
    src/input/input.cpp)

# ------------------------------------------------------------------ Dear ImGui (debug overlay, Windows only)
# Fetched at configure time (git clone of the tag, or the release archive when git is missing).
# Offline: -DFETCHCONTENT_SOURCE_DIR_IMGUI=<folder with an imgui checkout>
set(WOLF_IMGUI_TAG v1.92.9b)
if (WIN32)
    include(FetchContent)
    find_package(Git QUIET)
    if (GIT_FOUND)
        FetchContent_Declare(imgui GIT_REPOSITORY https://github.com/ocornut/imgui.git GIT_TAG ${WOLF_IMGUI_TAG} GIT_SHALLOW TRUE)
    else()
        FetchContent_Declare(imgui URL https://github.com/ocornut/imgui/archive/refs/tags/${WOLF_IMGUI_TAG}.tar.gz DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    endif()
    FetchContent_MakeAvailable(imgui)
    add_library(wolf_imgui STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_dx12.cpp)
    target_include_directories(wolf_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
    target_compile_definitions(wolf_imgui PUBLIC WOLF_HAS_IMGUI IMGUI_DISABLE_OBSOLETE_FUNCTIONS PRIVATE NOMINMAX)
    if (MSVC)
        target_compile_options(wolf_imgui PRIVATE /EHsc)
    else()
        # MSVC picks these up through #pragma comment(lib, ...)
        target_link_libraries(wolf_imgui PUBLIC d3dcompiler_47 dwmapi gdi32)
    endif()
endif()

# ------------------------------------------------------------------ D3D12 checker (Linux)
# Compiles the real D3D12 renderer on Linux against a validating stand-in for D3D12/DXGI
# (src/gpu/d3d12check). Needs only the vkd3d headers (apt install libvkd3d-dev); run with
# WOLF_D3D12CHECK=1 to find calls that would remove the device on Windows.
find_path(WOLF_VKD3D_INCLUDE vkd3d/vkd3d_d3d12.h)
find_package(Python3 COMPONENTS Interpreter QUIET)
function(wolf_add_d3d12_check target)
    if (WIN32 OR NOT WOLF_VKD3D_INCLUDE OR NOT Python3_Interpreter_FOUND)
        return()
    endif()
    set(stubs ${CMAKE_BINARY_DIR}/d3d12check/stubs.h)
    add_custom_command(OUTPUT ${stubs}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/d3d12check
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_d3d12check_stubs.py ${WOLF_VKD3D_INCLUDE}/vkd3d ${stubs}
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_d3d12check_stubs.py)
    target_sources(${target} PRIVATE src/gpu/d3d12check/d3d12check.cpp ${stubs})
    target_include_directories(${target} PRIVATE ${CMAKE_BINARY_DIR}/d3d12check ${WOLF_VKD3D_INCLUDE}/vkd3d)
    target_compile_definitions(${target} PRIVATE WOLF_D3D12_CHECK)
    message(STATUS "projectwolf: D3D12 checker enabled (WOLF_D3D12CHECK=1)")
endfunction()

if (WOLF_SKIP_RECOMP)
    # CI: compile the runtime against a placeholder layout to catch errors without game files
    add_library(projectwolf_runtime_check OBJECT ${WOLF_RUNTIME_SOURCES})
    target_include_directories(projectwolf_runtime_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/ci/ppc_placeholder ${THIRDPARTY_ROOT}/simde)
    target_link_libraries(projectwolf_runtime_check PRIVATE WolfXenonUtils)
    if (WIN32)
        target_link_libraries(projectwolf_runtime_check PRIVATE wolf_imgui)
    endif()
    target_compile_options(projectwolf_runtime_check PRIVATE ${WOLF_ARCH_FLAGS} ${WOLF_NOALIAS})
    target_compile_definitions(projectwolf_runtime_check PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    wolf_add_d3d12_check(projectwolf_runtime_check)
    return()
endif()

add_executable(projectwolf ${WOLF_RUNTIME_SOURCES})
option(WOLF_ASAN "AddressSanitizer for the runtime (Linux tests; the generated code stays uninstrumented)" OFF)
if (WOLF_ASAN)
    target_compile_options(projectwolf PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_compile_options(WolfXenonUtils PRIVATE -fsanitize=address)
    target_link_options(projectwolf PRIVATE -fsanitize=address)
endif()
target_link_libraries(projectwolf PRIVATE WolfPPC WolfXenonUtils)
if (WIN32)
    target_link_libraries(projectwolf PRIVATE wolf_imgui)
endif()
target_compile_options(projectwolf PRIVATE ${WOLF_ARCH_FLAGS} ${WOLF_NOALIAS})
target_compile_definitions(projectwolf PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
if (WIN32)
    if (MSVC)
        target_link_libraries(projectwolf PRIVATE xinput)
    else()
        # MinGW's libxinput.a points at xinput1_3.dll (DirectX redist); Windows 10/11 ship xinput1_4.dll
        target_link_libraries(projectwolf PRIVATE xinput1_4)
    endif()
    target_link_libraries(projectwolf PRIVATE ole32 uuid shell32 user32 gdi32 d3d12 dxgi)
    # D3D12 Agility SDK version the EXE asks for (runtime + debug layer from a D3D12 folder next to it)
    set(WOLF_D3D12_SDK_VERSION 621 CACHE STRING "D3D12 Agility SDK version (0 = system runtime only)")
    target_compile_definitions(projectwolf PRIVATE WOLF_D3D12_SDK_VERSION=${WOLF_D3D12_SDK_VERSION})
    if (MSVC)
        target_compile_options(projectwolf PRIVATE /EHsc)
        target_link_options(projectwolf PRIVATE /STACK:16777216)
    else()
        # MinGW cross build (cmake/mingw-clang.cmake): one self-contained EXE
        target_link_options(projectwolf PRIVATE -static -Wl,--stack,16777216)
        target_link_libraries(projectwolf PRIVATE winpthread)
    endif()
else()
    find_package(Threads REQUIRED)
    target_link_libraries(projectwolf PRIVATE Threads::Threads)
    target_link_options(projectwolf PRIVATE -fuse-ld=lld)
    wolf_add_d3d12_check(projectwolf)
endif()
