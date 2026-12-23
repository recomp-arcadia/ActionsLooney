# Local changes to the pinned external/PS2Recomp submodule, carried as patches
# in patches/ps2recomp/ so external/PS2Recomp stays at its upstream commit.
# Each patch is applied once at configure time and skipped when already applied.

if(CMAKE_SCRIPT_MODE_FILE)
    cmake_minimum_required(VERSION 3.20)
endif()

get_filename_component(ltbia_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
if(NOT GIT_EXECUTABLE)
    find_program(GIT_EXECUTABLE git)
endif()
if(NOT GIT_EXECUTABLE)
    message(FATAL_ERROR "Git is needed to apply patches/ps2recomp to external/PS2Recomp")
endif()

set(ltbia_ps2recomp_dir "${ltbia_root}/external/PS2Recomp")
if(NOT EXISTS "${ltbia_ps2recomp_dir}/CMakeLists.txt")
    return()
endif()

if(CMAKE_SCRIPT_MODE_FILE)
    file(GLOB ltbia_framework_patches "${ltbia_root}/patches/ps2recomp/*.patch")
else()
    file(GLOB ltbia_framework_patches CONFIGURE_DEPENDS "${ltbia_root}/patches/ps2recomp/*.patch")
endif()
list(SORT ltbia_framework_patches)

set(ltbia_patch_stamp "${ltbia_ps2recomp_dir}/.ltbia-patches-applied")
set(ltbia_patches_applied "")
if(EXISTS "${ltbia_patch_stamp}")
    file(STRINGS "${ltbia_patch_stamp}" ltbia_patches_applied)
endif()

# Detect if external/PS2Recomp was reset without removing the stamp.
set(ltbia_patch_first "")
if(ltbia_patches_applied)
    list(GET ltbia_patches_applied 0 ltbia_patch_first)
    set(ltbia_patch_first "${ltbia_root}/patches/ps2recomp/${ltbia_patch_first}")
endif()
if(NOT EXISTS "${ltbia_patch_first}" AND ltbia_framework_patches)
    list(GET ltbia_framework_patches 0 ltbia_patch_first)
endif()
if(EXISTS "${ltbia_patch_first}")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" apply --check "${ltbia_patch_first}"
        WORKING_DIRECTORY "${ltbia_ps2recomp_dir}"
        RESULT_VARIABLE ltbia_patch_out OUTPUT_QUIET ERROR_QUIET)
    if(ltbia_patch_out EQUAL 0)
        if(ltbia_patches_applied)
            get_filename_component(ltbia_patch_first "${ltbia_patch_first}" NAME)
            message(STATUS "external/PS2Recomp lost its patches (${ltbia_patch_first} applies again); re-applying all")
            file(REMOVE "${ltbia_patch_stamp}")
            set(ltbia_patches_applied "")
        endif()
    endif()
endif()

foreach(patch IN LISTS ltbia_framework_patches)
    get_filename_component(ltbia_patch_name "${patch}" NAME)
    if(ltbia_patch_name IN_LIST ltbia_patches_applied)
        continue()
    endif()
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" apply --reverse --check "${patch}"
        WORKING_DIRECTORY "${ltbia_ps2recomp_dir}"
        RESULT_VARIABLE ltbia_patch_present OUTPUT_QUIET ERROR_QUIET)
    if(NOT ltbia_patch_present EQUAL 0)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" apply "${patch}"
            WORKING_DIRECTORY "${ltbia_ps2recomp_dir}"
            RESULT_VARIABLE ltbia_patch_result)
        if(NOT ltbia_patch_result EQUAL 0)
            message(FATAL_ERROR "Could not apply ${patch} to external/PS2Recomp")
        endif()
        message(STATUS "Applied ${ltbia_patch_name}")
    endif()
    file(APPEND "${ltbia_patch_stamp}" "${ltbia_patch_name}\n")
endforeach()
