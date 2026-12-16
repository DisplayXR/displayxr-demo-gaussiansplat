# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# The in-app splat Library's build pieces, shared by every leg: include()d by
# android/src/main/cpp/CMakeLists.txt (compiled into the app's library) and by
# 3dgs_common/CMakeLists.txt (the desktop `gs_browser` static library).
#
# Sets:
#   GS_BROWSER_DIR           this directory
#   GS_BROWSER_SOURCES       the Library's sources, every leg (no log shim: the caller
#                            adds log_android.cpp or log_desktop.cpp)
#   GS_BROWSER_INCLUDE_DIRS  what those sources include (plus displayxr::browser,
#                            displayxr::ui, Vulkan, the OpenXR headers, stb_image.h and
#                            the generated grid_3d.{vert,frag}.h shader headers, which
#                            each caller already has)
# The caller links displayxr::ui (displayxr-common's common/ui: Dear ImGui, the ImGui
# HUD layer, icons, text, style and the viewer chrome). Input comes through
# browser_hud's own entry points (no ImGui platform backend).

set(GS_BROWSER_DIR "${CMAKE_CURRENT_LIST_DIR}")
set(GS_FROM_PLAYER "${GS_BROWSER_DIR}/from_mediaplayer")

set(GS_BROWSER_SOURCES
    # Verbatim from the media player (do not edit; see README.md).
    ${GS_FROM_PLAYER}/browser/ThumbnailAtlas.cpp
    # The splat viewer's Library, and its viewer chrome (browser_hud.cpp).
    ${GS_BROWSER_DIR}/browser_hud.cpp
    ${GS_BROWSER_DIR}/desktop_places.cpp
    ${GS_BROWSER_DIR}/grid_3d_renderer.cpp   # needs grid_3d.{vert,frag}.h
    ${GS_BROWSER_DIR}/library_cache.cpp      # thumbnail key + cache limit, Android copy names / eviction
    ${GS_BROWSER_DIR}/splat_browser.cpp
    ${GS_BROWSER_DIR}/splat_provider.cpp)

set(GS_BROWSER_INCLUDE_DIRS
    ${GS_BROWSER_DIR}                                  # browser_hud.h, splat_browser.h, ...
    ${GS_FROM_PLAYER})                                 # "browser/ThumbnailAtlas.h", "Log.h", "ColorPolicy.h"

# Desktop: put the Library's samples next to `target`'s executable: the scenes fetched
# at build time (assets/remote_samples.json) beside the binary, their thumbnails in
# thumbs/ (each leg still copies the in-git butterfly.spz itself). desktop_places.cpp
# lists them from there; the installers / .pkg / .deb ship the same files.
# (Cache variables: the function runs in each leg's directory scope, not this one.)
get_filename_component(_gs_repo_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(GS_REPO_ROOT "${_gs_repo_root}" CACHE INTERNAL "")
set(GS_SAMPLE_THUMBS_DIR "${_gs_repo_root}/android/src/main/assets/thumbs" CACHE INTERNAL "The Library sample thumbnails (thumbs/<stem>_2x1.png)")

# The samples not in git (assets/remote_samples.json): fetched, sha256-verified, into the
# sample cache at configure time by scripts/fetch_samples.cmake, the one fetcher every
# build path uses. A warm cache configures offline; a cold one with no network FAILS the
# configure (a Library with missing files is never built). Android's Gradle runs the same
# script before its build (android/build.gradle), so its CMake does not.
# A relative override is relative to the repository root, the same rule as the fetcher,
# Gradle and the packaging scripts: made absolute here, once, so the configure-time fetch
# and the build-time copy (which runs in the build tree) name the same folder.
if(DEFINED ENV{DXR_GS_SAMPLE_CACHE} AND NOT "$ENV{DXR_GS_SAMPLE_CACHE}" STREQUAL "")
    file(TO_CMAKE_PATH "$ENV{DXR_GS_SAMPLE_CACHE}" _gs_sample_cache)
    get_filename_component(_gs_sample_cache "${_gs_sample_cache}" ABSOLUTE BASE_DIR "${_gs_repo_root}")
else()
    set(_gs_sample_cache "${_gs_repo_root}/.sample-cache")
endif()
set(GS_SAMPLE_CACHE_DIR "${_gs_sample_cache}" CACHE INTERNAL "")
set(_gs_remote_manifest "${_gs_repo_root}/assets/remote_samples.json")
file(READ "${_gs_remote_manifest}" _gs_remote_json)
string(JSON _gs_remote_n LENGTH "${_gs_remote_json}" files)
set(_gs_remote_files "")
math(EXPR _gs_remote_last "${_gs_remote_n} - 1")
foreach(_i RANGE ${_gs_remote_last})
    string(JSON _f GET "${_gs_remote_json}" files ${_i} file)
    list(APPEND _gs_remote_files "${_f}")
endforeach()
set(GS_SAMPLE_REMOTE_FILES "${_gs_remote_files}" CACHE INTERNAL "")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_gs_remote_manifest}")
if(NOT ANDROID)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -DMANIFEST=${_gs_remote_manifest} -DCACHE_DIR=${_gs_sample_cache}
                -P "${_gs_repo_root}/scripts/fetch_samples.cmake"
        RESULT_VARIABLE _gs_fetch_rc)
    if(NOT _gs_fetch_rc EQUAL 0)
        message(FATAL_ERROR "Fetching the Library's sample scenes failed (see above). They are listed in "
                            "assets/remote_samples.json; scripts/fetch_samples.cmake explains the cache.")
    endif()
endif()

# The copy is its own target, `<target>_samples`, that `target` depends on, NOT a POST_BUILD
# step: POST_BUILD runs only when `target` relinks, so a manifest change that keeps a scene's
# file name (the cache is refreshed at configure) or a new thumbnail left the old files next
# to the binary, and the Windows installer packages from there. A custom target with no
# OUTPUT is checked on every build; copy_if_different leaves an up-to-date file alone.
function(gs_copy_browser_samples target)
    set(_dir "$<TARGET_FILE_DIR:${target}>")
    set(_cmds COMMAND ${CMAKE_COMMAND} -E make_directory "${_dir}/thumbs")
    foreach(_f ${GS_SAMPLE_REMOTE_FILES})
        list(APPEND _cmds COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${GS_SAMPLE_CACHE_DIR}/${_f}" "${_dir}/${_f}")
    endforeach()
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.26)
        set(_copy_dir copy_directory_if_different)
    else()
        set(_copy_dir copy_directory)
    endif()
    list(APPEND _cmds COMMAND ${CMAKE_COMMAND} -E ${_copy_dir} "${GS_SAMPLE_THUMBS_DIR}" "${_dir}/thumbs")
    add_custom_target(${target}_samples ${_cmds}
        COMMENT "Syncing the Library's sample scenes and thumbnails next to ${target}"
        VERBATIM)
    add_dependencies(${target} ${target}_samples)
endfunction()
