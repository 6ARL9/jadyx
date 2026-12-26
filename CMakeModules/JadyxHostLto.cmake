# SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
# SPDX-License-Identifier: GPL-3.0-or-later

## JadyxHostLto ##

# Whole-program optimization for the emulator's own hot code on the UWP Release build.
# Unlike the global ENABLE_LTO, it only touches the targets that run every frame (CPU core, GPU
# front end, renderer, JIT and the frontend that links them), so third-party libraries keep their
# normal objects and the time zone data keeps its source path. MSVC compiles those targets with
# /GL and links jadyx with /LTCG, which lets calls cross library boundaries (common <-> core <->
# video_core) inline and drops the code nothing reaches.

option(JADYX_HOST_LTO "Link-time optimize the emulator's own libraries in Release" OFF)

function(jadyx_enable_host_lto)
    if (NOT JADYX_HOST_LTO OR ENABLE_LTO)
        # Off, or the global ENABLE_LTO already covers every target.
        return()
    endif()

    include(CheckIPOSupported)
    check_ipo_supported(RESULT _ipo_ok OUTPUT _ipo_log LANGUAGES C CXX)
    if (NOT _ipo_ok)
        message(FATAL_ERROR "JADYX_HOST_LTO: the compiler can't link-time optimize:\n${_ipo_log}")
    endif()

    set(_lto_targets)
    foreach(_target IN LISTS ARGN)
        if (TARGET ${_target})
            get_target_property(_aliased ${_target} ALIASED_TARGET)
            if (_aliased)
                set(_target ${_aliased})
            endif()
            set_property(TARGET ${_target} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
            list(APPEND _lto_targets ${_target})
        endif()
    endforeach()
    message(STATUS "JADYX_HOST_LTO: link-time optimizing ${_lto_targets}")
endfunction()

# Profile-guided optimization of the same link. "instrument" builds a jadyx.exe that counts what runs
# while someone plays (src/jadyx/app/profile_sweep.h) and needs pgort140.dll beside it; the linker
# writes jadyx.pgd. With what that build counted merged into it (pgomgr /merge), "use" links the
# program laid out and inlined for it.
set(JADYX_PGO "" CACHE STRING "Profile-guided optimization with JADYX_HOST_LTO: instrument or use")
set(JADYX_PGD "${CMAKE_BINARY_DIR}/bin/jadyx.pgd" CACHE FILEPATH "Profile database of JADYX_PGO")

function(jadyx_enable_pgo target)
    if (NOT JADYX_PGO)
        return()
    endif()
    if (NOT JADYX_HOST_LTO)
        message(FATAL_ERROR "JADYX_PGO needs JADYX_HOST_LTO")
    endif()
    if (JADYX_PGO STREQUAL "instrument")
        # The profile runtime is only in the desktop library folder, which must stay out of the search
        # path of a Store link: its C runtime libraries would be taken for the Store ones.
        file(TO_CMAKE_PATH "$ENV{VCToolsInstallDir}" _tools)
        file(COPY "${_tools}/lib/x64/pgort.lib" "${_tools}/lib/x64/pgobootrun.lib"
             DESTINATION "${CMAKE_BINARY_DIR}/pgo-lib")
        # What it needs at run time, in the variants without the desktop's system libraries.
        file(GLOB _runtimes "${_tools}/../../../Redist/MSVC/*/onecore/x64/*.CRT/vcruntime140.dll")
        if (NOT _runtimes)
            message(FATAL_ERROR "JADYX_PGO: no onecore vcruntime140.dll beside ${_tools}")
        endif()
        list(SORT _runtimes COMPARE NATURAL)
        list(GET _runtimes -1 _runtime)
        file(COPY "${_tools}/bin/Hostx64/x64/onecore/pgort140.dll" "${_runtime}"
             DESTINATION "${CMAKE_BINARY_DIR}/bin")
        # Outside the link-time optimized targets, so nothing in it is counted.
        add_library(jadyx_profile_early OBJECT "${CMAKE_SOURCE_DIR}/src/jadyx/app/profile_early.cpp")
        target_link_libraries(${target} PRIVATE jadyx_profile_early)
        target_compile_definitions(${target} PRIVATE JADYX_PGO_INSTRUMENT=1)
        target_link_options(${target} PRIVATE "/LIBPATH:${CMAKE_BINARY_DIR}/pgo-lib" pgobootrun.lib
                            /DELAYLOAD:pgort140.dll
                            "/FASTGENPROFILE:PGD=${JADYX_PGD}")
    elseif (JADYX_PGO STREQUAL "use")
        target_link_options(${target} PRIVATE "/USEPROFILE:PGD=${JADYX_PGD}")
    else()
        message(FATAL_ERROR "JADYX_PGO is \"${JADYX_PGO}\": instrument or use")
    endif()
    message(STATUS "JADYX_PGO: ${JADYX_PGO} ${JADYX_PGD}")
endfunction()
