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
    ${GS_BROWSER_DIR}/splat_browser.cpp
    ${GS_BROWSER_DIR}/splat_provider.cpp)

set(GS_BROWSER_INCLUDE_DIRS
    ${GS_BROWSER_DIR}                                  # browser_hud.h, splat_browser.h, ...
    ${GS_FROM_PLAYER})                                 # "browser/ThumbnailAtlas.h", "Log.h", "ColorPolicy.h"

# Desktop: put the Library's sample thumbnails next to `target`'s executable, in
# thumbs/ (each leg already copies the sample scenes themselves). desktop_places.cpp
# lists them from there; the installers / .pkg / .deb ship the same folder.
# (Cache variables: the function runs in each leg's directory scope, not this one.)
get_filename_component(_gs_repo_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(GS_REPO_ROOT "${_gs_repo_root}" CACHE INTERNAL "")
set(GS_SAMPLE_THUMBS_DIR "${_gs_repo_root}/android/src/main/assets/thumbs" CACHE INTERNAL "The Library sample thumbnails (thumbs/<stem>_2x1.png)")
function(gs_copy_browser_samples target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>/thumbs"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${GS_SAMPLE_THUMBS_DIR}" "$<TARGET_FILE_DIR:${target}>/thumbs"
        COMMENT "Copying the Library's sample thumbnails next to ${target}"
        VERBATIM)
endfunction()
