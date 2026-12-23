cmake_minimum_required(VERSION 3.20)

project(ActionsLooney VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(LTBIA_BUILD_PREPARE "Build ltbia_prepare ISO/CHD extractor" ON)
option(LTBIA_BUILD_PS2RECOMP "Include ran-j/PS2Recomp submodule" ON)
option(LTBIA_GS_SDLGPU "Build SDL3 GPU hardware GS backend (dq8-gfx)" ON)

# Cross-platform x64 host definitions
if(MSVC)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif()

# Configure libchdr (bundled zlib/zstd/lzma, static library, no tests)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/libchdr/CMakeLists.txt")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static libraries" FORCE)
    set(WITH_SYSTEM_ZLIB OFF CACHE BOOL "Use bundled zlib" FORCE)
    set(WITH_SYSTEM_ZSTD OFF CACHE BOOL "Use bundled zstd" FORCE)
    set(CHDR_WANT_TESTS OFF CACHE BOOL "Disable libchdr tests" FORCE)
    add_subdirectory(external/libchdr EXCLUDE_FROM_ALL)
else()
    message(FATAL_ERROR "Missing external/libchdr submodule. Run: git submodule update --init --recursive")
endif()

# Configure PS2Recomp (runtime only in root build; ps2_recomp is built in build/ps2recomp)
if(LTBIA_BUILD_PS2RECOMP)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/PS2Recomp/CMakeLists.txt")
        find_package(Git REQUIRED)
        include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/framework_patches.cmake")
        set(PS2X_BUILD_RECOMP OFF CACHE BOOL "" FORCE)
        set(PS2X_BUILD_ANALYZER OFF CACHE BOOL "" FORCE)
        set(PS2X_BUILD_TEST OFF CACHE BOOL "" FORCE)
        set(PS2X_BUILD_STUDIO OFF CACHE BOOL "" FORCE)
        set(PS2X_BUILD_RUNTIME ON CACHE BOOL "" FORCE)
        add_subdirectory(external/PS2Recomp)
        if(MSVC)
            if(TARGET ps2_runtime)
                target_compile_options(ps2_runtime PRIVATE $<$<NOT:$<CONFIG:Debug>>:/O2>)
            endif()
            if(TARGET ps2_iop)
                target_compile_options(ps2_iop PRIVATE $<$<NOT:$<CONFIG:Debug>>:/O2>)
            endif()
        endif()

        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/generated/register_functions.cpp")
            file(GLOB GENERATED_SRC CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/generated/*.cpp")
            file(GLOB OVERRIDE_SRC CONFIGURE_DEPENDS
                "${CMAKE_CURRENT_SOURCE_DIR}/src/game_overrides/*.cpp"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/game_overrides/sles_51794/overrides*.cpp"
            )

            add_executable(ltbia_recomp
                "${CMAKE_CURRENT_SOURCE_DIR}/src/game_overrides/sles_51794/main.cpp"
                ${GENERATED_SRC}
                ${OVERRIDE_SRC}
            )

            set_source_files_properties(
                "${CMAKE_CURRENT_SOURCE_DIR}/src/game_overrides/sles_51794/main.cpp"
                ${OVERRIDE_SRC}
                PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
            )

            target_include_directories(ltbia_recomp PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/generated"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/game_overrides/sles_51794"
            )

            target_link_libraries(ltbia_recomp PRIVATE ps2_runtime)

            if(LTBIA_GS_SDLGPU AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/dq8-gfx/CMakeLists.txt")
                add_subdirectory(thirdparty/dq8-gfx)
                target_link_libraries(ltbia_recomp PRIVATE dq8_gfx_sdlgpu)
                target_compile_definitions(ltbia_recomp PRIVATE LTBIA_HAS_SDLGPU=1)
            endif()

            if(PS2X_ENABLE_DEBUG_UI AND NOT PS2X_IS_VITA AND NOT PS2X_IS_ANDROID)
                target_sources(ltbia_recomp PRIVATE
                    "${CMAKE_CURRENT_SOURCE_DIR}/external/PS2Recomp/ps2xRuntime/src/lib/ps2_debug_panel.cpp"
                )
                target_link_libraries(ltbia_recomp PRIVATE rlImGui imgui)
                target_compile_definitions(ltbia_recomp PRIVATE PS2X_ENABLE_DEBUG_UI=1)
            endif()

            set_target_properties(ltbia_recomp PROPERTIES
                UNITY_BUILD ON
                UNITY_BUILD_BATCH_SIZE 32
            )

            set(LTBIA_PCH_HEADERS
                "${CMAKE_CURRENT_SOURCE_DIR}/external/PS2Recomp/ps2xRuntime/include/ps2_runtime_macros.h"
                "${CMAKE_CURRENT_SOURCE_DIR}/external/PS2Recomp/ps2xRuntime/include/ps2_runtime.h"
                "${CMAKE_CURRENT_SOURCE_DIR}/external/PS2Recomp/ps2xRuntime/include/ps2_syscalls.h"
                "${CMAKE_CURRENT_SOURCE_DIR}/external/PS2Recomp/ps2xRuntime/include/ps2_stubs.h"
            )
            foreach(LTBIA_GEN_HDR IN ITEMS
                "${CMAKE_CURRENT_SOURCE_DIR}/generated/ps2_recompiled_functions.h"
                "${CMAKE_CURRENT_SOURCE_DIR}/generated/ps2_recompiled_stubs.h")
                if(EXISTS "${LTBIA_GEN_HDR}")
                    list(APPEND LTBIA_PCH_HEADERS "${LTBIA_GEN_HDR}")
                endif()
            endforeach()
            target_precompile_headers(ltbia_recomp PRIVATE ${LTBIA_PCH_HEADERS})

            if(MSVC)
                target_compile_options(ltbia_recomp PRIVATE /FS /bigobj $<$<NOT:$<CONFIG:Debug>>:/O2>)
                target_link_options(ltbia_recomp PRIVATE "/FORCE:MULTIPLE")
            else()
                target_link_options(ltbia_recomp PRIVATE "-Wl,--allow-multiple-definition")
            endif()

            if(COMMAND ps2x_stage_ffmpeg_runtime_dlls)
                ps2x_stage_ffmpeg_runtime_dlls(ltbia_recomp)
            endif()
        endif()
    else()
        message(WARNING "external/PS2Recomp not found; skipping PS2Recomp.")
    endif()
endif()

# Unified ISO/CHD reader & extractor
if(LTBIA_BUILD_PREPARE)
    add_executable(ltbia_prepare
        src/host/disc_image.h
        src/host/disc_image.cpp
        src/host/ltbia_prepare_main.cpp
    )

    target_include_directories(ltbia_prepare PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/host"
        "${CMAKE_CURRENT_SOURCE_DIR}/external/libchdr/include"
    )

    target_link_libraries(ltbia_prepare PRIVATE chdr-static)

    if(MSVC)
        target_compile_options(ltbia_prepare PRIVATE /W4 /utf-8)
    else()
        target_compile_options(ltbia_prepare PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()
