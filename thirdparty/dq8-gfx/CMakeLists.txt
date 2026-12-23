# Hardware GS backend (SDL3 GPU) from DQ8-Recompiled / Rogue Galaxy Recompiled.
# See README.md and LICENSE (GPL-3.0).

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/Dq8HostSimd.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/Dq8Shaders.cmake")

# SDL3, built from source and linked statically.
include(FetchContent)
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
# Disable SDL_render D3D/Vulkan to avoid MatrixIdentity/MatrixMultiply symbol clashes with raylib.
set(SDL_RENDER_D3D OFF CACHE BOOL "" FORCE)
set(SDL_RENDER_D3D11 OFF CACHE BOOL "" FORCE)
set(SDL_RENDER_D3D12 OFF CACHE BOOL "" FORCE)
set(SDL_RENDER_VULKAN OFF CACHE BOOL "" FORCE)

set(DQ8_SDL3_TAG release-3.2.24)
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/Dq8Sdl3Preseed.cmake")
dq8_sdl3_preseed("${DQ8_SDL3_TAG}")
FetchContent_Declare(SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG ${DQ8_SDL3_TAG}
    GIT_SHALLOW TRUE
    GIT_PROGRESS TRUE
    PATCH_COMMAND "${CMAKE_COMMAND}"
        -DPATCH=${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches/sdl3-dual-source-blend.patch
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/Dq8ApplyPatch.cmake"
    COMMAND "${CMAKE_COMMAND}"
        -DPATCH=${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches/sdl3-gpu-timestamps.patch
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/Dq8ApplyPatch.cmake")
get_cmake_property(DQ8_CACHE_BEFORE_SDL3 CACHE_VARIABLES)
FetchContent_MakeAvailable(SDL3)
dq8_sdl3_record_answers("${DQ8_CACHE_BEFORE_SDL3}")

# Backend-neutral GS support: local memory, swizzled access, transfers.
add_library(dq8_gfx_gs STATIC
    src/gfx/gs/gs_vram.cpp
    src/gfx/gs/gs_transfer.cpp
    src/gfx/gs/gs_state.cpp
)
target_include_directories(dq8_gfx_gs PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(dq8_gfx_gs PUBLIC dq8_host_simd ps2_runtime)
if(MSVC)
    target_compile_options(dq8_gfx_gs PRIVATE $<$<NOT:$<CONFIG:Debug>>:/O2>)
endif()

# Native pipeline stub/support linked by sdlgpu_backend.
add_library(dq8_gfx_native STATIC
    src/gfx/native/native_pipeline.cpp
    src/gfx/native/native_meshes.cpp
)
target_include_directories(dq8_gfx_native PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(dq8_gfx_native PUBLIC SDL3::SDL3-static)
if(MSVC)
    target_compile_options(dq8_gfx_native PRIVATE $<$<NOT:$<CONFIG:Debug>>:/O2>)
endif()
foreach(shader IN ITEMS
        "native_view.vert;vert;kNativeViewVertSpirv"
        "native_view.frag;frag;kNativeViewFragSpirv"
        "native_mesh.vert;vert;kNativeMeshVertSpirv")
    list(GET shader 0 file)
    list(GET shader 1 stage)
    list(GET shader 2 symbol)
    dq8_add_shader(dq8_gfx_native
        SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/gfx/native/shaders/${file}"
        STAGE ${stage} SYMBOL ${symbol})
endforeach()
foreach(dual IN ITEMS "" "Dual")
    foreach(solid IN ITEMS "" "Solid")
        foreach(reads IN ITEMS "" "Reads0" "Reads3")
            set(options)
            if(dual)
                list(APPEND options DUAL_SOURCE)
            endif()
            if(solid)
                list(APPEND options SOLID)
            endif()
            if(reads)
                string(REPLACE "Reads" "" number "${reads}")
                list(APPEND options READS ${number})
            endif()
            dq8_add_shader(dq8_gfx_native
                SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/gfx/native/shaders/native_mesh.frag"
                STAGE frag SYMBOL kNativeMesh${dual}${solid}${reads}FragSpirv ${options})
        endforeach()
    endforeach()
endforeach()

add_library(dq8_gfx_sdlgpu STATIC
    src/gfx/backends/sdlgpu/sdlgpu_backend.cpp
    src/gfx/backends/sdlgpu/sdlgpu_device.cpp
    src/gfx/backends/sdlgpu/sdlgpu_display.cpp
    src/gfx/backends/sdlgpu/sdlgpu_input.cpp
    src/gfx/backends/sdlgpu/sdlgpu_targets.cpp
    src/gfx/backends/sdlgpu/sdlgpu_textures.cpp
    window_icon.cpp
)
target_link_libraries(dq8_gfx_sdlgpu PUBLIC dq8_gfx_gs dq8_gfx_native SDL3::SDL3-static)
if(MSVC)
    target_compile_options(dq8_gfx_sdlgpu PRIVATE /bigobj $<$<NOT:$<CONFIG:Debug>>:/O2>)
endif()

foreach(shader IN ITEMS
        "gs_draw.vert;vert;kGsDrawVertSpirv"
        "gs_native.vert;vert;kGsNativeVertSpirv"
        "gs_draw.frag;frag;kGsDrawFragSpirv"
        "gs_reinterpret.vert;vert;kGsReinterpretVertSpirv"
        "gs_reinterpret.frag;frag;kGsReinterpretFragSpirv"
        "gs_display.frag;frag;kGsDisplayFragSpirv"
        "gs_index8.frag;frag;kGsIndex8FragSpirv"
        "gs_local_copy.frag;frag;kGsLocalCopyFragSpirv"
        "present_sides.frag;frag;kPresentSidesFragSpirv"
        "present_fsr.frag;frag;kPresentFsrFragSpirv")
    list(GET shader 0 file)
    list(GET shader 1 stage)
    list(GET shader 2 symbol)
    dq8_add_shader(dq8_gfx_sdlgpu
        SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/gfx/backends/sdlgpu/shaders/${file}"
        STAGE ${stage} SYMBOL ${symbol})
endforeach()
dq8_add_shader(dq8_gfx_sdlgpu
    SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/gfx/backends/sdlgpu/shaders/gs_draw.frag"
    STAGE frag SYMBOL kGsDrawDstCopyFragSpirv DESTINATION_COPY)
dq8_add_shader(dq8_gfx_sdlgpu
    SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/gfx/backends/sdlgpu/shaders/gs_draw.frag"
    STAGE frag SYMBOL kGsDrawDualFragSpirv DUAL_SOURCE)
