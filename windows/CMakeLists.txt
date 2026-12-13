# Copyright 2025, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Standalone build — lives inside displayxr-demo-gaussiansplat repo as
# windows/CMakeLists.txt. Assumes sibling dirs: ../common, ../3dgs_common,
# ../openxr_includes. Top-level CMakeLists.txt is expected to have already
# added ../common and ../3dgs_common as subdirectories, exposing
# `sr_common_base`, `sr_common`, and `gs_renderer` targets.

cmake_minimum_required(VERSION 3.21)

if(NOT WIN32)
    return()
endif()

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

find_package(Vulkan QUIET)
if(NOT Vulkan_FOUND)
    message(STATUS "Vulkan SDK not found — skipping gaussian_splatting_handle_vk_win")
    return()
endif()
message(STATUS "Found Vulkan: ${Vulkan_LIBRARY}")

# Prebuilt-loader arch subdir (the Khronos SDK ships x64/ and ARM64/). Defaults
# to x64; follows an ARM64 MSVC target, or pass -DDISPLAYXR_TARGET_ARCH=ARM64.
# The selected arch is searched first; x64 stays as a fallback so the default
# x64 build is unaffected.
if(NOT DEFINED DISPLAYXR_TARGET_ARCH)
    if(CMAKE_CXX_COMPILER_ARCHITECTURE_ID MATCHES "ARM64" OR CMAKE_GENERATOR_PLATFORM MATCHES "ARM64")
        set(DISPLAYXR_TARGET_ARCH "ARM64")
    else()
        set(DISPLAYXR_TARGET_ARCH "x64")
    endif()
endif()
if(DISPLAYXR_TARGET_ARCH MATCHES "[Aa][Rr][Mm]64")
    set(_OXR_ARCH_DIR "ARM64")
else()
    set(_OXR_ARCH_DIR "x64")
endif()

# OpenXR loader — CONFIG pkg first, then a user-specified OpenXR_ROOT fallback.
set(OPENXR_FOUND FALSE)
find_package(OpenXR QUIET CONFIG)
if(OpenXR_FOUND)
    set(OPENXR_FOUND TRUE)
    message(STATUS "Found OpenXR via find_package")
endif()

if(NOT OPENXR_FOUND AND DEFINED OpenXR_ROOT)
    find_library(OPENXR_LOADER_LIB
        NAMES openxr_loader openxr_loader-1_0
        PATHS "${OpenXR_ROOT}/${_OXR_ARCH_DIR}/lib" "${OpenXR_ROOT}/x64/lib" "${OpenXR_ROOT}/lib" "${OpenXR_ROOT}/bin"
        NO_DEFAULT_PATH
    )
    if(OPENXR_LOADER_LIB)
        set(OPENXR_FOUND TRUE)
        add_library(OpenXR::openxr_loader SHARED IMPORTED)
        find_file(OPENXR_LOADER_DLL
            NAMES openxr_loader.dll openxr_loader-1_0.dll
            PATHS "${OpenXR_ROOT}/${_OXR_ARCH_DIR}/bin" "${OpenXR_ROOT}/x64/bin" "${OpenXR_ROOT}/bin"
            NO_DEFAULT_PATH
        )
        if(OPENXR_LOADER_DLL)
            set_target_properties(OpenXR::openxr_loader PROPERTIES
                IMPORTED_LOCATION "${OPENXR_LOADER_DLL}"
                IMPORTED_IMPLIB "${OPENXR_LOADER_LIB}"
            )
        else()
            set_target_properties(OpenXR::openxr_loader PROPERTIES
                IMPORTED_IMPLIB "${OPENXR_LOADER_LIB}"
            )
        endif()
    endif()
endif()

if(NOT OPENXR_FOUND)
    message(FATAL_ERROR "OpenXR not found. Provide -DOpenXR_ROOT=<path> or install via vcpkg.")
endif()

# ── Ghost hands (hands/) ──────────────────────────────────────────────────
# The model viewer's translucent hands (displayxr-demo-modelviewer
# model_common/hand_renderer + hand_skin), drawn over the splats by
# hands/gs_hand_overlay. Windows leg only, like the hand gestures.
#
# tinygltf (header-only, MIT; bundles nlohmann/json) reads the embedded rigged
# hand .glb — the same pin as the model viewer.
include(FetchContent)
FetchContent_Declare(tinygltf
    GIT_REPOSITORY https://github.com/syoyo/tinygltf.git
    GIT_TAG        v2.9.3
)
set(TINYGLTF_HEADER_ONLY  ON  CACHE INTERNAL "" FORCE)
set(TINYGLTF_INSTALL      OFF CACHE INTERNAL "" FORCE)
set(TINYGLTF_BUILD_LOADER_EXAMPLE OFF CACHE INTERNAL "" FORCE)
FetchContent_MakeAvailable(tinygltf)

