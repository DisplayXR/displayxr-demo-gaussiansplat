# Copyright 2025, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Standalone build (displayxr-demo-gaussiansplat repo). Identical to the
# in-tree CMakeLists.txt since 3dgs_common has no path references that reach
# outside its own directory. Synced by publish-demo-gaussiansplat.yml.

cmake_minimum_required(VERSION 3.21)
project(gs_renderer_lib LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

find_package(Vulkan REQUIRED)

# ── Niantic SPZ format support (FetchContent) ────────────────────────────
include(FetchContent)

find_package(ZLIB QUIET)
if(NOT ZLIB_FOUND)
    message(STATUS "System zlib not found — fetching via FetchContent")
    FetchContent_Declare(zlib
        GIT_REPOSITORY https://github.com/madler/zlib.git
        GIT_TAG        v1.3.1
    )
    set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(zlib)
    set(SPZ_ZLIB_TARGET zlibstatic)
else()
    set(SPZ_ZLIB_TARGET ZLIB::ZLIB)
endif()

# zstd — required since SPZ header version 4: the NGSP container stores each
# attribute as its own ZSTD stream (load-spz.cc: decompressNgspStreams). Built
# from source the same way spz is (SOURCE_SUBDIR _skip + our own add_library),
# so it inherits this directory's CMAKE_MSVC_RUNTIME_LIBRARY (static CRT) and
# needs none of zstd's own build options. Only common/ + compress/ +
# decompress/ are needed; ZSTD_DISABLE_ASM keeps the x86-64 .S out (MSVC
# cannot assemble it, and the C fallback is correct everywhere).
find_package(zstd QUIET)
if(TARGET zstd::libzstd_static)
    # A system zstd is used only when it offers a STATIC target: the app links
    # the static CRT and ships no side-by-side DLLs.
    set(SPZ_ZSTD_TARGET zstd::libzstd_static)
else()
    message(STATUS "Static system zstd not found — fetching via FetchContent")
    FetchContent_Declare(zstd
        URL      https://github.com/facebook/zstd/releases/download/v1.5.6/zstd-1.5.6.tar.gz
        URL_HASH SHA256=8c29e06cf42aacc1eafc4077ae2ec6c6fcb96a626157e0593d5e82a34fd403c1
        SOURCE_SUBDIR _skip
    )
    FetchContent_MakeAvailable(zstd)
    file(GLOB _ZSTD_SRCS
        "${zstd_SOURCE_DIR}/lib/common/*.c"
        "${zstd_SOURCE_DIR}/lib/compress/*.c"
        "${zstd_SOURCE_DIR}/lib/decompress/*.c"
    )
    add_library(zstd_lib STATIC ${_ZSTD_SRCS})
    target_include_directories(zstd_lib PUBLIC "${zstd_SOURCE_DIR}/lib")
    target_compile_definitions(zstd_lib PRIVATE ZSTD_DISABLE_ASM=1 XXH_NAMESPACE=ZSTD_)
    if(MSVC)
        set_target_properties(zstd_lib PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()
    set(SPZ_ZSTD_TARGET zstd_lib)
endif()

# Pinned to upstream main, NOT a tag: v4 (`LATEST_SPZ_HEADER_VERSION = 4`,
# smallest-three quaternions from v3, ZSTD NGSP container from v4) landed after
# v3.0.0. Files written by @playcanvas/splat-transform 3.3.3 are v4, and the
# v1.1.0 loader this repo used to pin accepted versions 1–2 only — it returned
# an empty cloud whose `convertCoordinates()` then did `numCoeffs / numPoints`
# with numPoints == 0, i.e. the INT_DIVIDE_BY_ZERO (0xC0000094) crash. Keep this
# SHA identical to android/src/main/cpp/CMakeLists.txt.
FetchContent_Declare(spz
    GIT_REPOSITORY https://github.com/nianticlabs/spz.git
    GIT_TAG        affd0ecea7fbb4c265ee119475af7ee5b2997482
    SOURCE_SUBDIR  _skip
)
FetchContent_MakeAvailable(spz)

# No source patching any more: upstream now includes <algorithm> and <limits>
# itself and no longer compile-time-divides by zero, so the historical
# splat-types.{h,cc} rewrites are gone. `constexpr `→`inline ` in particular
# MUST NOT come back — upstream has `inline constexpr` tables and a
# `constexpr int SH_MAX_DEGREE` used as an array bound, both of which that
# blanket replace would break. M_PI in splat-types.h is still MSVC-sensitive,
# but upstream's splat-c-types.h now #defines _USE_MATH_DEFINES itself right
# before <math.h>, so nothing is needed from us.
add_library(spz_lib STATIC
    ${spz_SOURCE_DIR}/src/cc/load-spz.cc
    ${spz_SOURCE_DIR}/src/cc/splat-c-types.cc
    ${spz_SOURCE_DIR}/src/cc/splat-types.cc
)
target_include_directories(spz_lib PUBLIC ${spz_SOURCE_DIR}/src/cc)
target_link_libraries(spz_lib PRIVATE ${SPZ_ZLIB_TARGET} ${SPZ_ZSTD_TARGET})
set_target_properties(spz_lib PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
if(MSVC)
    # No _USE_MATH_DEFINES / /FIalgorithm here any more: upstream's
    # splat-c-types.h defines the former itself (ours only produced a C4005
    # redefinition warning in every TU) and splat-types.h includes <algorithm>.
    set_target_properties(spz_lib PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
endif()

# libwebp — required by the SOG reader: a `.sog` bundle stores every splat
# attribute as a WebP texture (means / quats / scales / sh0 / shN), and nothing
# already in the tree decodes WebP (stb_image does not, and the drift guard
# forbids re-vendoring an image decoder here anyway — see
# .github/workflows/no-vendored-math.yml). Fetched the same way zstd is: a
# release tarball pinned by SHA256 (a moving branch is what the SPZ comment
# above records the pain of), from the project's own download host rather than
# GitHub's generated archives.
#
# DECODE ONLY. Every WEBP_BUILD_* tool is forced OFF — they pull libpng /
# giflib / SDL, none of which a build machine is required to have — and we link
# `webpdecoder`, the decoder-only library, not `webp`. WEBP_BUILD_EXTRAS off
# also keeps its `set_version` / stub-file machinery out of the way. The
# targets inherit this directory's CMAKE_MSVC_RUNTIME_LIBRARY (static CRT), the
# same mechanism zlib and zstd rely on.
# Keep this block identical to android/src/main/cpp/CMakeLists.txt.
set(WEBP_BUILD_ANIM_UTILS OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_CWEBP      OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_DWEBP      OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_GIF2WEBP   OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_IMG2WEBP   OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_VWEBP      OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_WEBPINFO   OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_LIBWEBPMUX OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_WEBPMUX    OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_EXTRAS     OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_FUZZTEST   OFF CACHE BOOL "" FORCE)
FetchContent_Declare(libwebp
    URL      https://storage.googleapis.com/downloads.webmproject.org/releases/webp/libwebp-1.5.0.tar.gz
    URL_HASH SHA256=7d6fab70cf844bf6769077bd5d7a74893f8ffd4dfb42861745750c63c2a5c92c
)
FetchContent_MakeAvailable(libwebp)
if(TARGET webpdecoder)
    set(SOG_WEBP_TARGET webpdecoder)
else()
    # Older libwebp releases only expose the combined library.
    set(SOG_WEBP_TARGET webp)
endif()
if(MSVC)
    set_target_properties(${SOG_WEBP_TARGET} PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
endif()

# ── SPIR-V shader compilation ────────────────────────────────────────────
find_program(GLSLANGVALIDATOR_COMMAND glslangValidator)
if(NOT GLSLANGVALIDATOR_COMMAND)
    message(FATAL_ERROR "glslangValidator required — install the Vulkan SDK")
endif()

set(SHADER_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
set(SHADER_SOURCES
    # Compute compositor (GsRenderer) — immediate-mode desktop path.
    shaders/precomp_cov3d.comp
    shaders/preprocess.comp
    shaders/prefix_sum.comp
    shaders/preprocess_sort.comp
    shaders/hist.comp
    shaders/sort.comp
    shaders/tile_boundary.comp
    shaders/render.comp
    # Graphics pipeline (GsAdrenoRenderer) — TBDR path, also built on desktop so
    # the renderer is selectable at compile time (gs_renderer_select.h) or at
    # run time from the GPU vendor (gs_auto_renderer.h, the Windows default). The
    # glslangValidator loop infers stage from extension, so .vert/.frag here
    # compile the same way (header splat.vert.h, var splat_vert_data, etc.).
    # precomp_cov3d/hist/sort are shared with the compute path above.
    shaders/adreno_preprocess.comp
    shaders/splat_keys.comp
    shaders/splat.vert
    shaders/splat.frag
    # Present pass: splat render target -> UNORM view of the swapchain image
    # (replaces blit + scratch + vkCmdCopyImage, gauss #143).
    shaders/present.vert
    shaders/present.frag
    # The backdrop wall behind an object scene (gs_backdrop.h): drawn before the splats.
    shaders/backdrop.frag
    # The Library's 3D grid (browser/grid_3d_renderer.cpp): each tile's view pair drawn
    # into the projection views while the Library shows with its 3D switch on.
    shaders/grid_3d.vert
    shaders/grid_3d.frag
)

set(SHADER_HEADERS "")
# SPIR-V target env — a CORRECTNESS pin, not a compatibility one.
#
# shaders/sort.comp specializes a shared-memory array size from the reported
# subgroup size, so it needs the size it was specialized with to be the size
# the driver actually dispatches. The Vulkan spec grants that only while
# varying subgroup size is NOT allowed, and it lists SPIR-V >= 1.6 as one of
# the three things that allow it — no flag, no pNext, just the module version.
# glslangValidator emits SPIR-V 1.6 for --target-env vulkan1.3.
#
# Measured on the Linux target hardware (Intel PTL, Mesa 26.0.8): at SPIR-V
# 1.5 the driver honours the reported 32; at SPIR-V 1.6 with identical
# pipeline state it reports 32 and dispatches 16. The symptom is a
# mis-sorted, garbled splat list with no validation error at all.
#
# So bumping this needs the requiredSubgroupSize pin to land first. The
# renderers re-check the emitted module at init (gsSpirvAllowsVaryingSubgroupSize)
# because a build-system pin is not evidence.
set(GS_SPIRV_TARGET_ENV "vulkan1.2" CACHE STRING
    "glslangValidator --target-env. Must stay <= vulkan1.2 (SPIR-V <= 1.5) — see above.")
if(NOT GS_SPIRV_TARGET_ENV MATCHES "^vulkan1\\.[012]$")
    message(FATAL_ERROR
        "GS_SPIRV_TARGET_ENV='${GS_SPIRV_TARGET_ENV}' emits SPIR-V 1.6+, which implicitly "
        "allows a varying subgroup size and breaks shaders/sort.comp's shared-memory "
        "sizing. Keep vulkan1.0/1.1/1.2, or add "
        "VkPipelineShaderStageRequiredSubgroupSizeCreateInfo to both renderers first.")
endif()

foreach(GLSL_REL ${SHADER_SOURCES})
    get_filename_component(GLSL_NAME ${GLSL_REL} NAME)
    string(MAKE_C_IDENTIFIER ${GLSL_NAME} IDENTIFIER)
    set(VARNAME "${IDENTIFIER}_data")
    set(HEADER "${CMAKE_CURRENT_BINARY_DIR}/${GLSL_NAME}.h")
    set(GLSL_SRC "${CMAKE_CURRENT_SOURCE_DIR}/${GLSL_REL}")
    add_custom_command(
        OUTPUT ${HEADER}
        COMMAND ${GLSLANGVALIDATOR_COMMAND}
            -V --target-env ${GS_SPIRV_TARGET_ENV}
            -I${SHADER_INCLUDE_DIR}
            ${GLSL_SRC}
            --vn ${VARNAME}
            -o ${HEADER}
        DEPENDS ${GLSL_SRC} ${SHADER_INCLUDE_DIR}/common.glsl ${SHADER_INCLUDE_DIR}/backdrop.glsl
                ${SHADER_INCLUDE_DIR}/reveal.glsl
        COMMENT "Compiling SPIR-V: ${GLSL_NAME}"
    )
    list(APPEND SHADER_HEADERS ${HEADER})
endforeach()

add_library(gs_renderer STATIC
    gs_renderer.h
    gs_renderer.cpp
    gs_adreno_renderer.h
    gs_adreno_renderer.cpp
    gs_renderer_select.h
    gs_auto_renderer.h
    gs_auto_renderer.cpp
    gs_perf_knobs.h
    gs_perf_knobs.cpp
    gs_render_quality.h
    gs_render_quality.cpp
    gs_sort_share.h
    gs_sort_share.cpp
    gs_renderer_choice.h
    gs_scene_loader.h
    gs_scene_loader.cpp
    gs_scene_prepare.h
    gs_scene_prepare.cpp
    gs_load_queue.h
    gs_load_queue.cpp
    gs_spz_loader.h
    gs_spz_loader.cpp
    gs_sog_loader.h
    gs_sog_loader.cpp
    gs_camera_rig.h
    gs_camera_rig.cpp
    gs_viewpoints.h
    gs_viewpoints.cpp
    gs_comfort.h
    gs_comfort.cpp
    gs_roam.h
    gs_roam.cpp
    gs_scene_fit.h
    gs_scene_fit.cpp
    gs_raycast.h
    gs_raycast.cpp
    gs_thumbnail.h
    gs_thumbnail.cpp
    gs_vulkan_utils.h
    gs_vulkan_utils.cpp
    ${SHADER_HEADERS}
)

target_include_directories(gs_renderer PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)

target_link_libraries(gs_renderer PUBLIC
    Vulkan::Vulkan
    spz_lib
    # Header-only displayxr-common rules: vk_frame_ring.h (dxr::VkFrameRing),
    # which gs_adreno_renderer.h includes. Defined by common/ (added first).
    displayxr::rules
    # dxr_rig_transition (dxr_view_math.c): the stored viewpoints' move
    # (gs_viewpoints.cpp) uses the shared interpolator, never a second one.
    displayxr::math_core
)

# gs_spz_loader.cpp peels the gzip wrapper itself before handing the payload to
# spz (see the comment there), so it needs zlib directly — spz_lib links it
# PRIVATE and therefore does not propagate it. gs_sog_loader.cpp needs the same
# zlib (a SOG bundle is a PKZip: raw inflate per member) plus the WebP decoder.
target_link_libraries(gs_renderer PRIVATE ${SPZ_ZLIB_TARGET} ${SOG_WEBP_TARGET})
target_include_directories(gs_renderer PRIVATE "${libwebp_SOURCE_DIR}/src")

# ── The in-app Library and the viewer chrome (browser/, shared with Android) ──
# The desktop legs' Library (Samples, Recent and the user's folders) and the viewer
# chrome (top bar, dock / rail, More, sheets, the setting chip), drawn with
# displayxr-common's viewer kit (displayxr::ui) over its content browser
# (displayxr::browser). The same sources compile into the Android app
# (android/src/main/cpp/CMakeLists.txt); browser.cmake lists them. See browser/README.md.
if(NOT ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/browser/browser.cmake)
    add_library(gs_browser STATIC
        ${GS_BROWSER_SOURCES}
        ${GS_BROWSER_DIR}/log_desktop.cpp   # mp::Log -> the app's log
    )
    target_include_directories(gs_browser PUBLIC
        ${GS_BROWSER_DIR}                                  # browser_hud.h, desktop_places.h, sample_splats.h
        ${CMAKE_CURRENT_SOURCE_DIR}/../openxr_includes     # openxr/*.h + XR_DXR_*.h
    )
    target_include_directories(gs_browser PRIVATE
        ${GS_BROWSER_INCLUDE_DIRS}
        ${CMAKE_CURRENT_BINARY_DIR})                       # grid_3d.{vert,frag}.h (SHADER_HEADERS)
    add_dependencies(gs_browser gs_renderer)               # ... generated by gs_renderer's build
    if(NOT TARGET displayxr::ui)
        message(FATAL_ERROR "displayxr::ui (displayxr-common common/ui) was not built: it needs the Vulkan headers")
    endif()
    target_link_libraries(gs_browser PUBLIC
        Vulkan::Vulkan
        displayxr::browser   # "dxr_browser/<file>.h"
        displayxr::ui        # "dxr_ui/<file>.h" + Dear ImGui: the HUD, the viewer chrome
    )
    target_link_libraries(gs_browser PRIVATE
        displayxr::rules     # stb_image.h (splat_provider.cpp)
    )
    set_target_properties(gs_browser PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        target_compile_options(gs_browser PRIVATE /utf-8)
        set_target_properties(gs_browser PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()
endif()

# ── gs_fit_probe — the scene fit on a command line ───────────────────────
# Desktop only, and NOT part of any shipped artifact: it exists so the framing
# numbers can be compared across assets and viewports without a GPU, a window
# or an installed runtime. It links gs_renderer for the loaders (.ply / .spz /
# .sog all live there) but calls no Vulkan entry point at run time.
#
# Android builds this directory through android/src/main/cpp/CMakeLists.txt,
# which compiles a CURATED source list and never sees this file.
if(NOT ANDROID)
    add_executable(gs_fit_probe gs_fit_probe.cpp)
    target_link_libraries(gs_fit_probe PRIVATE gs_renderer)
    set_target_properties(gs_fit_probe PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_fit_probe PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_ply_loader_test: unit test for ParsePlyFile (gs_scene_loader.cpp).
    # Writes tiny synthetic PLYs (standard 62-float, degree-0 14-float, degree
    # 1/2/3, unknown extra properties, double/integer properties, big-endian,
    # ascii, elements before/after vertex, refusals) to the temp dir and checks
    # the decode. Compiles the loader directly — no Vulkan, no GPU. CI runs it on
    # Linux (build-linux.yml); exit code 0 = pass.
    add_executable(gs_ply_loader_test gs_ply_loader_test.cpp gs_scene_loader.cpp)
    target_include_directories(gs_ply_loader_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(gs_ply_loader_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_ply_loader_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_sog_loader_test: unit test for ParseSogFile (gs_sog_loader.cpp). SOG
    # version 3 decodes to the same cloud as version 2 (two encodings of one
    # synthetic scene in testdata/sog/), the version gate, and where the camera
    # block is read from (extras.displayxr.camera before the top level). Links
    # gs_renderer for the loader; calls no Vulkan entry point. CI runs it on
    # Linux with the testdata dir as its argument; exit 0 = pass.
    add_executable(gs_sog_loader_test gs_sog_loader_test.cpp)
    target_link_libraries(gs_sog_loader_test PRIVATE gs_renderer ${SPZ_ZLIB_TARGET})
    set_target_properties(gs_sog_loader_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_sog_loader_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_viewpoints_test: stored viewpoints (gs_viewpoints.h): the move between
    # views about the focus (shared path vectors, exact ends, spread eased
    # mid-flight, duration by size, latest step wins, display <-> camera, a rig
    # that cannot be interpolated placed at once), the display-rig
    # placement, stepping. Links gs_renderer for gs_viewpoints.cpp and the shared
    # rig math; calls no Vulkan entry point. CI runs it on Linux; exit 0 = pass.
    add_executable(gs_viewpoints_test gs_viewpoints_test.cpp)
    target_link_libraries(gs_viewpoints_test PRIVATE gs_renderer ${SPZ_ZLIB_TARGET})
    set_target_properties(gs_viewpoints_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_viewpoints_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_comfort_test: the display rig's comfort rule (gs_comfort.h) on synthetic
    # scenes; with scene files as arguments, its result for each opening view.
    add_executable(gs_comfort_test gs_comfort_test.cpp)
    target_link_libraries(gs_comfort_test PRIVATE gs_renderer ${SPZ_ZLIB_TARGET})
    set_target_properties(gs_comfort_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_comfort_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_load_wait_test: the wait while a scene loads (gs_load_wait.h): the animation's
    # fade and phase, and when the old scene is hidden. CPU-only.
    add_executable(gs_load_wait_test gs_load_wait_test.cpp)
    target_link_libraries(gs_load_wait_test PRIVATE gs_renderer ${SPZ_ZLIB_TARGET})
    set_target_properties(gs_load_wait_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_load_wait_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_reveal_test: a scene that has just loaded assembles (gs_reveal.h): when it runs, the
    # frame it is taken in, and where the dots are (a mirror of the shader). CPU-only.
    add_executable(gs_reveal_test gs_reveal_test.cpp)
    target_link_libraries(gs_reveal_test PRIVATE gs_renderer ${SPZ_ZLIB_TARGET})
    set_target_properties(gs_reveal_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_reveal_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_depth_memory_test: the 3D depth kept between runs (gs_depth_memory.h). No GPU.
    add_executable(gs_depth_memory_test gs_depth_memory_test.cpp)
    set_target_properties(gs_depth_memory_test PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)

    # gs_photo_focus_test: the camera rig's Focus steps (gs_photo_focus.h): the content
    # depth range, the step limits. CPU-only.
    add_executable(gs_photo_focus_test gs_photo_focus_test.cpp)
    target_link_libraries(gs_photo_focus_test PRIVATE gs_renderer ${SPZ_ZLIB_TARGET})
    set_target_properties(gs_photo_focus_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_photo_focus_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_roam_test: standing in a scene and walking through it (gs_roam.h) on a synthetic
    # square; with scene files as arguments, the ground and the starting spot of each.
    add_executable(gs_roam_test gs_roam_test.cpp)
    target_link_libraries(gs_roam_test PRIVATE gs_renderer ${SPZ_ZLIB_TARGET})
    set_target_properties(gs_roam_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_roam_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_library_cache_test: the Library's caches (browser/library_cache.h): the thumbnail
    # key (a replaced file gets a new one), the 500-picture limit and its oldest-first
    # eviction, display-name sanitising and the Android copy-eviction plan. Pure C++ over a
    # temp dir; CI runs it on Linux; exit 0 = pass.
    add_executable(gs_library_cache_test gs_library_cache_test.cpp browser/library_cache.cpp)
    target_include_directories(gs_library_cache_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(gs_library_cache_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_library_cache_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_load_queue_test: loading in the background (gs_load_queue.h) with a stand-in
    # renderer: a newer request drops the older (its `done` never runs), a failure keeps
    # the scene on screen, the old-scene memory rule (gs_scene_prepare.h), and a PLY
    # parse that stops when cancelled. Links gs_renderer for the queue and the loaders;
    # calls no Vulkan entry point. CI runs it on Linux; exit 0 = pass.
    add_executable(gs_load_queue_test gs_load_queue_test.cpp)
    target_link_libraries(gs_load_queue_test PRIVATE gs_renderer ${SPZ_ZLIB_TARGET})
    set_target_properties(gs_load_queue_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_load_queue_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_rest_anchor_test: unit test for the camera-rig rest anchor math
    # (gs_rest_anchor.h, #162): offset of the rest eye from the CURRENT canvas
    # centre, rig gains from an untracked locate, the cancellation. Header-only
    # under test — no Vulkan, no OpenXR. CI runs it on Linux; exit 0 = pass.
    add_executable(gs_rest_anchor_test gs_rest_anchor_test.cpp)
    target_include_directories(gs_rest_anchor_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(gs_rest_anchor_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_rest_anchor_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_hand_gestures_test: the pinch-gesture math (gs_hand_gestures.h, ported
    # from displayxr-demo-modelviewer): hysteresis, one-hand orbit, two-hand
    # zoom/roll, double pinch, tracking loss. Pure C++; exit 0 = pass.
    add_executable(gs_hand_gestures_test gs_hand_gestures_test.cpp gs_hand_gestures.cpp)
    target_include_directories(gs_hand_gestures_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(gs_hand_gestures_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_hand_gestures_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_orbit_motion_test: fling inertia (throw vs place, coast, axis lock,
    # pitch brake) and the reset glide, ported with gs_orbit_motion.h from
    # displayxr-demo-modelviewer. Pure C++; exit 0 = pass.
    add_executable(gs_orbit_motion_test gs_orbit_motion_test.cpp gs_orbit_motion.cpp)
    target_include_directories(gs_orbit_motion_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(gs_orbit_motion_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_orbit_motion_test PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    # gs_renderer_choice_test + gs_render_quality_test: which splat renderer a
    # GPU gets (vendor, DXR_GS_RENDERER, a missing capability) and the render
    # quality's scale rule + its settings text; gs_adaptive_scale_test: the automatic render
    # scale against simulated devices; gs_sort_share_test: when two views can share one
    # depth sort. Pure C++; exit 0 = pass.
    add_executable(gs_renderer_choice_test gs_renderer_choice_test.cpp)
    target_include_directories(gs_renderer_choice_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_executable(gs_render_quality_test gs_render_quality_test.cpp gs_render_quality.cpp)
    target_include_directories(gs_render_quality_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_executable(gs_adaptive_scale_test gs_adaptive_scale_test.cpp)
    target_include_directories(gs_adaptive_scale_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(gs_adaptive_scale_test PRIVATE displayxr::auto_render_scale)
    add_executable(gs_sort_share_test gs_sort_share_test.cpp gs_sort_share.cpp)
    target_include_directories(gs_sort_share_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    foreach(_t gs_renderer_choice_test gs_render_quality_test gs_adaptive_scale_test gs_sort_share_test)
        set_target_properties(${_t} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
        if(MSVC)
            set_target_properties(${_t} PROPERTIES
                MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
            )
        endif()
    endforeach()

    # gs_raycast_probe: build + per-frame cost of the cursor ray cast
    # (gs_raycast.h) on real assets, checked against a brute-force composite.
    add_executable(gs_raycast_probe gs_raycast_probe.cpp)
    target_link_libraries(gs_raycast_probe PRIVATE gs_renderer)
    set_target_properties(gs_raycast_probe PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
    if(MSVC)
        set_target_properties(gs_raycast_probe PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()
endif()
