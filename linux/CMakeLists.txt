# Copyright 2025, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Standalone build — Linux leg of displayxr-demo-gaussiansplat (issue #60,
# M8 Linux epic). Mirrors macos/CMakeLists.txt: assumes the top-level
# CMakeLists.txt already added ../common and ../3dgs_common (exposing the
# sr_common_base and gs_renderer targets) and ../openxr_includes.
#
# Handle app (#76), ONE binary for X11 and native Wayland: the window is
# displayxr-common's displayxr::linux_window (platform chosen by capability,
# --platform=x11|wayland|auto), centered on the 3D panel and passed via
# XR_DXR_xlib_window_binding or XR_DXR_wayland_surface_binding (hosted-NULL
# fallback when no window system answers, which keeps the CI runner
# build-green). Renderer selection via GS_RENDERER below.

cmake_minimum_required(VERSION 3.21)

if(APPLE OR WIN32)
    return()
endif()

find_package(Vulkan REQUIRED)
message(STATUS "Found Vulkan: ${Vulkan_LIBRARY}")

# The window (X11 + native Wayland, header bar, drag) is displayxr-common's
# displayxr::linux_window, added by ../common; it links its own window-system
# libraries.
if(NOT TARGET displayxr::linux_window)
    message(FATAL_ERROR "displayxr::linux_window is not available — install libx11-dev "
                        "(and libwayland-dev libxkbcommon-dev libdbus-1-dev for the native-Wayland leg)")
endif()

# OpenXR loader — CMake package (from CMAKE_PREFIX_PATH, e.g. the from-source
# loader in scripts/build_linux.sh) → system library → fatal.
set(OPENXR_FOUND FALSE)
find_package(OpenXR QUIET CONFIG)
if(OpenXR_FOUND)
    set(OPENXR_FOUND TRUE)
    message(STATUS "Found OpenXR via find_package")
endif()

if(NOT OPENXR_FOUND)
    find_library(OPENXR_LOADER_LIB NAMES openxr_loader)
    if(OPENXR_LOADER_LIB)
        set(OPENXR_FOUND TRUE)
        add_library(OpenXR::openxr_loader SHARED IMPORTED)
        set_target_properties(OpenXR::openxr_loader PROPERTIES
            IMPORTED_LOCATION "${OPENXR_LOADER_LIB}")
        message(STATUS "Found OpenXR loader: ${OPENXR_LOADER_LIB}")
    endif()
endif()

if(NOT OPENXR_FOUND)
    message(FATAL_ERROR "OpenXR not found. Build the loader from source (scripts/build_linux.sh) or install libopenxr-loader1.")
endif()

add_executable(gaussian_splatting_handle_vk_linux
    main.cpp
    clickthrough.cpp # input-region punch-through (Ctrl+T transparent mode)
    stb_impl.cpp     # stb_image for the Library thumbnails (common defines it on Windows/macOS only)
)

target_include_directories(gaussian_splatting_handle_vk_linux PRIVATE
    ${CMAKE_SOURCE_DIR}/openxr_includes
    ${CMAKE_SOURCE_DIR}/common
    ${CMAKE_SOURCE_DIR}/3dgs_common
)

target_link_libraries(gaussian_splatting_handle_vk_linux PRIVATE
    sr_common_base
    gs_renderer
    gs_browser              # the Library + the viewer chrome (3dgs_common/browser/, displayxr::ui)
    OpenXR::openxr_loader
    Vulkan::Vulkan
    displayxr::linux_window # the ONE Linux window: X11 or Wayland, header bar, drag
    ${CMAKE_DL_LIBS}
)

# Splat renderer selection (mirrors windows/CMakeLists.txt, but the Linux leg
# DEFAULTS TO GRAPHICS). The Linux target is the integrated-Intel-GPU (tile-based
# Xe) path, where the graphics-pipeline renderer (GsAdrenoRenderer: splat.vert/
# splat.frag) is the right fit — and the desktop head-to-head showed it also wins
# on immediate-mode GPUs (cheaper radix sort: sorts N gaussians, not N×8
# fragments). Note gs_renderer_select.h's own default on desktop x86_64 is
# COMPUTE, so this GRAPHICS default is what flips the Linux leg to the graphics
# shaders. Override with -DGS_RENDERER=COMPUTE (legacy) or AUTO (selector default).
set(GS_RENDERER "GRAPHICS" CACHE STRING "Splat renderer: AUTO | COMPUTE | GRAPHICS (Linux default: GRAPHICS)")
set_property(CACHE GS_RENDERER PROPERTY STRINGS AUTO COMPUTE GRAPHICS)
if(GS_RENDERER STREQUAL "GRAPHICS")
    target_compile_definitions(gaussian_splatting_handle_vk_linux PRIVATE GS_RENDERER_GRAPHICS=1)
elseif(GS_RENDERER STREQUAL "COMPUTE")
    target_compile_definitions(gaussian_splatting_handle_vk_linux PRIVATE GS_RENDERER_COMPUTE=1)
endif()
message(STATUS "gaussian_splatting_handle_vk_linux splat renderer: ${GS_RENDERER}")

# Copy bundled default scene next to the exe (auto-loaded at startup). Shared
# with the macОS leg — no need to duplicate the 3.9 MB asset under linux/.
set(BUNDLED_SCENE "${CMAKE_SOURCE_DIR}/macos/assets/butterfly.spz")
if(EXISTS "${BUNDLED_SCENE}")
    add_custom_command(TARGET gaussian_splatting_handle_vk_linux POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${BUNDLED_SCENE}"
            "$<TARGET_FILE_DIR:gaussian_splatting_handle_vk_linux>/butterfly.spz"
        COMMENT "Copying bundled butterfly.spz next to exe")
endif()

# The Library's sample thumbnails (thumbs/<stem>_2x1.png) next to the executable,
# beside butterfly.spz (3dgs_common/browser/browser.cmake). The .deb ships the
# same folder (scripts/package_deb_linux.sh).
gs_copy_browser_samples(gaussian_splatting_handle_vk_linux)