find_program(GLSLANGVALIDATOR_COMMAND glslangValidator)
if(NOT GLSLANGVALIDATOR_COMMAND)
    message(FATAL_ERROR "glslangValidator required — install the Vulkan SDK")
endif()
set(HAND_DIR "${CMAKE_CURRENT_SOURCE_DIR}/hands")
set(HAND_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/hands_gen")
file(MAKE_DIRECTORY "${HAND_GEN_DIR}")
set(HAND_GENERATED "")
foreach(_stage vert frag)
    set(_src "${HAND_DIR}/shaders/hand.${_stage}")
    set(_hdr "${HAND_GEN_DIR}/hand.${_stage}.h")
    add_custom_command(
        OUTPUT "${_hdr}"
        COMMAND ${GLSLANGVALIDATOR_COMMAND} -V --target-env vulkan1.2 "${_src}"
                --vn hand_${_stage}_data -o "${_hdr}"
        DEPENDS "${_src}"
        COMMENT "Compiling SPIR-V: hand.${_stage}"
    )
    list(APPEND HAND_GENERATED "${_hdr}")
endforeach()
# The Ultraleap GenericHand (Apache-2.0, hands/assets/THIRD_PARTY.md) is
# compiled in as a byte array: the installer does not have to ship it.
set(HAND_MESH_GLB "${HAND_DIR}/assets/ultraleap_generic_hand_left.glb")
set(HAND_MESH_HEADER "${HAND_GEN_DIR}/hand_mesh_glb.h")
add_custom_command(
    OUTPUT "${HAND_MESH_HEADER}"
    COMMAND ${CMAKE_COMMAND} "-DIN=${HAND_MESH_GLB}" "-DOUT=${HAND_MESH_HEADER}" -DVAR=kHandMeshGlb
            -P "${HAND_DIR}/cmake/embed_binary.cmake"
    DEPENDS "${HAND_MESH_GLB}" "${HAND_DIR}/cmake/embed_binary.cmake"
    COMMENT "Embedding the rigged hand mesh"
)
list(APPEND HAND_GENERATED "${HAND_MESH_HEADER}")

add_executable(gaussian_splatting_handle_vk_win WIN32
    main.cpp
    xr_session.cpp
    xr_session.h
    gs_hand_tracking.cpp
    gs_hand_tracking.h
    ${CMAKE_SOURCE_DIR}/3dgs_common/gs_hand_gestures.cpp
    ${CMAKE_SOURCE_DIR}/3dgs_common/gs_orbit_motion.cpp
    hands/gs_hand_overlay.cpp
    hands/gs_hand_overlay.h
    hands/hand_renderer.cpp
    hands/hand_renderer.h
    hands/hand_skin.cpp
    hands/hand_skin.h
    hands/hand_skin_gltf.cpp
    hands/hand_vk_buffer.cpp
    hands/hand_vk_buffer.h
    hands/hand_log.h
    ${HAND_GENERATED}
    resource.rc
)

target_include_directories(gaussian_splatting_handle_vk_win PRIVATE
    ${CMAKE_SOURCE_DIR}/openxr_includes
    ${CMAKE_SOURCE_DIR}/3dgs_common
    ${HAND_DIR}
    ${HAND_GEN_DIR}
    ${tinygltf_SOURCE_DIR}
)

target_link_libraries(gaussian_splatting_handle_vk_win PRIVATE
    sr_common_base
    sr_common
    gs_renderer
    gs_browser              # the Library + the viewer chrome (3dgs_common/browser/)
    ole32                   # IFileOpenDialog, the Library's "Add folder..."
    OpenXR::openxr_loader
    Vulkan::Vulkan
    d3d11
    d2d1
    dwrite
    comdlg32
)

# Splat-renderer selection (see gs_renderer_select.h). AUTO = chosen at RUN
# time from the GPU the session actually runs on (gs_auto_renderer.h): graphics
# on a tile-based GPU (Qualcomm Adreno, i.e. Snapdragon-X / Windows-on-ARM, where
# this x64 exe runs emulated and a compile-time _M_ARM64 test never fires),
# compute otherwise; DXR_GS_RENDERER=compute|graphics overrides it per launch.
# GRAPHICS / COMPUTE are hard compile-time pins that ignore the env var — force
# GRAPHICS to benchmark the TBDR path on an immediate-mode desktop GPU (the gate
# the desktop-eval plan requires before flipping any default on Windows), or
# COMPUTE to pin the legacy path.
set(GS_RENDERER "AUTO" CACHE STRING "Splat renderer: AUTO | COMPUTE | GRAPHICS")
set_property(CACHE GS_RENDERER PROPERTY STRINGS AUTO COMPUTE GRAPHICS)
if(GS_RENDERER STREQUAL "GRAPHICS")
    target_compile_definitions(gaussian_splatting_handle_vk_win PRIVATE GS_RENDERER_GRAPHICS=1)
elseif(GS_RENDERER STREQUAL "COMPUTE")
    target_compile_definitions(gaussian_splatting_handle_vk_win PRIVATE GS_RENDERER_COMPUTE=1)
endif()

if(MSVC)
    # /utf-8: tell MSVC the source files are UTF-8 (and the runtime
    # char set is UTF-8). Without this MSVC reads source literals
    # using the system codepage (Windows-1252 on US machines) and
    # mangles multi-byte glyphs like the "…" in "Open…" into
    # Mojibake (e.g. "Openâ€¦") at compile time. Affects the button
    # labels rendered by sr_common's HUD.
    target_compile_options(gaussian_splatting_handle_vk_win PRIVATE /utf-8)

    # /MANIFESTINPUT is resolved against the linker's working directory: the
    # top of the build tree under Ninja, but this target's own binary dir under
    # the Visual Studio generators (there the link used to fail unless the
    # manifest was copied into <build>/windows by hand).
    if(CMAKE_GENERATOR MATCHES "Visual Studio")
        set(_manifest_base "${CMAKE_CURRENT_BINARY_DIR}")
    else()
        set(_manifest_base "${CMAKE_BINARY_DIR}")
    endif()
    file(RELATIVE_PATH _manifest_rel
        "${_manifest_base}"
        "${CMAKE_CURRENT_SOURCE_DIR}/sr_3dgs_openxr_ext_vk.manifest")
    set_target_properties(gaussian_splatting_handle_vk_win PROPERTIES
        LINK_FLAGS "/MANIFEST:EMBED /MANIFESTINPUT:${_manifest_rel}"
    )
endif()

# Copy OpenXR loader DLL next to exe. Use $<TARGET_FILE:...> rather than the
# IMPORTED_LOCATION property: the Khronos OpenXR CONFIG package only sets the
# *config-specific* IMPORTED_LOCATION_<CONFIG> (e.g. IMPORTED_LOCATION_RELWITHDEBINFO),
# leaving the generic IMPORTED_LOCATION unset. get_target_property(... IMPORTED_LOCATION)
# would return NOTFOUND, silently skipping the copy and shipping an exe with no
# loader next to it (the installer's `File openxr_loader.dll` then fails). The
# generator expression resolves the correct per-config DLL path.
if(TARGET OpenXR::openxr_loader)
    add_custom_command(TARGET gaussian_splatting_handle_vk_win POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:OpenXR::openxr_loader>"
            "$<TARGET_FILE_DIR:gaussian_splatting_handle_vk_win>"
        COMMENT "Copying OpenXR loader DLL"
    )
endif()

# SimulatedRealityVulkanBeta.dll (the Leia SR Vulkan weaver) is intentionally
# NOT bundled here. It is a Leia SDK binary shipped by the Leia plug-in
# installer next to DisplayXR-LeiaSR.dll, which loads it from its own directory
# (displayxr-leia-plugin, leia_dp_factory_vk). Vendor binaries must not appear
# in vendor-neutral DisplayXR demos.

# Copy bundled default scene next to the exe.
set(BUNDLED_SCENE "${CMAKE_CURRENT_SOURCE_DIR}/assets/butterfly.spz")
if(EXISTS "${BUNDLED_SCENE}")
    add_custom_command(TARGET gaussian_splatting_handle_vk_win POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${BUNDLED_SCENE}" "$<TARGET_FILE_DIR:gaussian_splatting_handle_vk_win>/butterfly.spz"
        COMMENT "Copying bundled butterfly.spz next to exe"
    )
endif()

# The Library's sample thumbnails (thumbs/<stem>_2x1.png) next to the exe, beside
# butterfly.spz (3dgs_common/browser/browser.cmake). The installer ships the folder.
gs_copy_browser_samples(gaussian_splatting_handle_vk_win)

# Copy the DisplayXR shell sidecar (.displayxr.json + icons) next to the exe
# so the installer / shell scanner picks it up.
displayxr_install_manifest(gaussian_splatting_handle_vk_win
    "${CMAKE_CURRENT_SOURCE_DIR}/displayxr")
