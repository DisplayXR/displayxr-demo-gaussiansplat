// Copyright 2025, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Linux Vulkan OpenXR 3D Gaussian Splatting viewer (handle app, X11 or Wayland).
 *
 * Linux leg of displayxr-demo-gaussiansplat (#60 build-green harness, upgraded
 * to a real handle app by #76). Mirrors the macOS/Windows legs' OpenXR +
 * Vulkan + gs_renderer flow.
 *
 * WINDOWING — HANDLE app, ONE binary for X11 and native Wayland: the window is
 * displayxr-common's displayxr::linux_window (dxr_linux_window.h), the one
 * Linux window implementation shared with the runtime's test apps and the
 * other demos. The platform is chosen by capability at startup
 * (--platform=x11|wayland|auto; auto = native Wayland when the compositor is
 * ready, else X11 — never from session env vars), and the helper passes
 * XR_DXR_xlib_window_binding or XR_DXR_wayland_surface_binding, so the
 * runtime weaves window-relative and the app receives input. The window
 * defaults to 1920x1080 centered on the panel (XR_DXR_display_info desktop
 * rect); GAUSS_WINDOW="WxH+X+Y" overrides (X,Y absolute virtual-desktop px,
 * X11 only). It carries the shared client-side header bar: LMB on the bar
 * moves the window (phase-snapped on X11), LMB below it orbits the scene.
 * When no window system answers the app falls back to hosted-NULL — which
 * also keeps it startable on the build-green CI runner.
 *
 * INPUT — HandleWindowEvent lists every key and gesture. Ctrl+O shows the
 * in-app Library standalone (Samples, Recent, the user's folders; "Other
 * files..." and "Add folder..." go to a zenity dialog — async fork/exec, no
 * hard dependency: absent zenity logs and no-ops); under a workspace
 * controller it goes to the zenity dialog directly. The runtime supplies
 * per-view rig poses via XR_DXR_view_rig.
 *
 * LIBRARY + VIEWER CHROME — 3dgs_common/browser/ (gs_browser, displayxr-common's
 * displayxr::ui): one full-window XR_DXR window-space layer at the screen plane,
 * submitted last. A standalone launch that names no scene opens on the Library
 * (DXR_GS_BROWSER=0 off, =open always, =scene never). Otherwise the chrome: top
 * bar, dock / rail (2D | 3D, auto-rotate, reset, Object | Scene rig), More,
 * the shortcuts sheet (F1), the info panel (TAB). Transparent mode draws no UI.
 * The display-rig fit runs on the part of the window the chrome leaves free
 * (common/splat_safe_area.h). Only with an app window (hosted-NULL: none).
 *
 * Renderer: selected by linux/CMakeLists.txt (GS_RENDERER, default GRAPHICS —
 * the graphics-pipeline splat path; COMPUTE = the legacy generic path).
 */

#include <vulkan/vulkan.h>

// The in-app Library + the viewer chrome (3dgs_common/browser/, drawn with
// displayxr-common's displayxr::ui) and the 2D/3D chord. BEFORE the window
// header: Xlib's macros (`None`, `Bool`, `Status`, ...) must never reach the
// browser's provider types or dxr::ModeKeyAction, whose `None` enumerator the
// code below therefore never spells (it writes dxr::ModeKeyAction{}).
#include "browser_hud.h"          // gsbrowser:: — the Library + the viewer chrome, one HUD layer
#include "gs_depth_memory.h"     // the 3D depth kept between runs
#include "desktop_places.h"       // gsbrowser::DesktopPlaces / FileSplatIo — samples, recents, folders
#include "library_cache.h"        // dxr::library::TrimThumbnailCache — the thumbnail cache's limit
#include "gs_thumbnail.h"         // GsThumbnailMaker — the Library's picture of a user scene
#include "sample_splats.h"        // gsbrowser::SampleOpenYawRad — a sample's opening turn
#include "gs_capture_info.h"      // a photo-lifted scene's capture camera, for the Info panel
#include "splat_safe_area.h"      // gsdemo::SafeArea — the display-rig fit runs clear of the chrome
#include "tile_clamp.h"       // gsdemo::ClampTileToAtlas: a window larger than the display
#include "mode_keys.h"            // dxr::ResolveModeKey — Ctrl+Shift+3 / +2 / +1

// The Linux window (displayxr::linux_window) — before the OpenXR platform
// header so the window-binding structs see the real Display/Window/wl_* types.
// Keys arrive as X11 keysyms on both backends.
#include "dxr_linux_window.h"
#include "dxr_weave_snap.h"
#include <X11/keysym.h>

#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_DXR_display_info.h>
#include <openxr/XR_DXR_view_rig.h>
#include <openxr/XR_DXR_xlib_window_binding.h>
#include <openxr/XR_DXR_wayland_surface_binding.h>
#include <openxr/XR_DXR_weave.h>                  // xrWeaveSnapWindowRectDXR — drag-time phase snap
#include "dxr_worst_case.h"    // XrDisplayRenderingWorstCaseDXR sizing + v27 table-changed event (ADR-066)
#include "dxr_view_config.h"   // DxrSelectViewConfigType + DxrAliasInactiveViews (displayxr::rules; runtime#1486, ADR-041)

#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <array>
#include <chrono>
#include <atomic>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// ── The app headers, fenced against X11's `None` ────────────────────────────
//
// <X11/X.h> defines `None` as the object-ID macro `0L`. Two shared headers
// declare an enumerator of that name — `dxr::LaunchSrcKind::None` in
// launch_args.h and `GsBoundsSource::None` in gs_scene_fit.h — and with Xlib
// included first each expands to a numeric constant and stops the header
// parsing ("expected identifier before numeric constant"). `None` is a
// perfectly ordinary C++ enumerator; X11 is the one misbehaving.
//
// The macro cannot simply be dropped: Xlib code included above relies on it.
// So it is pushed aside for the whole app-header block and
// restored afterwards — one fence rather than one per header, because this has
// now happened twice and the next shared header to spell a word X11 claimed
// should not need a third. macOS and Windows never see any of it, which is why
// the Linux lane, and only the Linux lane, goes red on it.
#pragma push_macro("None")
#undef None
#include "gs_renderer_select.h"   // GsActiveRenderer (GS_RENDERER in linux/CMakeLists.txt)
#include "gs_load_queue.h"        // GsLoadQueue — scenes load on a worker; the upload is spread over frames
#include "gs_camera_rig.h"        // GsCameraRig / GsRigFlags — the photo-lifted rig
#include "gs_viewpoints.h"        // extras.displayxr.views: stepping + the move between views
#include "gs_orbit_motion.h"      // OrbitPitchRange: how far the orbit may tilt
#include "gs_rest_anchor.h"       // the rig's rest anchor, relative to the canvas (#162)
#include "gs_scene_fit.h"         // the shared, depth-aware display-rig fit
#include "launch_args.h"          // dxr::ParseLaunchArgs — the shared --key=value grammar
#include "url_fetch.h"            // dxr::FetchUrlToCache — --src=<url> (libcurl on Linux)
#include "mode_switch.h"          // dxr::ModeSwitch — the shared 2D<->3D ramp (V / 0-8 keys)
#include "clip_policy.h"          // dxr::ResolveClipPlanes — the transparent-mode ZDP clip
#include "color_policy.h"         // dxr::DisplayReferredToSceneLinear (placeholder clear)
#include "gs_vulkan_utils.h"      // gsIsSrgbFormat, gsChooseSwapchainFormat
#include "clickthrough.h"         // input-region punch-through (Ctrl+T transparent mode)
#include "content_bounds.h"       // dxr::ProjectAabbToCanvasBounds / ChainContentBounds (depth-budget ROI)
#include "content_mask.h"         // dxr::ContentMaskFromCoverage / ChainContentMask (silhouette ROI)
#include "gs_cursor_depth.h"      // depth-aware cursor (XR_DXR_cursor_depth): runtime-drawn, splat ray cast
#pragma pop_macro("None")

// ============================================================================
// Logging
// ============================================================================

#define LOG_INFO(fmt, ...)  fprintf(stdout, "[INFO]  " fmt "\n", ##__VA_ARGS__)
#define LOG_WARN(fmt, ...)  fprintf(stderr, "[WARN]  " fmt "\n", ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) fprintf(stderr, "[ERROR] " fmt "\n", ##__VA_ARGS__)

#define XR_CHECK(call) \
    do { \
        XrResult _r = (call); \
        if (XR_FAILED(_r)) { \
            LOG_ERROR("%s failed: %d", #call, (int)_r); \
            return false; \
        } \
    } while (0)

#define VK_CHECK(call) \
    do { \
        VkResult _r = (call); \
        if (_r != VK_SUCCESS) { \
            LOG_ERROR("%s failed: %d", #call, (int)_r); \
            return false; \
        } \
    } while (0)

// ============================================================================
// Globals
// ============================================================================

static volatile bool g_running = true;
static GsActiveRenderer g_gsRenderer;
// Render quality (gs_render_quality.h): R cycles it, the frame loop hands it to
// the renderer. Remembered per user. Same thread here (the pump runs in-loop).
static GsRenderQuality g_renderQuality = GsRenderQuality::Full;
static GsRenderQualityCycler g_qualityCycler;  // DXR_GS_QUALITY_CYCLE_S (A/B aid)

// Tile basis for a handle app: the app window (window × viewScale, #729-style).
// Falls back to the display size on the hosted-NULL path.
static uint32_t g_windowW = 1920, g_windowH = 1080;

// ── The two rigs (see 3dgs_common/gs_camera_rig.h) ──────────────────────────
// Display rig (everything this leg had before): a fixed 1.5 m virtual display
// with the auto-orbit turntable. Camera rig: frame a photo-lifted scene through
// the camera it was predicted from. The rig is chosen per SCENE — a `camera`
// block in a SOG meta.json means camera rig, its absence means display rig —
// and `--rig=` overrides. g_cameraRigActive is the single live flag; when it is
// false every path below behaves exactly as it did before.
static dxr::LaunchArgs g_launch;        //!< shared flags (--src/--vh/--pose/...)
// --pose=YAW,PITCH[,ZOOM] / --margin / --vh: statements about how the ASSET
// is presented, re-applied on every framing (the Windows leg's g_posePinned /
// g_marginPinned / g_vhPinned). g_openingPoseHeld keeps the turntable off the
// opening pose until the first real input, as on Windows.
static bool  g_posePinned = false;
static bool  g_openingPoseHeld = false;
static GsRigFlags      g_rigFlags;      //!< rig flags (--rig/--fx/--size/...)
static GsCameraRig     g_camRig;        //!< resolved camera rig, valid while active
static bool            g_cameraRigActive = false;
static bool            g_roamActive = false;  //!< ... and it is a walk (gs_roam.h)
//! The framing block's dxr.ipd_factor as the display rig takes it (GsDisplayRigFileIpd):
//! multiplied onto the depth setting in the display-rig descriptor.
static float           g_displayFileIpd = 1.0f;
//! The same for dxr.parallax_factor (GsDisplayRigFileParallax).
static float           g_displayFileParallax = 1.0f;
// Stored viewpoints (extras.displayxr.views; 3dgs_common/gs_viewpoints.h).
static GsViewpoints    g_views;
static GsPhotoLiftSignature g_lastPhotoSig;  //!< the loaded scene's, for the views' rig labels
static bool g_photoScene = false;  //!< a photo scene (GsIsPhotoScene): no turntable on either rig
// The display's height and nominal viewing distance (XR_DXR_display_info): a
// display-rig viewpoint's distance <-> size mapping.
static float g_displayHeightM = 0.0f;
static float g_nominalViewerZ = 0.0f;
// A display rig placed on a stored viewpoint (GsDisplayRigPlacement): its size is
// the pose's, so a refit (resize, the chrome) leaves it alone.
static bool  g_viewPlaced = false;
//! The scene bounds' centre from the load fit: where a display-rig view with no
//! focus looks (GsDisplayRigPlacement).
static float g_boundsCenter[3] = {0.0f, 0.0f, 0.0f};
static bool  g_boundsCenterValid = false;
//! Eye spread the runtime last reported for this display, metres (the raw
//! channel's rawEyes[]). The camera rig's ipdFactor scales THAT, so measuring
//! it is what makes the rendered pair exactly the capture baseline instead of
//! whatever a nominal face happens to be. 0 until the first locate lands.
static float           g_camRigMeasuredIpdM = 0.0f;

// ── Anchoring the camera rig's REST view to the capture camera ───────────────
//
// XrCameraRigDXR measures the eye from the CANVAS centre ("the canvas-centre
// eye (0, 0, N) maps here"), and the rest eye (the panel's untracked centroid,
// or its nominal viewer) does not sit there: the nominal viewer is off the
// panel's axis, and the window need not be centred on the panel. The rig
// faithfully renders that: at rest, with nothing tracked, it puts the eye off
// the declared camera and shears the window to match. For a head-tracked scene
// that is exactly right; for a PHOTO it is not — the rest view has to BE the
// photograph.
//
// So the app cancels the rest eye's offset from the centre of the canvas AS IT
// SITS ON THE PANEL NOW, every frame, in both the pose and the frustum (#162).
// It used to sample the eye's display-space position and the frustum centre
// once, at launch: with the window off the panel centre the two disagree by
// tens of centimetres (the pose was corrected for the display-space eye, the
// frustum for the canvas offset) and the rest view slid sideways off the
// photo; a later move or fullscreen left the sample stale. Head motion is
// unaffected — it is a DELTA from that rest. The two gains (how far the rig
// moves the eye and shears the frustum per metre of offset) are properties of
// the rig, not the window, so they are measured on untracked frames and reused
// while the head is tracked. Math: 3dgs_common/gs_rest_anchor.h.
// Render-thread only.
static bool  g_camRigRestSampled = false;           //!< the two gains below were measured
static float g_camRigRestEyeXY[2] = {0.0f, 0.0f};   //!< display-space x,y of the untracked eye centroid
static bool  g_camRigRestEyeKnown = false;          //!< an untracked centroid was seen (else: nominal viewer)
static float g_camRigRestOffC[2]  = {0.0f, 0.0f};   //!< rest eye minus the CURRENT canvas centre, metres
static bool  g_camRigRestOffValid = false;          //!< the canvas rect is known, so the offset is
static float g_camRigRestPoseGain = 1.0f;           //!< rig eye displacement per metre of that offset
static float g_camRigRestTanGain  = 0.0f;           //!< rig frustum-centre tangent per metre of that offset

// Scene orbit (camera rig only), radians. A drag turns the SCENE about the
// pivot — never the camera, whose eyes are the tracker's. Zero at rest, and
// zero for the whole life of a display-rig session.
static float g_camOrbitYaw = 0.0f, g_camOrbitPitch = 0.0f;
static bool  g_camDragging = false;
static int   g_camDragLastX = 0, g_camDragLastY = 0;

// ── Display-rig interaction (the parity gap this leg had) ───────────────────
//
// The Windows leg drives the display rig from InputState.{yaw,pitch} and
// viewParams.{scaleFactor,ipdFactor}; the render path there computes
// `rigVH = virtualDisplayHeight / scaleFactor` (windows/main.cpp:2339), so a
// bigger scaleFactor is a bigger subject. input_handler.h is <windows.h>-only,
// so the STATE is mirrored here and fed from X11 events with the same
// semantics, signs and clamps rather than a Linux-only invention.
//
// The turntable used to be unconditional on this leg. Windows gates it on the
// 'M' toggle and stops it the moment the user touches the scene, which is the
// behaviour a drag needs — an auto-advancing yaw fights the drag otherwise.
static float g_dispOrbitYaw = 0.0f;     //!< display-rig yaw, radians (drag + turntable)
static float g_dispOrbitPitch = 0.0f;   //!< display-rig pitch, radians (drag only)
static bool  g_dispDragging = false;
static int   g_dispDragLastX = 0, g_dispDragLastY = 0;
static bool  g_animateEnabled = true;   //!< 'M': turntable on/off (on = the old behaviour)
static bool  g_animationActive = false; //!< derived: animateEnabled && idle > 10 s
//! Wall-clock of the last user input, seconds. The turntable's 10 s idle gate
//! reads it; MarkUserInput() resets it. Mirrors InputState::lastInputTimeSec.
static double g_lastInputTimeSec = 0.0;
static float g_scaleFactor = 1.0f;      //!< wheel zoom, [0.1, 10] (Windows: viewParams.scaleFactor)
static GsDepthMemory g_depthMemory;     //!< g_steadyIpd between runs
static float g_steadyIpd = 1.0f;        //!< '+/-' and shift+wheel 3D strength, [0.1, 1]
static float g_ipdFactor = 1.0f;        //!< live ipdFactor, driven by the ModeSwitch ramp

// ── 2D/3D mode switching (Ctrl+Shift+3/2/1, '0'-'8') ────────────────────────
// The shared, platform-neutral sequencer displayxr-common already ships and
// the Windows leg uses (XrSessionUpdateModeSwitch wraps it there). It owns the
// asymmetry: 3D->2D ramps the disparity to zero BEFORE switching, 2D->3D
// switches first and eases up after.
static dxr::ModeSwitch g_modeSwitch;
static int32_t g_absoluteModeRequested = -1;

// ── The window (INV-1.3, runtime #1588) ────────────────────────────────────
//
// X11 or native Wayland, the header bar, the drag, F11 — displayxr-common's
// displayxr::linux_window. The interlace phase is a function of the window's
// absolute position in physical panel pixels, so the drag is the helper's: on
// X11 it owns the move and routes every step through xrWeaveSnapWindowRectDXR
// (DxrWeaveSnap); on Wayland the compositor runs it constrained to the drag
// lattice. The header bar replaces the invisible top strip this leg used to
// have: LMB on the bar moves the window, LMB anywhere below it ORBITS the scene
// — the Windows split (title-bar drag moves, client drag orbits).
// DXR_X11_WM_DECORATIONS=1 restores a decorated, WM-dragged X11 window (and
// forfeits the snap). Destroyed LAST (the runtime's VkSurfaceKHR borrows its
// connection).
static DxrLinuxWindow g_window;
// Depth-aware cursor (XR_DXR_cursor_depth): the runtime draws it in front of the
// splats where they pop out of the glass; the app supplies the depth (the
// renderer's splat ray cast). displayxr::linux_window is X11 OR Wayland, so this
// leg feeds the pointer by hand (setPointerUV from Motion events) and hides the
// OS cursor with the window's own set_cursor() - the helper's manual path.
// Declared after g_window: destroyed BEFORE it.
static dxr::CursorDepth g_cursor;
static gsdemo::CursorDepthAdoption g_cursorAdopt;
static DxrWeaveSnap g_weaveSnap;

// Ctrl+T: opaque <-> transparent background — the Windows leg's
// g_transparentBg. The session is created transparent-capable (an ARGB window
// + transparentBackgroundEnabled, both fixed at creation, as Windows'
// xr_session.cpp sets it unconditionally); this flag only flips what the
// renderer writes: alpha 1 (opaque) or 1 - T, so the pixels no splat covers
// show the desktop. Starts OPAQUE (Windows parity) unless --transparent.
// g_transparentCapable drops to false when the window system has no ARGB
// visual or there is no app window (hosted-NULL), and Ctrl+T then refuses.
static bool g_transparentCapable = true;
static bool g_transparentBg = false;

// ── The Library + the viewer chrome (3dgs_common/browser/browser_hud.h) ─────
// One full-window XR_DXR window-space layer at the screen plane (disparity 0),
// submitted LAST in xrEndFrame: the Library page (Samples, Recent, the user's
// folders) when it shows, else the viewer chrome (top bar, dock / rail, More,
// the shortcuts sheet, the info panel, the setting chip). Only with an app
// window — hosted-NULL has no input to drive it. In transparent mode the chrome
// draws nothing: the window is the splats alone.
static gsbrowser::DesktopPlaces g_places;
// The Library's picture of a user scene, made the first time it opens (gs_thumbnail.h).
static GsThumbnailMaker g_thumb;
static std::string g_loadedFileName;      //!< the chrome's title: the scene's file name
static std::string g_loadedScenePath;     //!< the loaded scene's path (its opening turn)
static bool g_chromeCapture = false;      //!< a left press started on the chrome: it owns the drag
static bool g_infoVisible = false;        //!< Tab / More > Info: the info panel
static float g_chromeDpScale = 1.0f;      //!< the HUD's UI scale = the chrome's px per dp
static std::string g_toastText;           //!< a transient message, drawn in the chip's slot
static double g_toastUntilSec = 0.0;
// The window's share the chrome leaves to the scene, as the last display-rig fit
// used it (common/splat_safe_area.h), and the per-frame glide of its centre.
static gsdemo::SafeArea g_fitSafe;
static gsdemo::SafeAreaGlide g_safeGlide;

// The Windows leg's RenderPlaceholder: clear the whole atlas to the viewer's
// slate while no scene is loaded, and hand it back in COLOR_ATTACHMENT_OPTIMAL
// (the layout renderEye leaves and the click-through expects). Opaque in both
// modes, as on Windows, so an empty transparent window stays visible and
// clickable instead of vanishing.
static VkCommandPool g_placeholderPool = VK_NULL_HANDLE;

static void RenderPlaceholder(VkDevice device, VkQueue queue, uint32_t queueFamily,
                              VkImage image, VkFormat format) {
    if (g_placeholderPool == VK_NULL_HANDLE) {
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = queueFamily;
        if (vkCreateCommandPool(device, &pci, nullptr, &g_placeholderPool) != VK_SUCCESS) return;
    }
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = g_placeholderPool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(device, &ai, &cmd) != VK_SUCCESS) return;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = range;
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);

    // Authored display-referred (sRGB-encoded), like every colour picked by eye.
    static const float kPlaceholderRgb[3] = {0.1f, 0.1f, 0.12f};
    const bool srgbTarget = gsIsSrgbFormat(format);
    auto ch = [&](int i) {
        return srgbTarget ? dxr::DisplayReferredToSceneLinear(kPlaceholderRgb[i]) : kPlaceholderRgb[i];
    };
    VkClearColorValue color = {{ch(0), ch(1), ch(2), 1.0f}};
    vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);

    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &b);
    vkEndCommandBuffer(cmd);

    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);  // dxr-lint: allow-blocking-submit no-scene placeholder only
    vkQueueWaitIdle(queue);
    vkFreeCommandBuffers(device, g_placeholderPool, 1, &cmd);
}

static void SignalHandler(int sig) {
    (void)sig;
    g_running = false;
}

// ============================================================================
// Inline math — column-major float[16] matrices (mirrors the macOS leg)
// ============================================================================

static void mat4_identity(float* m) {
    memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void mat4_multiply(float* out, const float* a, const float* b) {
    float tmp[16];
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++) sum += a[k * 4 + row] * b[col * 4 + k];
            tmp[col * 4 + row] = sum;
        }
    }
    memcpy(out, tmp, sizeof(tmp));
}

static void mat4_translation(float* m, float tx, float ty, float tz) {
    mat4_identity(m);
    m[12] = tx; m[13] = ty; m[14] = tz;
}

static void mat4_from_xr_fov(float* m, XrFovf fov, float nearZ, float farZ) {
    float tanL = tanf(fov.angleLeft);
    float tanR = tanf(fov.angleRight);
    float tanU = tanf(fov.angleUp);
    float tanD = tanf(fov.angleDown);
    float w = tanR - tanL;
    float h = tanU - tanD;
    memset(m, 0, 16 * sizeof(float));
    m[0]  = 2.0f / w;
    m[5]  = 2.0f / h;
    m[8]  = (tanR + tanL) / w;
    m[9]  = (tanU + tanD) / h;
    m[10] = -(farZ + nearZ) / (farZ - nearZ);
    m[11] = -1.0f;
    m[14] = -(2.0f * farZ * nearZ) / (farZ - nearZ);
}

static void mat4_view_from_xr_pose(float* viewMat, XrPosef pose) {
    float qx = pose.orientation.x, qy = pose.orientation.y;
    float qz = pose.orientation.z, qw = pose.orientation.w;
    float rot[16];
    mat4_identity(rot);
    rot[0]  = 1 - 2*(qy*qy + qz*qz);
    rot[1]  = 2*(qx*qy + qz*qw);
    rot[2]  = 2*(qx*qz - qy*qw);
    rot[4]  = 2*(qx*qy - qz*qw);
    rot[5]  = 1 - 2*(qx*qx + qz*qz);
    rot[6]  = 2*(qy*qz + qx*qw);
    rot[8]  = 2*(qx*qz + qy*qw);
    rot[9]  = 2*(qy*qz - qx*qw);
    rot[10] = 1 - 2*(qx*qx + qy*qy);
    float invRot[16];
    mat4_identity(invRot);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            invRot[j*4+i] = rot[i*4+j];
    float invTrans[16];
    mat4_translation(invTrans, -pose.position.x, -pose.position.y, -pose.position.z);
    mat4_multiply(viewMat, invRot, invTrans);
}

static void quat_from_yaw_pitch(float yaw, float pitch, XrQuaternionf* out) {
    float cy = cosf(yaw / 2.0f), sy = sinf(yaw / 2.0f);
    float cp = cosf(pitch / 2.0f), sp = sinf(pitch / 2.0f);
    out->w = cy * cp;
    out->x = cy * sp;
    out->y = sy * cp;
    out->z = -sy * sp;
}

static void quat_rotate_vec3(XrQuaternionf q, float vx, float vy, float vz,
    float* ox, float* oy, float* oz) {
    float tx = 2.0f * (q.y * vz - q.z * vy);
    float ty = 2.0f * (q.z * vx - q.x * vz);
    float tz = 2.0f * (q.x * vy - q.y * vx);
    *ox = vx + q.w * tx + (q.y * tz - q.z * ty);
    *oy = vy + q.w * ty + (q.z * tx - q.x * tz);
    *oz = vz + q.w * tz + (q.x * ty - q.y * tx);
}

// Display-local eye Z for the ZDP-anchored clip (mirrors macOS RigLocalEyeZ).
static float RigLocalEyeZ(const XrPosef& rig, const XrVector3f& eyeWorld) {
    XrQuaternionf inv = {-rig.orientation.x, -rig.orientation.y,
                         -rig.orientation.z, rig.orientation.w};
    float ox, oy, oz;
    quat_rotate_vec3(inv,
                     eyeWorld.x - rig.position.x,
                     eyeWorld.y - rig.position.y,
                     eyeWorld.z - rig.position.z,
                     &ox, &oy, &oz);
    return oz;
}

// ============================================================================
// Executable-relative path (for the bundled scene)
// ============================================================================

static std::string ExecutableDir() {
    char buf[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) {
        buf[len] = '\0';
        char* slash = strrchr(buf, '/');
        if (slash) *slash = '\0';
        return std::string(buf);
    }
    return ".";
}

// ============================================================================
// Rig selection — run after every successful load
// ============================================================================

// Frame the freshly-loaded scene with whichever rig it asked for.
//
// This is the ONE place the choice is made, so every load path (startup, the
// zenity picker) agrees. Camera rig when the scene declared a capture camera
// (or --rig=camera supplied one), display rig otherwise — and a camera rig that
// cannot be resolved falls back to the display rig with a WARN rather than
// inventing intrinsics.
//
// The display rig's counterpart is ApplyAutoFitForLoadedScene (below the fit
// helpers): frame the bounds against the live content rect.
// ── Display-rig auto-fit (parity with the macOS / Windows legs) ─────────────
//
// This leg used to have NO auto-fit: a constant 1.5 m virtual display height
// with the rig at the origin, whatever the scene and whatever the window. The
// butterfly then overflowed the top of the content (both views clipped flat at
// the top edge, black margin below) — the header bar only made the content
// short enough to show it. Now the scene is framed exactly as the other legs
// frame it: the shared GsFitFrameEx (3dgs_common/gs_scene_fit.h) on the bounds
// measured at load, against the LIVE CONTENT rect (the bound surface, header
// bar excluded), with the same comfort-compensated 80% fill; and re-run when
// the content's aspect changes (a resize, the Wayland scale correction, F11),
// so the framing never goes stale. Only the BASE vHeight moves on a refit:
// the render path divides it by g_scaleFactor, so the user's zoom and orbit
// are untouched.
static constexpr float kFallbackVirtualDisplayHeightM = 1.5f;
// The bounds carry a 1.10x comfort margin on every axis, so the fill handed to
// the fit is 0.80 x 1.10 to net an 80% cap on the TRUE object (macOS / Windows
// kAutoFitFill, same derivation).
static constexpr float kAutoFitFill = 0.80f * 1.10f;
static constexpr float kBoundsComfort = 1.10f;
//! The fill this framing uses: the launcher's --margin when it sent one (the
//! page calibrated it per asset), else the 80% default — comfort-compensated
//! the same way in both cases (Windows AutoFitFill).
static float AutoFitFill() {
    if (g_launch.hasMargin && g_launch.margin > 0.0f && g_launch.margin <= 1.0f)
        return g_launch.margin * kBoundsComfort;
    return kAutoFitFill;
}
static float g_fitCenter[3] = {0.0f, 0.0f, 0.0f};
static float g_fitVHeight = kFallbackVirtualDisplayHeightM;
static float g_fitAspect = 0.0f;  //!< content aspect the current fit was derived for
static bool  g_fitValid = false;

static GsFitComfort ActiveFitComfort() {
    GsFitComfort c;
    if (g_rigFlags.hasFitDisparity) c.maxDisparityVH = g_rigFlags.fitDisparityVH;
    return c;
}

//! The display-rig fit for a viewport, in the selected --fit mode. `flood` (and
//! `legacy`, which on this leg frames the same bounds — the Linux renderers
//! cache one set) keep the flat x/y rule; `depth` lets the disparity budget
//! bound it. Same shape as the macOS / Windows RunFit.
static GsFitFrameResult RunFit(float viewportW, float viewportH, float yaw, float pitch) {
    GsFitFrameResult r = GsFitFrameEx(g_gsRenderer.fitBounds(), viewportW, viewportH, AutoFitFill(),
                                      yaw, pitch, ActiveFitComfort());
    if (g_rigFlags.fitMode != GsFitMode::Depth && r.valid) {
        r.vHeight = r.vHeightFlat;
        r.boundBy = (r.screenH > 0.0f && viewportH > 0.0f &&
                     (r.screenW * viewportH / viewportW) > r.screenH) ? "width" : "height";
    }
    return r;
}

//! The framed pose Space returns to: the rest pose, or the launch --pose.
static float g_fitYaw = 0.0f, g_fitPitch = 0.0f, g_fitZoom = 1.0f;

//! How far the orbit may tilt, for a leg limit of `limit` radians: a scene that stands on a
//! ground is not seen from below on the display rig (gs_roam.h GsSceneHasGround). The
//! camera rig, a walk's look included, keeps the limit both ways.
static bool g_orbitGround = false;  //!< the framed display-rig scene stands on a ground
static gsorbit::PitchRange OrbitPitch(float limit) {
    if (g_cameraRigActive) return gsorbit::OrbitPitchRange(limit, false, 0.0f);
    return gsorbit::OrbitPitchRange(limit, g_orbitGround, g_fitPitch);
}

//! Fold a --pose launch hint into the framed pose and land the live display
//! rig on it. No-op when no --pose was supplied (the orbit is left alone, as
//! before). SIGN CONVENTION — identical to the Windows leg's
//! ApplyLaunchPoseToFit, where the derivation is recorded: the page turns the
//! SUBJECT under a fixed camera, this demo orbits the rig about a fixed
//! subject, so rig yaw = -page yaw and rig pitch = -page pitch. Zoom is a
//! multiplier on the fit in both (here g_scaleFactor, which the render path
//! divides the base vHeight by).
static void ApplyLaunchPoseToFit() {
    if (!g_posePinned) return;
    constexpr float kDeg2Rad = 0.01745329252f;
    g_fitYaw = -g_launch.poseYawDeg * kDeg2Rad;
    g_fitPitch = -g_launch.posePitchDeg * kDeg2Rad;
    // The display rig's own pitch clamp (the drag's +/-1.4 rad).
    if (g_fitPitch > 1.4f) g_fitPitch = 1.4f;
    if (g_fitPitch < -1.4f) g_fitPitch = -1.4f;
    g_fitZoom = (g_launch.poseZoom > 0.01f) ? g_launch.poseZoom : 1.0f;
    g_dispOrbitYaw = g_fitYaw;
    g_dispOrbitPitch = g_fitPitch;
    g_scaleFactor = g_fitZoom;
    // The turntable must not spin off the opening pose while nobody has
    // touched anything. Re-armed on every framing, cleared by the first input.
    g_openingPoseHeld = true;
    LOG_INFO("Launch --pose applied: page yaw=%.1fdeg pitch=%.1fdeg zoom=%.3f -> "
             "rig yaw=%.1fdeg pitch=%.1fdeg scaleFactor=%.3f (mirrored: the page turns "
             "the subject, the rig orbits it)",
             g_launch.poseYawDeg, g_launch.posePitchDeg, g_launch.poseZoom,
             g_fitYaw * 57.2957795f, g_fitPitch * 57.2957795f, g_fitZoom);
}

//! The part of the content rect the viewer chrome leaves to the scene
//! (common/splat_safe_area.h): under the top bar, above the dock (portrait) /
//! left of the rail (landscape). The chrome as LAID OUT, so it does not move
//! when the chrome auto-hides in 3D. No chrome (transparent mode, the Library
//! off, hosted-NULL) or an undock launch (--rect: the page tile framed against
//! its whole rect, and the copy has to match it): the whole window.
static void UpdateFitSafeArea() {
    float frac[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    const bool shown = gsbrowser::available() && !g_transparentBg && !g_launch.hasRect;
    gsbrowser::chrome_content_area((float)g_windowW, (float)g_windowH, g_chromeDpScale, nullptr, false, shown, frac);
    g_fitSafe = gsdemo::SafeAreaFrom(frac);
}

//! Frame the loaded scene against the content rect (g_windowW x g_windowH —
//! the bound surface's pixels, header bar excluded) minus the chrome: the fit
//! runs on the safe rect, its vHeight is scaled back to the window's, and the
//! render loop centres the scene in the safe rect (display rig only).
static void ApplyAutoFitForLoadedScene() {
    const GsFitBounds& bounds = g_gsRenderer.fitBounds();
    g_viewPlaced = false;
    UpdateFitSafeArea();
    float vpW = (float)g_windowW, vpH = (float)g_windowH;
    gsdemo::SafeViewport(g_fitSafe, vpW, vpH);
    if (!bounds.valid || !(vpW > 0.0f) || !(vpH > 0.0f)) {
        g_fitValid = false;
        g_fitVHeight = kFallbackVirtualDisplayHeightM;
        LOG_WARN("Fit: no bounds to frame — falling back to vHeight %.3f", kFallbackVirtualDisplayHeightM);
        return;
    }
    g_fitCenter[0] = bounds.center[0];
    g_fitCenter[1] = bounds.center[1];
    g_fitCenter[2] = bounds.center[2];
    for (int k = 0; k < 3; k++) g_boundsCenter[k] = bounds.center[k];
    g_boundsCenterValid = true;
    // Fit at the opening pose: yaw 0, or a bundled sample's turn (sample_splats.h).
    const float openYaw = gsbrowser::SampleOpenYawRad(g_loadedScenePath.c_str());
    const GsFitFrameResult fr = RunFit(vpW, vpH, openYaw, 0.0f);
    float vh = fr.valid ? fr.vHeight * gsdemo::SafeVHeightScale(g_fitSafe) : 0.0f;  // safe vH -> window vH
    if (!(vh > 1e-3f)) vh = kFallbackVirtualDisplayHeightM;
    // --vh wins over the guess: the launcher knows the metres the asset was
    // authored at; auto-fit only infers them from the bounding box.
    if (g_launch.hasVh && g_launch.vh > 1e-3f) {
        LOG_INFO("Auto-fit vHeight %.3f overridden by --vh=%.3f", vh, g_launch.vh);
        vh = g_launch.vh;
    }
    g_fitVHeight = vh;
    g_fitAspect = vpW / vpH;
    g_fitValid = true;
    // The opening pose, which Space returns to; a launch --pose still wins.
    g_fitYaw = openYaw;
    g_fitPitch = 0.0f;
    g_dispOrbitYaw = g_fitYaw;
    g_dispOrbitPitch = g_fitPitch;
    ApplyLaunchPoseToFit();
    LOG_INFO("Fit: center=(%.3f, %.3f, %.3f) screen=(%.3f, %.3f) safe=%.0fx%.0f px of %ux%u aspect=%.3f "
             "bound=%s vHeight=%.3f (flat %.3f, depth asks %.3f) safe=x%.3f..%.3f y%.3f..%.3f",
             bounds.center[0], bounds.center[1], bounds.center[2], fr.screenW, fr.screenH, vpW, vpH,
             g_windowW, g_windowH, g_fitAspect, fr.boundBy, vh, fr.vHeightFlat, fr.vHeightDepth,
             g_fitSafe.x0, g_fitSafe.x1, g_fitSafe.y0, g_fitSafe.y1);
}

//! Re-derive the base vHeight when the SAFE rect's aspect changes (resize, the
//! Wayland scale correction, F11, the chrome appearing / leaving with Ctrl+T).
//! Zoom and orbit are preserved. A pinned --vh is an absolute statement in
//! metres, so it does not follow the viewport. Cheap: layout math, run every
//! frame, and only an aspect change refits.
static void RefitForContent() {
    if (!g_fitValid || g_cameraRigActive || g_windowW == 0 || g_windowH == 0) return;
    if (g_launch.hasVh || g_viewPlaced) return;
    UpdateFitSafeArea();
    float vpW = (float)g_windowW, vpH = (float)g_windowH;
    gsdemo::SafeViewport(g_fitSafe, vpW, vpH);
    if (!(vpW > 0.0f) || !(vpH > 0.0f)) return;
    const float aspect = vpW / vpH;
    if (g_fitAspect > 0.0f && std::fabs(aspect - g_fitAspect) < 1e-3f * g_fitAspect) return;
    const GsFitFrameResult fr = RunFit(vpW, vpH, g_dispOrbitYaw, g_dispOrbitPitch);
    const float vh = fr.valid ? fr.vHeight * gsdemo::SafeVHeightScale(g_fitSafe) : 0.0f;
    if (!(vh > 1e-3f)) return;
    LOG_INFO("Fit refit: content %ux%u safe aspect %.3f -> %.3f, bound=%s, base vHeight %.3f -> %.3f (zoom kept)",
             g_windowW, g_windowH, g_fitAspect, aspect, fr.boundBy, g_fitVHeight, vh);
    g_fitAspect = aspect;
    g_fitVHeight = vh;
}

// World-space scene AABB for the depth-budget content-bounds ROI
// (XrContentBoundsDXR) — windows/main.cpp's CacheSceneAabbForContentRoi_locked.
// getSceneBBox() scans every splat, so it is cached once per load.
static float g_contentAabbMin[3] = {0.0f, 0.0f, 0.0f};
static float g_contentAabbMax[3] = {0.0f, 0.0f, 0.0f};
static bool  g_contentAabbValid = false;

// `cam` frames the view: the file's `camera` for the opening (default) view, or a
// viewpoint's block (gs_viewpoints.h).
static void ApplyRigForCamera(const GsSceneCamera& cam, bool isDefaultView) {
    g_roamActive = false;  // any framing ends a walk
    g_contentAabbValid = g_gsRenderer.getSceneBBox(g_contentAabbMin, g_contentAabbMax);
    // The last step of the waterfall: when nothing has declared a rig, ask the
    // cloud whether it looks like a photograph. A `.spz` or `.ply` conversion
    // of a lift carries no metadata at all, and framing one as an object gives
    // it a crop at the wrong field of view.
    const GsPhotoLiftSignature sig =
        GsDetectPhotoLift(g_gsRenderer.sceneMeasurements(), g_gsRenderer.fitBounds());
    LOG_INFO("Photo-lift signature: front=%.4f%% (need %.1f%%) focal=%.1fmm-eq [%s] "
             "origin-outside=%.3f (need %.3f) -> %s%s%s",
             sig.forwardFraction * 100.0f, kGsPhotoLiftMinForwardFrac * 100.0f,
             sig.focal35mm, sig.focalGatePassed ? "lens" : "not a lens",
             sig.originOutsideRatio, kGsPhotoLiftMinOriginOutside,
             sig.isPhotoLift ? "PHOTO LIFT" : "object scan",
             sig.failedTerm ? " (" : "",
             sig.failedTerm ? (std::string(sig.failedTerm) + ")").c_str() : "");
    g_lastPhotoSig = sig;
    g_photoScene = GsIsPhotoScene(g_gsRenderer.sceneCamera(), sig);

    if (GsSelectRigKind(cam, g_rigFlags, nullptr, &sig) == GsRigKind::Camera) {
        // Coarse fallback pivot for a --rig=camera override on a scene that
        // carries no camera: the forward depth of the main object's centre.
        float boundsDepth = 0.0f;
        // Only the main object's forward depth is wanted here, as a coarse
        // focus fallback; the fit bounds were measured at load by the shared
        // module (gs_scene_fit.h).
        {
            const GsFitBounds& fb = g_gsRenderer.fitBounds();
            if (fb.valid && -fb.center[2] > 0.0f) boundsDepth = -fb.center[2];
        }

        // The v2 waterfall takes everything the cloud says in one struct,
        // measured at load: the vertices are long gone by now.
        GsRigResolveInput rigIn;
        rigIn.measurements = &g_gsRenderer.sceneMeasurements();
        rigIn.boundsForwardDepthM = boundsDepth;
        std::string why;
        if (GsResolveCameraRig(cam, g_rigFlags, rigIn, g_camRig, &why)) {
            g_cameraRigActive = true;
            g_camOrbitYaw = 0.0f;       // the orbit is the SCENE's, and rest is 0
            g_camOrbitPitch = 0.0f;
            // Re-anchor: the gains are a property of (panel, rig), and a new
            // camera rig must re-measure them rather than inherit the last
            // scene's. (The rest eye is the panel's, and is kept.)
            g_camRigRestSampled = false;
            g_camRigRestOffValid = false;
            g_camRigRestPoseGain = 1.0f;
            g_camRigRestTanGain = 0.0f;
            float du = 0.0f, dv = 0.0f;
            g_camRig.PrincipalShiftTan(du, dv);
            LOG_INFO("Camera rig: fx=%.3f fy=%.3f cx=%.1f cy=%.1f %dx%d baseline=%.4fm "
                     "pivot=%.3fm (%s) vFOV=%.1fdeg principal-shift=(%.5f, %.5f)",
                     g_camRig.fx, g_camRig.fy, g_camRig.cx, g_camRig.cy,
                     g_camRig.width, g_camRig.height, g_camRig.baselineM,
                     g_camRig.pivotM, g_camRig.focusSource.c_str(),
                     g_camRig.VerticalFovRad((float)g_camRig.width / (float)g_camRig.height) *
                         57.2957795f, du, dv);
            return;
        }
        LOG_WARN("Camera rig requested but %s — framing with the display rig instead",
                 why.c_str());
    }
    g_cameraRigActive = false;
    g_displayFileIpd = GsDisplayRigFileIpd(cam);
    g_displayFileParallax = GsDisplayRigFileParallax(cam);
    ApplyAutoFitForLoadedScene();

    // A view that names its viewpoint (a viewpoint entry, or a `camera` with rig
    // "display" and a rest pose) lands exactly on it: the shared rule
    // (gs_viewpoints.h GsDisplayRigPlacement), the same on every leg.
    GsDisplayViewPose dv;
    if (GsDisplayRigPlacement(cam, isDefaultView, g_displayHeightM, g_nominalViewerZ, dv,
                              g_boundsCenterValid ? g_boundsCenter : nullptr)) {
        for (int i = 0; i < 3; i++) g_fitCenter[i] = dv.center[i];
        g_fitValid = true;
        g_fitYaw = g_dispOrbitYaw = dv.yaw;
        g_fitPitch = g_dispOrbitPitch = dv.pitch;
        g_fitZoom = g_scaleFactor = 1.0f;
        if (dv.vHeight > 1e-4f) {
            g_fitVHeight = dv.vHeight;
            g_viewPlaced = true;
        }
        g_openingPoseHeld = true;  // no turntable off a stored view until touched
        LOG_INFO("Display rig: placed on the %s: centre (%.3f, %.3f, %.3f) yaw %.1fdeg "
                 "pitch %.1fdeg vHeight %.3f", isDefaultView ? "opening viewpoint" : "viewpoint",
                 dv.center[0], dv.center[1], dv.center[2], dv.yaw * 57.2957795f,
                 dv.pitch * 57.2957795f, g_fitVHeight);
    }
    // Calm it when its visible background lies far behind the display (gs_comfort.h).
    const GsComfortResult calm = GsCalmDisplayRig(
        g_gsRenderer.sceneMeasurements().depthSamples, g_fitCenter, g_fitYaw, g_fitPitch,
        g_fitVHeight, g_displayHeightM, g_nominalViewerZ, g_displayFileIpd, g_displayFileParallax);
    LOG_INFO("Display rig: visible background %.3f behind the display (%.2f deg at full depth), "
             "ipd %.2f parallax %.2f", calm.backgroundM, calm.separationDeg, g_displayFileIpd, g_displayFileParallax);
    g_orbitGround = GsSceneHasGround(g_gsRenderer.sceneCamera(), g_gsRenderer.sceneMeasurements());
    const gsorbit::PitchRange range = OrbitPitch(1.4f);
    LOG_INFO("Orbit: %s, pitch %.0f..%.0f deg", g_orbitGround ? "stands on a ground" : "no ground",
             range.min * 57.2957795f, range.max * 57.2957795f);
}

// The chrome's Object | Scene switch: a scene the waterfall framed with the
// CAMERA rig on its own (a photo-lifted scene, or one that declared its capture
// camera) can be switched to the DISPLAY rig and back. Never offered for an
// object scan: forcing a camera rig onto one would invent intrinsics for it.
// The command line's --rig still decides the first framing of every load.
static GsRigFlags g_cliRigFlags;          //!< as parsed; restored on every new load
static bool g_sceneRigAvailable = false;  //!< the loaded scene can take either rig

// Roaming (gs_roam.h): the Scene choice of a scene no camera stands in. It drives
// g_camRig, one pose per frame, so everything the camera rig does applies; g_dispOrbitYaw and
// g_dispOrbitPitch are
// where the user LOOKS, not an orbit of the scene.
static GsRoamer g_roamer;
static std::shared_ptr<const GsWalkScene> g_roamScene;
static float g_roamGrow = 1.0f;      //!< wheel, consumed by the next frame
static float g_roamEyeScale = 1.0f;
static bool g_roamReset = false;     //!< Space, consumed by the next frame
//! The held walking keys. Tracked in both rigs, so a key held across the switch works.
static struct { bool w = false, a = false, s = false, d = false, e = false, q = false, shift = false; } g_walkKeys;

static bool SceneRigAvailable() {
    // Not for a photo that names its camera: it has one right framing (GsHasCaptureCamera).
    return (g_cameraRigActive && !g_roamActive && !GsHasCaptureCamera(g_gsRenderer.sceneCamera())) ||
           g_gsRenderer.sceneMeasurements().walk != nullptr;
}

static void RoamPlace() {
    const GsRoamRig r = g_roamer.Rig(g_displayHeightM > 0.0f ? g_displayHeightM : 0.2f,
                                     g_nominalViewerZ > 0.0f ? g_nominalViewerZ : 0.5f);
    GsRoamToCameraRig(r, g_camRig);
    g_roamEyeScale = r.eyeScale;
}

static void RoamStart() {
    g_roamer.Enter(g_roamScene->grid, g_roamScene->spot);
    g_roamGrow = 1.0f;
    g_dispOrbitYaw = g_roamScene->spot.yaw;
    g_dispOrbitPitch = 0.0f;
}

static void RoamEnter() {
    g_roamScene = g_gsRenderer.sceneMeasurements().walk;
    if (!g_roamScene) return;
    g_views.trans.Cancel();
    RoamStart();
    g_camRig = GsCameraRig();
    g_camRig.focusSource = "roaming";
    RoamPlace();
    g_camRigRestSampled = false;
    g_camRigRestOffValid = false;
    g_camOrbitYaw = g_camOrbitPitch = 0.0f;
    g_roamReset = false;
    g_animationActive = false;
    g_roamActive = true;
    g_cameraRigActive = true;
    const float* e = g_roamer.Eye();
    LOG_INFO("Roaming: eye (%.3f, %.3f, %.3f), eye height %.3f, enclosure %.2f, plane at %.3f, eye scale %.3f",
             e[0], e[1], e[2], g_roamScene->grid.EyeHeight(), g_roamScene->spot.enclosure,
             g_roamer.Convergence(), g_roamEyeScale);
}

// One frame: the look, the keys and the wheel move the rig.
static void RoamStep(bool reset, float dt) {
    if (!g_roamScene) return;
    if (reset) RoamStart();
    g_roamer.Grow(g_roamGrow);
    g_roamGrow = 1.0f;
    GsRoamInput m;
    m.forward = (g_walkKeys.w ? 1.0f : 0.0f) - (g_walkKeys.s ? 1.0f : 0.0f);
    m.right = (g_walkKeys.d ? 1.0f : 0.0f) - (g_walkKeys.a ? 1.0f : 0.0f);
    m.up = (g_walkKeys.e ? 1.0f : 0.0f) - (g_walkKeys.q ? 1.0f : 0.0f);
    m.fast = g_walkKeys.shift;
    m.yaw = g_dispOrbitYaw;
    m.pitch = g_dispOrbitPitch;
    g_roamer.Step(g_roamScene->grid, m, dt);
    RoamPlace();
}

static dxr_rig_display_info ViewRigInfo() {
    dxr_rig_display_info info = {};
    info.physical_height_m = g_displayHeightM > 0.0f ? g_displayHeightM : 0.2f;
    info.aspect = (g_windowH > 0) ? (float)g_windowW / (float)g_windowH : 1.0f;
    info.nominal_distance_m = g_nominalViewerZ > 0.0f ? g_nominalViewerZ : 0.5f;
    return info;
}

// Frame view `i` now, with no move (the transition, if any, is already running).
static void ApplyView(int i) {
    const GsSceneCamera& scene = g_gsRenderer.sceneCamera();
    g_rigFlags = g_views.Flags(scene, i, g_cliRigFlags);
    ApplyRigForCamera(g_views.Camera(scene, i), GsViewpoints::IsDefault(scene, i));
    g_sceneRigAvailable = SceneRigAvailable();
    g_views.nav.SetCurrent(i);
}

// Step to view `target` with the move the two views call for (gs_viewpoints.h).
static void GoToView(int target, const char* why) {
    float curQ[4];
    if (g_cameraRigActive) for (int k = 0; k < 4; k++) curQ[k] = g_camRig.restRotation[k];
    else GsQuatFromYawPitch(g_dispOrbitYaw, g_dispOrbitPitch, curQ);
    if (g_views.Begin(target, g_gsRenderer.sceneCamera(), g_cliRigFlags, g_cameraRigActive, curQ,
                      ViewRigInfo(), g_camOrbitYaw, g_camOrbitPitch, why))
        ApplyView(target);
}

// The authoring aid (P): the current pose as a ready-to-paste `views` entry.
static void PrintViewEntry() {
    const std::string id = "view-" + std::to_string(g_views.nav.Count() + 1);
    std::string json;
    if (g_cameraRigActive && g_camRig.valid) {
        json = GsCameraRigViewEntry(g_camRig, g_camOrbitYaw, g_camOrbitPitch, id);
    } else {
        const float vh = (g_fitValid ? g_fitVHeight : kFallbackVirtualDisplayHeightM) /
                         (g_scaleFactor > 0.0f ? g_scaleFactor : 1.0f);
        json = GsDisplayRigViewEntry(g_fitCenter, g_dispOrbitYaw, g_dispOrbitPitch, vh,
                                     g_displayHeightM, g_nominalViewerZ, id);
    }
    printf("--- views entry (paste into extras.displayxr.views) ---\n%s\n---\n", json.c_str());
    fflush(stdout);
}

static void ApplyRigForLoadedScene() {
    g_rigFlags = g_cliRigFlags;
    ApplyRigForCamera(g_gsRenderer.sceneCamera(), true);
    g_sceneRigAvailable = SceneRigAvailable();
    GsRigResolveInput in;
    in.measurements = &g_gsRenderer.sceneMeasurements();
    g_views.OnLoad(g_gsRenderer.sceneCamera(), g_cliRigFlags, g_lastPhotoSig, g_cameraRigActive,
                   g_camRig, g_fitVHeight, g_displayHeightM, g_nominalViewerZ, in);
    if (g_cliRigFlags.roam) RoamEnter();
    // A user scene opened for the first time: the Library's picture of it, once it settles
    // (gs_thumbnail.h). A bundled sample has its own; any other load replaces a pending one.
    {
        const std::string& p = g_gsRenderer.scenePath();
        g_thumb.arm(p.empty() || g_places.IsSample(p) ? std::string() : g_places.ThumbnailCachePath(p));
    }
}

static void SwitchRig(bool sceneRig) {
    if (!g_sceneRigAvailable || sceneRig == g_cameraRigActive) return;
    if (sceneRig && g_gsRenderer.sceneMeasurements().walk) {
        RoamEnter();
        return;
    }
    g_rigFlags.hasRig = true;
    g_rigFlags.rig = sceneRig ? GsRigKind::Camera : GsRigKind::Display;
    // The current viewpoint's block, re-framed with the other rig.
    g_views.trans.Cancel();
    const int cv = g_views.nav.Current();
    const GsSceneCamera& scene = g_gsRenderer.sceneCamera();
    ApplyRigForCamera(g_views.Camera(scene, cv), GsViewpoints::IsDefault(scene, cv));
    LOG_INFO("Rig switched to %s from the chrome", g_cameraRigActive ? "camera (Scene)" : "display (Object)");
}

// ============================================================================
// OpenXR session (hosted-NULL — no window binding on Linux build-green)
// ============================================================================

struct AppXrSession {
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;
    XrViewConfigurationType viewConfigType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    bool sessionRunning = false;
    bool exitRequested = false;
    XrSessionState sessionState = XR_SESSION_STATE_UNKNOWN;
    char systemName[256] = {};

    struct { XrSwapchain swapchain; uint32_t width, height, imageCount; int64_t format; } swapchain = {};

    bool hasDisplayInfoExt = false;
    bool hasViewRigExt = false;
    uint32_t cursorDepthSpecVersion = 0; //!< XR_DXR_cursor_depth, 0 = not enabled
    bool hasDepthBudgetExt = false;      //!< XR_DXR_depth_budget (the transparent-mode rear clip)
    uint32_t depthBudgetExtVersion = 0;  //!< the RUNTIME's version: v3+ takes the content mask
    bool hasXlibBindingExt = false;
    bool hasWaylandBindingExt = false;
    //! Window platform resolved before xrCreateInstance; Auto = hosted-NULL.
    DxrWindowBackend windowBackend = DxrWindowBackend::Auto;
    bool hasWeaveExt = false;   //!< XR_DXR_weave — drag-time phase snap only
    float displayWidthM = 0, displayHeightM = 0;
    float nominalViewerX = 0.0f, nominalViewerY = 0.0f;  // the camera rig's rest eye until one is seen
    float nominalViewerZ = 0.5f;
    uint32_t displayPixelWidth = 0, displayPixelHeight = 0;
    int32_t displayScreenLeft = 0;     // 3D-panel top-left in virtual-desktop px (INV-1.3)
    // XR_DXR_display_info v18: the panel monitor's full desktop rect and whether
    // the runtime really located the panel (the --rect clamp's gate).
    XrRect2Di displayDesktopRect = {};
    bool displayPanelConfirmed = false;
    int32_t displayScreenTop = 0;

    // App-owned window (g_window). False = hosted-NULL fallback. xWinW/H is
    // the CONTENT size (the bound window/surface, header bar excluded).
    bool hasAppWindow = false;
    unsigned int xWinW = 0, xWinH = 0;

    PFN_xrRequestDisplayRenderingModeDXR pfnRequestDisplayRenderingModeEXT = nullptr;
    PFN_xrEnumerateDisplayRenderingModesDXR pfnEnumerateDisplayRenderingModesEXT = nullptr;

    uint32_t renderingModeCount = 0;
    uint32_t renderingModeViewCounts[8] = {};
    float renderingModeScaleX[8] = {};
    float renderingModeScaleY[8] = {};
    bool renderingModeDisplay3D[8] = {};
    bool renderingModeIsRequestable[8] = {};    // false = a workspace controller owns the mode
    uint32_t renderingModeTileColumns[8] = {};
    uint32_t renderingModeTileRows[8] = {};
    // Index of the 3D mode the runtime reports ACTIVE at session create, or -1.
    // Only a 3D mode is a candidate: the display commonly reports its 2D mode
    // active at startup (it stays 2D until something asks for 3D), and adopting
    // that would open this 3D demo in mono.
    int32_t activeRenderingMode = -1;
    uint32_t currentRenderingMode = 1;   // default: first 3D mode

    // Views reported by xrEnumerateViewConfigurationViews under viewConfigType.
    // runtime#1486: the DEVICE MAX across rendering modes when the session opts
    // into PRIMARY_MULTIVIEW_DXR; exactly 2 under the PRIMARY_STEREO fallback.
    uint32_t maxViewCount = 2;
};

static bool InitializeOpenXR(AppXrSession& xr, DxrWindowBackend requestedBackend) {
    uint32_t extCount = 0;
    xrEnumerateInstanceExtensionProperties(nullptr, 0, &extCount, nullptr);
    std::vector<XrExtensionProperties> exts(extCount, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, extCount, &extCount, exts.data());

    bool hasVulkan = false;
    bool hasWorkspaceInput = false;
    for (const auto& ext : exts) {
        if (strcmp(ext.extensionName, XR_KHR_VULKAN_ENABLE_EXTENSION_NAME) == 0) hasVulkan = true;
        if (strcmp(ext.extensionName, XR_DXR_DISPLAY_INFO_EXTENSION_NAME) == 0) xr.hasDisplayInfoExt = true;
        if (strcmp(ext.extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0) xr.hasViewRigExt = true;
        if (strcmp(ext.extensionName, XR_DXR_CURSOR_DEPTH_EXTENSION_NAME) == 0 &&
            gsdemo::CursorDepthWanted())
            xr.cursorDepthSpecVersion = ext.extensionVersion;
        if (strcmp(ext.extensionName, XR_DXR_XLIB_WINDOW_BINDING_EXTENSION_NAME) == 0) xr.hasXlibBindingExt = true;
        if (strcmp(ext.extensionName, XR_DXR_WAYLAND_SURFACE_BINDING_EXTENSION_NAME) == 0) xr.hasWaylandBindingExt = true;
        if (strcmp(ext.extensionName, XR_DXR_WEAVE_EXTENSION_NAME) == 0) xr.hasWeaveExt = true;
        if (strcmp(ext.extensionName, XR_DXR_WORKSPACE_CLIENT_INPUT_EXTENSION_NAME) == 0) hasWorkspaceInput = true;
        if (strcmp(ext.extensionName, XR_DXR_DEPTH_BUDGET_EXTENSION_NAME) == 0) {
            xr.hasDepthBudgetExt = true;
            xr.depthBudgetExtVersion = ext.extensionVersion;
        }
    }
    if (!hasVulkan) { LOG_ERROR("XR_KHR_vulkan_enable not available"); return false; }

    std::vector<const char*> enabled;
    enabled.push_back(XR_KHR_VULKAN_ENABLE_EXTENSION_NAME);
    if (xr.hasDisplayInfoExt) enabled.push_back(XR_DXR_DISPLAY_INFO_EXTENSION_NAME);
    if (xr.hasViewRigExt) enabled.push_back(XR_DXR_VIEW_RIG_EXTENSION_NAME);
    if (xr.cursorDepthSpecVersion > 0) enabled.push_back(XR_DXR_CURSOR_DEPTH_EXTENSION_NAME);
    LOG_INFO("XR_DXR_cursor_depth: %s (spec v%u)", xr.cursorDepthSpecVersion ? "ENABLED" : "off",
             xr.cursorDepthSpecVersion);
    if (xr.hasDepthBudgetExt) enabled.push_back(XR_DXR_DEPTH_BUDGET_EXTENSION_NAME);
    LOG_INFO("XR_DXR_depth_budget: %s (v%u)", xr.hasDepthBudgetExt ? "AVAILABLE" : "NOT FOUND",
             xr.depthBudgetExtVersion);
    // Window platform, resolved BEFORE xrCreateInstance so only the binding the
    // session will chain is enabled. A capability probe (connection attempt +
    // what the compositor advertises), never session env vars; an explicit
    // --platform wins. Nothing usable -> hosted-NULL.
    {
        std::string why;
        xr.windowBackend = DxrLinuxWindow::select(requestedBackend, xr.hasXlibBindingExt,
                                                  xr.hasWaylandBindingExt, &why);
        if (xr.windowBackend == DxrWindowBackend::Auto) {
            LOG_WARN("No usable window platform (%s) — hosted-NULL windowing", why.c_str());
        } else {
            LOG_INFO("Window platform: %s (requested %s) — %s", DxrLinuxWindow::backend_name(xr.windowBackend),
                     DxrLinuxWindow::backend_name(requestedBackend), why.c_str());
        }
    }
    if (xr.windowBackend == DxrWindowBackend::X11) enabled.push_back(XR_DXR_XLIB_WINDOW_BINDING_EXTENSION_NAME);
    if (xr.windowBackend == DxrWindowBackend::Wayland)
        enabled.push_back(XR_DXR_WAYLAND_SURFACE_BINDING_EXTENSION_NAME);
    // XR_DXR_weave: this leg wants ONE entry point out of it —
    // xrWeaveSnapWindowRectDXR, the GPU-free query that says where a dragged
    // window may land on the lens lattice. Detect-then-push; never required.
    if (xr.hasWeaveExt) {
        enabled.push_back(XR_DXR_WEAVE_EXTENSION_NAME);
        LOG_INFO("XR_DXR_weave: AVAILABLE (enabled for the drag-time phase snap)");
    } else {
        LOG_INFO("XR_DXR_weave: NOT FOUND — window drags will not be phase-snapped");
    }
    // XR_DXR_workspace_client_input: inside the DisplayXR workspace the window
    // is hidden and the service owns the pointer and keyboard; this lets the
    // window helper drain the app's routed share and deliver it as ordinary
    // window events (displayxr-common's DxrLinuxWindow, armed by
    // attach_session). A no-op outside a workspace, so enable it whenever the
    // runtime advertises it.
    if (hasWorkspaceInput) enabled.push_back(XR_DXR_WORKSPACE_CLIENT_INPUT_EXTENSION_NAME);
    LOG_INFO("XR_DXR_workspace_client_input: %s", hasWorkspaceInput ? "ENABLED" : "NOT FOUND");

    XrInstanceCreateInfo ci = {XR_TYPE_INSTANCE_CREATE_INFO};
    strncpy(ci.applicationInfo.applicationName, "DXR Splat Viewer",
            sizeof(ci.applicationInfo.applicationName) - 1);
    ci.applicationInfo.applicationVersion = 1;
    strncpy(ci.applicationInfo.engineName, "None", sizeof(ci.applicationInfo.engineName) - 1);
    ci.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
    ci.enabledExtensionCount = (uint32_t)enabled.size();
    ci.enabledExtensionNames = enabled.data();
    XR_CHECK(xrCreateInstance(&ci, &xr.instance));

    XrSystemGetInfo si = {XR_TYPE_SYSTEM_GET_INFO};
    si.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_CHECK(xrGetSystem(xr.instance, &si, &xr.systemId));

    // runtime#1486 / #1500 — PRIMARY_MULTIVIEW_DXR opt-in. Must run before the
    // first xrEnumerateViewConfigurationViews (CreateSwapchains below), and the
    // SAME xr.viewConfigType then feeds xrBeginSession's
    // primaryViewConfigurationType and every XrViewLocateInfo. This leg's view
    // count comes from the active DXR rendering mode, so under the conformant
    // PRIMARY_STEREO (exactly 2) it could not reach a 4-view Quad mode at all.
    // Degrades to PRIMARY_STEREO on any runtime that does not advertise the new
    // type, so it is safe to call unconditionally.
    xr.viewConfigType = DxrSelectViewConfigType(xr.instance, xr.systemId);
    LOG_INFO("View configuration: %s", DxrViewConfigTypeName(xr.viewConfigType));

    { XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
      xrGetSystemProperties(xr.instance, xr.systemId, &sp);
      memcpy(xr.systemName, sp.systemName, sizeof(xr.systemName)); }

    if (xr.hasDisplayInfoExt) {
        XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
        XrDisplayInfoDXR di = {(XrStructureType)XR_TYPE_DISPLAY_INFO_DXR};
        XrDisplayDesktopPositionDXR desktopPos = {};
        desktopPos.type = XR_TYPE_DISPLAY_DESKTOP_POSITION_DXR;
        // display_info v18: the full panel rect, for --rect clamping. Additive
        // and separately chained — an older runtime just leaves it zero.
        XrDisplayDesktopInfoDXR desktopInfo = {};
        desktopInfo.type = XR_TYPE_DISPLAY_DESKTOP_INFO_DXR;
        desktopPos.next = &desktopInfo;
        di.next = &desktopPos;
        sp.next = &di;
        if (XR_SUCCEEDED(xrGetSystemProperties(xr.instance, xr.systemId, &sp))) {
            xr.displayDesktopRect = desktopInfo.desktopRect;
            xr.displayPanelConfirmed = desktopInfo.isPanelConfirmed == XR_TRUE;
            LOG_INFO("Display desktop rect: (%d, %d) %dx%d panelConfirmed=%s device='%s'",
                     xr.displayDesktopRect.offset.x, xr.displayDesktopRect.offset.y,
                     xr.displayDesktopRect.extent.width, xr.displayDesktopRect.extent.height,
                     xr.displayPanelConfirmed ? "yes" : "no", desktopInfo.deviceName);
            xr.displayWidthM = di.displaySizeMeters.width;
            xr.displayHeightM = di.displaySizeMeters.height;
            xr.nominalViewerX = di.nominalViewerPositionInDisplaySpace.x;
            xr.nominalViewerY = di.nominalViewerPositionInDisplaySpace.y;
            xr.nominalViewerZ = di.nominalViewerPositionInDisplaySpace.z;
            g_displayHeightM = xr.displayHeightM;
            g_nominalViewerZ = xr.nominalViewerZ;
            xr.displayPixelWidth = di.displayPixelWidth;
            xr.displayPixelHeight = di.displayPixelHeight;
            xr.displayScreenLeft = desktopPos.left;
            xr.displayScreenTop = desktopPos.top;
        }
        xrGetInstanceProcAddr(xr.instance, "xrRequestDisplayRenderingModeDXR",
            (PFN_xrVoidFunction*)&xr.pfnRequestDisplayRenderingModeEXT);
        xrGetInstanceProcAddr(xr.instance, "xrEnumerateDisplayRenderingModesDXR",
            (PFN_xrVoidFunction*)&xr.pfnEnumerateDisplayRenderingModesEXT);
    }

    LOG_INFO("OpenXR initialized: %s", xr.systemName);
    return true;
}

static bool GetVulkanGraphicsRequirements(AppXrSession& xr) {
    PFN_xrGetVulkanGraphicsRequirementsKHR fn = nullptr;
    xrGetInstanceProcAddr(xr.instance, "xrGetVulkanGraphicsRequirementsKHR", (PFN_xrVoidFunction*)&fn);
    if (!fn) return false;
    XrGraphicsRequirementsVulkanKHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    return XR_SUCCEEDED(fn(xr.instance, xr.systemId, &req));
}

static std::vector<std::string> SplitSpaceSeparated(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        size_t e = s.find(' ', i);
        if (e == std::string::npos) e = s.size();
        std::string n = s.substr(i, e - i);
        if (!n.empty() && n[0] != '\0') out.push_back(n);
        i = e + 1;
    }
    return out;
}

static bool CreateVulkanInstance(AppXrSession& xr, VkInstance& vkInstance) {
    PFN_xrGetVulkanInstanceExtensionsKHR fn = nullptr;
    xrGetInstanceProcAddr(xr.instance, "xrGetVulkanInstanceExtensionsKHR", (PFN_xrVoidFunction*)&fn);
    if (!fn) return false;
    uint32_t bufSize = 0;
    fn(xr.instance, xr.systemId, 0, &bufSize, nullptr);
    std::string extStr(bufSize, '\0');
    fn(xr.instance, xr.systemId, bufSize, &bufSize, extStr.data());
    std::vector<std::string> extNames = SplitSpaceSeparated(extStr);
    std::vector<const char*> extPtrs;
    for (auto& n : extNames) extPtrs.push_back(n.c_str());

    VkApplicationInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "DXR Splat Viewer";
    ai.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &ai;
    ci.enabledExtensionCount = (uint32_t)extPtrs.size();
    ci.ppEnabledExtensionNames = extPtrs.data();
    VK_CHECK(vkCreateInstance(&ci, nullptr, &vkInstance));
    return true;
}

static bool GetVulkanPhysicalDevice(AppXrSession& xr, VkInstance vkInstance, VkPhysicalDevice& pd) {
    PFN_xrGetVulkanGraphicsDeviceKHR fn = nullptr;
    xrGetInstanceProcAddr(xr.instance, "xrGetVulkanGraphicsDeviceKHR", (PFN_xrVoidFunction*)&fn);
    if (!fn) return false;
    XR_CHECK(fn(xr.instance, xr.systemId, vkInstance, &pd));
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
    LOG_INFO("GPU: %s", props.deviceName);
    return true;
}

static bool GetVulkanDeviceExtensions(AppXrSession& xr, std::vector<const char*>& exts,
    std::vector<std::string>& storage) {
    PFN_xrGetVulkanDeviceExtensionsKHR fn = nullptr;
    xrGetInstanceProcAddr(xr.instance, "xrGetVulkanDeviceExtensionsKHR", (PFN_xrVoidFunction*)&fn);
    if (!fn) return false;
    uint32_t bufSize = 0;
    fn(xr.instance, xr.systemId, 0, &bufSize, nullptr);
    std::string extStr(bufSize, '\0');
    fn(xr.instance, xr.systemId, bufSize, &bufSize, extStr.data());
    storage = SplitSpaceSeparated(extStr);
    for (auto& n : storage) exts.push_back(n.c_str());
    return true;
}

static bool FindGraphicsQueueFamily(VkPhysicalDevice pd, uint32_t& idx) {
    uint32_t count = 0; vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, nullptr);
    std::vector<VkQueueFamilyProperties> fams(count);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, fams.data());
    for (uint32_t i = 0; i < count; i++)
        if (fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { idx = i; return true; }
    return false;
}

static bool CreateVulkanDevice(VkPhysicalDevice pd, uint32_t qfi,
    const std::vector<const char*>& exts, VkDevice& dev, VkQueue& queue) {
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {};
    qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qi.queueFamilyIndex = qfi; qi.queueCount = 1; qi.pQueuePriorities = &prio;

    VkPhysicalDeviceFeatures features = {};
    features.shaderStorageImageWriteWithoutFormat = VK_TRUE;

    VkDeviceCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    ci.queueCreateInfoCount = 1; ci.pQueueCreateInfos = &qi;
    ci.enabledExtensionCount = (uint32_t)exts.size(); ci.ppEnabledExtensionNames = exts.data();
    ci.pEnabledFeatures = &features;
    VK_CHECK(vkCreateDevice(pd, &ci, nullptr, &dev));
    vkGetDeviceQueue(dev, qfi, 0, &queue);
    return true;
}

// (Re)read the runtime's rendering-mode table. Called once after
// xrCreateSession and again on XrEventDataRenderingModeChangedDXR and
// XrEventDataRenderingModeTableChangedDXR (ADR-066: a live 3D-mode change can
// rewrite an entry's view count, tiles or scale under an unchanged index). The
// render loop re-derives its tiling from these arrays every frame, so a re-read
// IS the retile; the swapchain is never recreated (INV-4.9), it was sized at
// the runtime's stated worst case (CreateSwapchains, INV-4.2).
static void EnumerateRenderingModes(AppXrSession& xr) {
    if (!xr.pfnEnumerateDisplayRenderingModesEXT || xr.session == XR_NULL_HANDLE) return;
    uint32_t modeCount = 0;
    if (XR_FAILED(xr.pfnEnumerateDisplayRenderingModesEXT(xr.session, 0, &modeCount, nullptr)) || modeCount == 0)
        return;
    std::vector<XrDisplayRenderingModeInfoDXR> modes(modeCount);
    for (auto& m : modes) { m.type = XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR; m.next = nullptr; }
    if (XR_FAILED(xr.pfnEnumerateDisplayRenderingModesEXT(xr.session, modeCount, &modeCount, modes.data())))
        return;
    xr.renderingModeCount = modeCount > 8 ? 8 : modeCount;
    xr.activeRenderingMode = -1;
    LOG_INFO("Display rendering modes (%u):", modeCount);
    for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
        xr.renderingModeViewCounts[i] = modes[i].viewCount;
        xr.renderingModeScaleX[i] = modes[i].viewScaleX;
        xr.renderingModeScaleY[i] = modes[i].viewScaleY;
        xr.renderingModeDisplay3D[i] = (modes[i].hardwareDisplay3D == XR_TRUE);
        xr.renderingModeIsRequestable[i] = (modes[i].isRequestable == XR_TRUE);
        xr.renderingModeTileColumns[i] = modes[i].tileColumns ? modes[i].tileColumns : 1;
        xr.renderingModeTileRows[i] = modes[i].tileRows ? modes[i].tileRows : 1;
        // Only a 3D mode is a candidate for the app's default —
        // see AppXrSession::activeRenderingMode.
        if (modes[i].isActive == XR_TRUE && modes[i].hardwareDisplay3D == XR_TRUE)
            xr.activeRenderingMode = (int32_t)i;
        LOG_INFO("  [%u] %s (views=%u, scale=%.2fx%.2f, tiles=%ux%u, 3D=%d, active=%d)",
            modes[i].modeIndex, modes[i].modeName, modes[i].viewCount,
            modes[i].viewScaleX, modes[i].viewScaleY,
            xr.renderingModeTileColumns[i], xr.renderingModeTileRows[i],
            modes[i].hardwareDisplay3D, modes[i].isActive == XR_TRUE);
    }
}

static bool CreateSession(AppXrSession& xr, VkInstance vkInstance, VkPhysicalDevice pd,
    VkDevice dev, uint32_t qfi) {
    XrGraphicsBindingVulkanKHR vkBinding = {XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    vkBinding.instance = vkInstance;
    vkBinding.physicalDevice = pd;
    vkBinding.device = dev;
    vkBinding.queueFamilyIndex = qfi;
    vkBinding.queueIndex = 0;

    // Handle app: the window helper hands back the binding for its platform
    // (xlib, or Wayland + its surface-geometry struct), bound to the CONTENT
    // (never the header bar), with transparentBackgroundEnabled set when the
    // window is transparent-capable — the runtime fixes the swapchain's alpha
    // mode here, so Ctrl+T can only work if the session starts this way. Opaque
    // frames write alpha 1 throughout, which composites exactly like an opaque
    // session. Falls back to hosted-NULL (no window binding — the runtime self-creates a
    // window at native resolution) when there is no app window.
    const bool useAppWindow = xr.hasAppWindow;

    XrSessionCreateInfo si = {XR_TYPE_SESSION_CREATE_INFO};
    si.next = useAppWindow ? g_window.session_binding_chain(&vkBinding) : (const void*)&vkBinding;
    si.systemId = xr.systemId;
    XR_CHECK(xrCreateSession(xr.instance, &si, &xr.session));
    if (useAppWindow) g_window.attach_session(xr.instance, xr.session);   // Wayland geometry feed
    LOG_INFO("Session created (%s%s)", useAppWindow ? g_window.describe().c_str() : "hosted-NULL",
             (useAppWindow && g_transparentCapable)
                 ? (g_transparentBg ? ", transparent-capable — starting TRANSPARENT"
                                    : ", transparent-capable — starting opaque (Ctrl+T toggles)")
                 : ", opaque only (no Ctrl+T)");

    EnumerateRenderingModes(xr);
    return true;
}

static bool CreateSpaces(AppXrSession& xr) {
    XrReferenceSpaceCreateInfo ci = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    ci.poseInReferenceSpace = {{0,0,0,1},{0,0,0}};
    XR_CHECK(xrCreateReferenceSpace(xr.session, &ci, &xr.localSpace));
    return true;
}

static bool CreateSwapchains(AppXrSession& xr) {
    uint32_t viewCount = 0;
    xrEnumerateViewConfigurationViews(xr.instance, xr.systemId, xr.viewConfigType, 0, &viewCount, nullptr);
    std::vector<XrViewConfigurationView> views(viewCount, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    xrEnumerateViewConfigurationViews(xr.instance, xr.systemId, xr.viewConfigType, viewCount, &viewCount, views.data());
    xr.maxViewCount = viewCount;
    LOG_INFO("View config: %u views reported by runtime", viewCount);

    uint32_t fmtCount = 0;
    xrEnumerateSwapchainFormats(xr.session, 0, &fmtCount, nullptr);
    std::vector<int64_t> fmts(fmtCount);
    xrEnumerateSwapchainFormats(xr.session, fmtCount, &fmtCount, fmts.data());

    // _SRGB first (INV-4.6) — the one rule, shared with every leg: see
    // gsChooseSwapchainFormat. Display-referred bytes in an UNORM swapchain
    // are encoded twice by a v2.21.7+ runtime.
    int64_t selectedFmt = fmts.empty() ? (int64_t)VK_FORMAT_B8G8R8A8_UNORM
                                       : gsChooseSwapchainFormat(fmts.data(), (uint32_t)fmts.size());

    // Worst-case-size across advertised modes (see swapchain-model.md).
    uint32_t w = views[0].recommendedImageRectWidth * 2;
    uint32_t h = views[0].recommendedImageRectHeight;
    if (xr.displayPixelWidth > 0 && xr.displayPixelHeight > 0) {
        w = xr.displayPixelWidth;
        h = xr.displayPixelHeight;
        if (xr.renderingModeCount > 0) {
            uint32_t maxW = 0, maxH = 0;
            for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
                uint32_t aw = (uint32_t)((double)xr.renderingModeTileColumns[i] * xr.renderingModeScaleX[i] * (double)xr.displayPixelWidth);
                uint32_t ah = (uint32_t)((double)xr.renderingModeTileRows[i] * xr.renderingModeScaleY[i] * (double)xr.displayPixelHeight);
                if (aw > maxW) maxW = aw;
                if (ah > maxH) maxH = ah;
            }
            if (maxW > w) w = maxW;
            if (maxH > h) h = maxH;
        }
    }

    // Allocated ONCE, at the worst case the runtime states (INV-4.2, ADR-066
    // Amendment 2): XrDisplayRenderingWorstCaseDXR (display_info v28) covers
    // every 3D mode of every screen the runtime claimed, so a live 3D-mode
    // switch or a table change retiles into this same swapchain. Per
    // dimension, the larger of it and the start-up mode loop above. A runtime
    // that states none (older than v28) leaves the struct zero: keep the loop.
    {
        const uint32_t tableW = w, tableH = h;
        XrDisplayRenderingWorstCaseDXR wc;
        if (DxrQueryRenderingWorstCase(xr.instance, xr.systemId, xr.hasDisplayInfoExt ? 1 : 0, &wc)) {
            if (wc.maxAtlasWidthPixels > w) w = wc.maxAtlasWidthPixels;
            if (wc.maxAtlasHeightPixels > h) h = wc.maxAtlasHeightPixels;
            LOG_INFO("Swapchain at the runtime's worst case: atlas %ux%u (view %ux%u, %u views) -> %ux%u "
                     "(the start-up mode loop gave %ux%u)",
                     wc.maxAtlasWidthPixels, wc.maxAtlasHeightPixels, wc.maxViewWidthPixels,
                     wc.maxViewHeightPixels, wc.maxViewCount, w, h, tableW, tableH);
        } else {
            LOG_WARN("Runtime states no rendering worst case (XR_DXR_display_info < v28 or no display info): "
                     "swapchain %ux%u from the start-up mode loop", w, h);
        }
    }

    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    // MUTABLE_FORMAT: lets the graphics renderer (when selected) write the
    // _SRGB image through an UNORM view — its present pass, #143.
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                     XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
    sci.format = selectedFmt;
    sci.sampleCount = 1;
    sci.width = w; sci.height = h;
    sci.faceCount = 1; sci.arraySize = 1; sci.mipCount = 1;

    XR_CHECK(xrCreateSwapchain(xr.session, &sci, &xr.swapchain.swapchain));
    xr.swapchain.width = w; xr.swapchain.height = h; xr.swapchain.format = selectedFmt;

    uint32_t imgCount = 0;
    xrEnumerateSwapchainImages(xr.swapchain.swapchain, 0, &imgCount, nullptr);
    xr.swapchain.imageCount = imgCount;

    LOG_INFO("Swapchain: %ux%u, %u images, format=%lld", w, h, imgCount, (long long)selectedFmt);
    return true;
}

static void PollEvents(AppXrSession& xr) {
    XrEventDataBuffer event = {};
    event.type = XR_TYPE_EVENT_DATA_BUFFER;
    while (xrPollEvent(xr.instance, &event) == XR_SUCCESS) {
        if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* ssc = (XrEventDataSessionStateChanged*)&event;
            xr.sessionState = ssc->state;
            if (ssc->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi = {XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = xr.viewConfigType;
                xrBeginSession(xr.session, &bi);
                xr.sessionRunning = true;
            } else if (ssc->state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(xr.session);
                xr.sessionRunning = false;
            } else if (ssc->state == XR_SESSION_STATE_EXITING ||
                       ssc->state == XR_SESSION_STATE_LOSS_PENDING) {
                xr.exitRequested = true;
            }
        } else if (event.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR) {
            // The runtime (or the shell / another client) switched mode. Re-read
            // the table first (an entry can change with the mode); the event's
            // index stays authoritative.
            auto* rmc = (XrEventDataRenderingModeChangedDXR*)&event;
            EnumerateRenderingModes(xr);
            if (rmc->currentModeIndex < xr.renderingModeCount) {
                xr.currentRenderingMode = rmc->currentModeIndex;
                LOG_INFO("Rendering mode changed: %u -> %u", rmc->previousModeIndex, rmc->currentModeIndex);
            }
        } else if (event.type == XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR) {
            // display_info v27 (ADR-066): the table changed under the active
            // index. Re-read it and retile; never recreate the swapchain
            // (INV-4.9), it was sized at the stated worst case. The flags'
            // RECREATE_SWAPCHAINS bit is reserved: logged, never acted on.
            auto* te = (XrEventDataRenderingModeTableChangedDXR*)&event;
            EnumerateRenderingModes(xr);
            if (te->activeModeIndex < xr.renderingModeCount) xr.currentRenderingMode = te->activeModeIndex;
            LOG_INFO("Rendering mode table changed (active %u, flags 0x%llx) — table re-read, retiled into the "
                     "same swapchain", te->activeModeIndex, (unsigned long long)te->flags);
        }
        event.type = XR_TYPE_EVENT_DATA_BUFFER;
    }
}

static bool BeginFrame(AppXrSession& xr, XrFrameState& fs) {
    fs = {XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(xr.session, nullptr, &fs))) return false;
    return XR_SUCCEEDED(xrBeginFrame(xr.session, nullptr));
}

static bool AcquireSwapchainImage(AppXrSession& xr, uint32_t& imageIndex) {
    XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(xr.swapchain.swapchain, &ai, &imageIndex))) return false;
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 1000000000;
    return XR_SUCCEEDED(xrWaitSwapchainImage(xr.swapchain.swapchain, &wi));
}

static void ReleaseSwapchainImage(AppXrSession& xr) {
    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(xr.swapchain.swapchain, &ri);
}

// `extraLayer` (the Library / viewer chrome HUD) goes LAST, over the scene.
static XrResult EndFrame(AppXrSession& xr, XrTime displayTime,
    XrCompositionLayerProjectionView* projViews, uint32_t viewCount,
    const void* frameEndNext = nullptr,
    const XrCompositionLayerBaseHeader* extraLayer = nullptr) {
    XrCompositionLayerProjection layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    layer.space = xr.localSpace;
    layer.viewCount = viewCount;
    layer.views = projViews;
    layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    const XrCompositionLayerBaseHeader* layers[2] = {};
    uint32_t layerCount = 0;
    if (viewCount > 0) layers[layerCount++] = (const XrCompositionLayerBaseHeader*)&layer;
    if (extraLayer != nullptr) layers[layerCount++] = extraLayer;
    XrFrameEndInfo ei = {XR_TYPE_FRAME_END_INFO};
    ei.next = frameEndNext;
    ei.displayTime = displayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = layerCount;
    ei.layers = layerCount > 0 ? layers : nullptr;
    return xrEndFrame(xr.session, &ei);
}

static void CleanupOpenXR(AppXrSession& xr) {
    if (xr.swapchain.swapchain) xrDestroySwapchain(xr.swapchain.swapchain);
    if (xr.localSpace) xrDestroySpace(xr.localSpace);
    if (xr.session) xrDestroySession(xr.session);
    if (xr.instance) xrDestroyInstance(xr.instance);
    // The app window is destroyed separately, LAST — after the Vulkan
    // instance, since the runtime's VkSurfaceKHR borrows its connection.
}

// ============================================================================
// App-owned window (handle app) — displayxr::linux_window, X11 or Wayland
// ============================================================================

static const unsigned int kDefaultWindowW = 1920;
static const unsigned int kDefaultWindowH = 1080;

// Create the window: 1920x1080 content centred on the 3D panel (a panel-sized
// GAUSS_WINDOW goes fullscreen on it, INV-1.3), with the shared header bar.
// --rect=X,Y,W,H (the undock contract) puts the CONTENT at exactly that
// desktop device-px rect instead, windowed, on X11 and Wayland alike.
// Returns false when no window could be made -> hosted-NULL.
static bool CreateAppWindow(AppXrSession& xr) {
    if (xr.windowBackend == DxrWindowBackend::Auto) return false;

    unsigned int w = kDefaultWindowW, h = kDefaultWindowH;
    const bool panelKnown = xr.displayPixelWidth > 0 && xr.displayPixelHeight > 0;
    const int prx = xr.displayScreenLeft, pry = xr.displayScreenTop;
    const int prw = (int)xr.displayPixelWidth, prh = (int)xr.displayPixelHeight;
    bool explicitPos = false;
    int px = 0, py = 0;

    // GAUSS_WINDOW="WxH+X+Y" override (X,Y absolute virtual-desktop px, X11
    // only); WxH alone re-centres on the panel.
    if (const char* wenv = getenv("GAUSS_WINDOW")) {
        unsigned int ow = 0, oh = 0; int ox = 0, oy = 0;
        int n = sscanf(wenv, "%ux%u+%d+%d", &ow, &oh, &ox, &oy);
        if (n >= 2 && ow > 0 && oh > 0) {
            w = ow; h = oh;
            if (n >= 4) { explicitPos = true; px = ox; py = oy; }
            LOG_INFO("GAUSS_WINDOW override: %ux%u%s", w, h, n >= 4 ? " at an absolute position" : "");
        }
    }
    // --rect wins over GAUSS_WINDOW and the default: the undock contract's
    // explicit content rect, desktop device px. Windows-leg policy: exactly the
    // rect the caller measured, nudged INTO the panel only when the runtime
    // confirmed the panel; placed on BOTH backends by request_initial_rect.
    if (g_launch.hasRect) {
        int32_t rx = g_launch.rectX, ry = g_launch.rectY;
        dxr::ClampRectIntoPanel(rx, ry, g_launch.rectW, g_launch.rectH, xr.displayDesktopRect.offset.x,
                                xr.displayDesktopRect.offset.y, xr.displayDesktopRect.extent.width,
                                xr.displayDesktopRect.extent.height, xr.displayPanelConfirmed);
        LOG_INFO("Launch rect: requested (%d,%d %dx%d) -> final (%d,%d %dx%d) panel=(%d,%d %dx%d) confirmed=%d "
                 "dpr=%.2f",
                 g_launch.rectX, g_launch.rectY, g_launch.rectW, g_launch.rectH, rx, ry, g_launch.rectW,
                 g_launch.rectH, xr.displayDesktopRect.offset.x, xr.displayDesktopRect.offset.y,
                 xr.displayDesktopRect.extent.width, xr.displayDesktopRect.extent.height,
                 xr.displayPanelConfirmed ? 1 : 0, g_launch.hasDpr ? g_launch.dpr : 0.0f);
        w = (unsigned int)g_launch.rectW;
        h = (unsigned int)g_launch.rectH;
        explicitPos = true;
        px = rx;
        py = ry;
        g_window.request_initial_rect(rx, ry, (uint32_t)g_launch.rectW, (uint32_t)g_launch.rectH);
    }
    if (!explicitPos && panelKnown) {
        px = prx + (prw - (int)w) / 2;
        py = pry + (prh - (int)h) / 2;
        LOG_INFO("3D panel (display_info) %dx%d at (%d,%d) — centering %ux%u window at (%d,%d)",
                 prw, prh, prx, pry, w, h, px, py);
    }

    DxrLinuxWindowDesc desc;
    desc.width = w;
    desc.height = h;
    desc.panel_left = prx;
    desc.panel_top = pry;
    desc.panel_width = (uint32_t)prw;
    desc.panel_height = (uint32_t)prh;
    // --title is a SUFFIX, never a replacement (Windows CreateAppWindow).
    static std::string s_title;
    s_title = "DXR Splat Viewer";
    if (!g_launch.title.empty()) s_title += " - " + g_launch.title;
    desc.title = s_title.c_str();
    desc.app_id = "com.displayxr.gaussiansplat";
    desc.transparent = g_transparentCapable;   // ARGB visual / alpha surface: Ctrl+T can work
    desc.keep_above = g_transparentCapable && g_transparentBg;             // --transparent floats
    desc.transparent_background = g_transparentCapable && g_transparentBg; // no header bar while transparent
    desc.x11_header_bar = true;     // LMB on the bar moves the window (snapped)
    // RMB drags the window from anywhere in the content (the demos'
    // convention, windows/main.cpp's RmbWindowDrag) — the only way to move it
    // once Ctrl+T hides the bar. LMB below the bar stays the scene orbit.
    desc.x11_drag_button = 3;
    desc.wayland_drag_button = 3;
    desc.has_position = explicitPos || panelKnown;
    desc.x = px;
    desc.y = py;
    // (A --rect window is always windowed: request_initial_rect overrides.)
    desc.fullscreen_on_wayland = !g_launch.hasRect && panelKnown && (int)w == prw && (int)h == prh;

    if (!g_window.create(xr.windowBackend, desc)) {
        LOG_WARN("%s window creation failed — using hosted-NULL windowing",
                 DxrLinuxWindow::backend_name(xr.windowBackend));
        return false;
    }
    xr.hasAppWindow = true;
    if (g_transparentCapable && !g_window.is_transparent()) {
        // X11 screen without an ARGB visual: the handle path stays (it is what
        // weaves window-relative); only transparency is lost.
        g_transparentCapable = false;
        g_transparentBg = false;
    }
    uint32_t cw = w, ch = h;
    g_window.current_size(&cw, &ch);
    xr.xWinW = cw;
    xr.xWinH = ch;
    LOG_INFO("Created %ux%u %s window on %s", cw, ch,
             g_window.is_transparent() ? "transparent-capable" : "opaque",
             g_window.connection_description().c_str());
    return true;
}

// ============================================================================
// File-open dialog (Ctrl+O) — async zenity picker + X11 event pump
// ============================================================================

// ── The chrome's toast, the standalone test, one load path ──────────────────

static double ChromeNowSec() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

//! A transient message, drawn by the chrome in the setting chip's slot (setting
//! changes need none: the chip names them by itself). Logged too.
static void ShowToast(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_toastText = buf;
    g_toastUntilSec = ChromeNowSec() + 1.6;
    LOG_INFO("toast: %s", buf);
}

//! The toast's opacity now: 1, fading out over its last 0.25 s.
static float ToastAlpha() {
    const double left = g_toastUntilSec - ChromeNowSec();
    if (g_toastText.empty() || left <= 0.0) return 0.0f;
    return left >= 0.25 ? 1.0f : (float)(left / 0.25);
}

/*
 * Not under a workspace controller: every enumerated mode is requestable (a
 * controller that owns the mode marks them not), or there is no mode table.
 */
static bool IsStandaloneSession(const AppXrSession& xr) {
    return (xr.renderingModeCount == 0) ||
           (xr.currentRenderingMode < xr.renderingModeCount &&
            xr.renderingModeIsRequestable[xr.currentRenderingMode]);
}

static std::string BaseName(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// Scenes load in the background (gs_load_queue.h): a wait animation takes the
// old scene's place until the new one is ready. Pumped between frames.
static GsLoadQueue g_loads;

//! Load a scene from disk and frame it — the one path every way of opening a
//! scene takes (startup, Ctrl+O's dialog, the Library, a --src download). In the
//! background: once it is on screen, the title, the framing, the capture chip and
//! Recent follow, in the order a load always had. `title`: the chrome's title ("" =
//! the file name). `recent`: list it in the Library's Recent. A failure keeps the
//! old scene, says so in the toast, and calls `onFail` (if any).
static void LoadScenePath(const std::string& path, const std::string& title, bool recent,
                          void (*onFail)(const std::string&) = nullptr) {
    LOG_INFO("Loading scene: %s", path.c_str());
    g_loads.Load(g_gsRenderer, path, [path, title, recent, onFail](const GsLoadOutcome& o) {
        if (!o.ok) {
            LOG_WARN("Load failed for %s (%s)", path.c_str(), o.error.c_str());
            ShowToast("Could not open %s", BaseName(path).c_str());
            gsbrowser::forget_recent(path);  // a file that cannot be opened does not stay in Recent
            // The load had freed the old scene for room (gs_scene_prepare.h): back to the Library.
            if (!g_gsRenderer.hasScene()) gsbrowser::request_show();
            if (onFail) onFail(path);
            return;
        }
        LOG_INFO("Loaded %s (%u gaussians)", path.c_str(), g_gsRenderer.gaussianCount());
        g_loadedFileName = title.empty() ? BaseName(path) : title;
        g_loadedScenePath = path;
        ApplyRigForLoadedScene();
        // A photo-lifted scene opens with a chip naming its capture camera (the Info
        // panel keeps it); nothing for a scene that carries no camera block.
        const std::string chip = GsCaptureChip(g_gsRenderer.sceneCamera());
        if (!chip.empty()) {
            ShowToast("%s", chip.c_str());
            g_toastUntilSec = ChromeNowSec() + 4.0;  // long enough to read
        }
        if (recent) gsbrowser::note_opened(path);  // the Library's Recent
    });
}

// Non-blocking zenity file-selection: fork/exec with a pipe, polled every
// frame so the XR frame loop never stalls. zenity is NOT a hard dependency —
// when absent the child exits 127 and we log a hint. Windows-parity semantics:
// pick a .spz/.ply → g_gsRenderer.loadScene. `folder`: the Library's
// "Add folder..." — a directory chooser whose answer goes to the Library.
static pid_t g_pickerPid = -1;
static int g_pickerFd = -1;
static std::string g_pickerBuf;
static bool g_pickerFolder = false;

static void StartFilePicker(bool folder = false) {
    if (g_pickerPid > 0) return; // dialog already open
    int fds[2];
    if (pipe(fds) != 0) { LOG_WARN("file picker: pipe() failed"); return; }
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); LOG_WARN("file picker: fork() failed"); return; }
    if (pid == 0) {
        // Child: zenity prints the chosen path on stdout.
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]); close(fds[1]);
        std::string startDir = ExecutableDir(); // bundled butterfly.spz lives here
        if (!startDir.empty() && startDir.back() != '/') startDir += '/';
        std::string filenameArg = "--filename=" + startDir;
        const char* argv[] = {"zenity", "--file-selection", "--title=Open 3DGS scene",
                              filenameArg.c_str(),
                              "--file-filter=3DGS scenes | *.spz *.ply *.sog *.SPZ *.PLY *.SOG",
                              "--file-filter=All files | *", nullptr};
        const char* folderArgv[] = {"zenity", "--file-selection", "--directory",
                                    "--title=Add a folder of scenes", nullptr};
        execvp("zenity", const_cast<char* const*>(folder ? folderArgv : argv));
        _exit(127); // zenity not installed
    }
    close(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    g_pickerPid = pid;
    g_pickerFd = fds[0];
    g_pickerBuf.clear();
    g_pickerFolder = folder;
    LOG_INFO("file picker: zenity dialog opened%s", folder ? " (folder)" : "");
}

static void PollFilePicker() {
    if (g_pickerPid <= 0) return;
    // Drain whatever the child has written so far.
    char buf[512];
    ssize_t n;
    while ((n = read(g_pickerFd, buf, sizeof(buf))) > 0) g_pickerBuf.append(buf, (size_t)n);
    int status = 0;
    pid_t r = waitpid(g_pickerPid, &status, WNOHANG);
    if (r != g_pickerPid) return; // still open
    while ((n = read(g_pickerFd, buf, sizeof(buf))) > 0) g_pickerBuf.append(buf, (size_t)n);
    close(g_pickerFd);
    g_pickerFd = -1; g_pickerPid = -1;

    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code == 127) {
        LOG_WARN("file picker: zenity not installed (apt install zenity)");
        ShowToast("No file dialog: install zenity");
        return;
    }
    if (code != 0) { LOG_INFO("file picker: cancelled"); return; }
    // Trim the trailing newline zenity appends.
    while (!g_pickerBuf.empty() && (g_pickerBuf.back() == '\n' || g_pickerBuf.back() == '\r'))
        g_pickerBuf.pop_back();
    if (g_pickerBuf.empty()) return;
    if (g_pickerFolder) {
        gsbrowser::add_folder(g_pickerBuf);  // listed, and shown, by the Library
        return;
    }
    LoadScenePath(g_pickerBuf, std::string(), /*recent=*/true);
}

// ============================================================================
// --src=<url> — download to the per-user cache, then load (Windows StartUrlFetch)
// ============================================================================
//
// The Windows leg's flow on displayxr-common's desktop-Linux fetcher (the same
// dxr::FetchUrlToCache: SHA-1-named cache files, byte cap, timeouts; libcurl
// loaded at run time). Cache: $XDG_CACHE_HOME/displayxr/gaussiansplat. As on
// Windows, the URL a redirect chain lands on is re-checked with the STRICT
// (protocol) policy whatever the launch path. The worker never loads; the
// finished path is handed to the main thread (PollSrcFetch), like a Ctrl+O
// pick. Progress is logged (throttled to ~1 Hz), not toasted.

static std::atomic<bool> g_fetchInFlight{false};
static std::mutex g_fetchMutex;
static bool g_fetchDone = false;   //!< under g_fetchMutex
static std::string g_fetchPath;    //!< under g_fetchMutex
static std::string g_fetchTitle;   //!< the URL's file name, for the chrome's title (main thread)

static void StartUrlFetch(const std::string& url, uint64_t maxBytes, bool noCache) {
    bool expected = false;
    if (!g_fetchInFlight.compare_exchange_strong(expected, true)) {
        LOG_WARN("Download refused, one already in flight: %s (Busy - a download is already running)",
                 url.c_str());
        return;
    }
    LOG_INFO("Fetching --src URL: %s (maxBytes=%llu noCache=%d)", url.c_str(), (unsigned long long)maxBytes,
             noCache ? 1 : 0);
    {
        // The cached file is named by a hash: title the scene by the URL's own name.
        std::string name = url.substr(0, url.find_first_of("?#"));
        g_fetchTitle = BaseName(name);
    }
    std::thread([url, maxBytes, noCache]() {
        dxr::UrlFetchOptions opts;
        opts.cacheDir = dxr::DefaultCacheDir("gaussiansplat");
        opts.allowedExtensions = {".ply", ".spz", ".sog"};
        opts.maxBytes = maxBytes;
        opts.noCache = noCache;
        opts.urlAllowed = [](const std::string& finalUrl) {
            const bool allowed = dxr::LaunchPolicyAllowsUrl(finalUrl, /*fromProtocol=*/true);
            if (!allowed) LOG_WARN("Redirect target refused by launch policy: %s", finalUrl.c_str());
            return allowed;
        };
        auto lastLog = std::chrono::steady_clock::now();
        opts.progress = [&lastLog](uint64_t done, uint64_t total) {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastLog < std::chrono::seconds(1)) return;
            lastLog = now;
            if (total > 0)
                LOG_INFO("Downloading  %llu%%  (%.1f / %.1f MB)", (unsigned long long)(done * 100ull / total),
                         (double)done / (1024.0 * 1024.0), (double)total / (1024.0 * 1024.0));
            else
                LOG_INFO("Downloading  %.1f MB", (double)done / (1024.0 * 1024.0));
        };
        const dxr::UrlFetchResult r = dxr::FetchUrlToCache(url, opts);
        if (!r.ok) {
            LOG_ERROR("Download failed for %s: %s", url.c_str(), r.error.c_str());
            g_fetchInFlight.store(false);
            return;
        }
        LOG_INFO("Downloaded %llu bytes%s -> %s", (unsigned long long)r.bytes, r.fromCache ? " (cache hit)" : "",
                 r.path.c_str());
        {
            std::lock_guard<std::mutex> lock(g_fetchMutex);
            g_fetchPath = r.path;
            g_fetchDone = true;
        }
        g_fetchInFlight.store(false);
    }).detach();
}

//! Main thread: load what the fetch worker delivered.
static void PollSrcFetch() {
    std::string path;
    {
        std::lock_guard<std::mutex> lock(g_fetchMutex);
        if (!g_fetchDone) return;
        g_fetchDone = false;
        path.swap(g_fetchPath);
    }
    // Not listed in Recent: the cache path is the downloader's, not the user's file.
    LoadScenePath(path, g_fetchTitle, /*recent=*/false,
                  [](const std::string& p) { LOG_ERROR("--src: load failed for %s", p.c_str()); });
}

//! Monotonic seconds. The turntable's idle gate is a duration, so a steady
//! clock is what it needs — not wall time, which can step.
static double NowSec() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

//! Every input resets the turntable's idle countdown (input_handler.cpp's
//! MarkUserInput). Note WHICH events count on Windows: a key press, a wheel
//! notch, a button press, and a mouse MOVE ONLY WHILE DRAGGING — a bare
//! hover does not. Transcribed rather than broadened, because a hover-resets
//! version would mean the turntable never starts on a machine whose pointer
//! sits over the window.
static void MarkUserInput() {
    g_lastInputTimeSec = NowSec();
    g_openingPoseHeld = false;   // the opening pose has served its purpose
}

// Ctrl+T — Windows' transparentBgToggleRequested + kBorderlessMsg. The header
// bar hides while transparent (Windows goes borderless), the window floats
// above other apps, and the click-through region is re-applied (or dropped)
// by ClickthroughUpdate on the next frame, its only owner.
static void ToggleTransparentBackground() {
    if (!g_transparentCapable) {
        LOG_WARN("Ctrl+T ignored — this session is not transparent-capable "
                 "(no 32-bit ARGB visual, or hosted-NULL)");
        return;
    }
    g_transparentBg = !g_transparentBg;
    LOG_INFO("Transparent background: %s (Ctrl+T)", g_transparentBg ? "ON" : "OFF");
    g_window.set_transparent_background(g_transparentBg);
    if (!g_window.is_fullscreen()) g_window.set_keep_above(g_transparentBg);
    // No toast: transparent mode shows no UI; the chrome's chip says
    // "Transparent off" once back on the opaque side.
}

// The settings both a key and the chrome change, in one place each.

//! 3D depth ('-' / '=' and the chrome's More > 3D depth): the steady strength
//! the ModeSwitch ramp targets, 10 % .. 100 %.
static void AdjustDepth(float delta) {
    float v = g_steadyIpd + delta;
    if (v < 0.1f) v = 0.1f;
    if (v > 1.0f) v = 1.0f;
    g_steadyIpd = v;
    LOG_INFO("3D strength %.2f", g_steadyIpd);
}

//! Reset the view (SPACE, the dock's Reset): orbit back to the framed pose (the
//! launch --pose when one was supplied — Windows: g_fitYaw/Pitch/Zoom), zoom back
//! to its default. The 3D depth is a setting and stays. Windows' resetViewRequested does the same.
static void ResetView() {
    g_dispOrbitYaw = g_fitYaw; g_dispOrbitPitch = g_fitPitch;
    g_camOrbitYaw = 0.0f;  g_camOrbitPitch = 0.0f;
    g_scaleFactor = g_fitZoom;
    g_roamReset = g_roamActive;
    MarkUserInput();
    gsbrowser::chrome_note_reset();  // the chrome's "View reset" chip
    LOG_INFO("SPACE: view reset");
}

//! 'M' and the dock's auto-rotate: the turntable on/off.
static void ToggleTurntable() {
    g_animateEnabled = !g_animateEnabled;
    LOG_INFO("M: turntable %s", g_animateEnabled ? "ON" : "OFF");
}

//! The walking key `sym` stands for, or null. `sym` is shift level 0: always lower case.
static bool* WalkKey(uint32_t sym) {
    switch (sym) {
    case XK_w: return &g_walkKeys.w;
    case XK_a: return &g_walkKeys.a;
    case XK_s: return &g_walkKeys.s;
    case XK_d: return &g_walkKeys.d;
    case XK_e: return &g_walkKeys.e;
    case XK_q: return &g_walkKeys.q;
    case XK_Shift_L: case XK_Shift_R: return &g_walkKeys.shift;
    default: return nullptr;
    }
}

// Every event, before anyone consumes it: a release the Library or the chrome takes
// must still stop the walk.
static void TrackWalkKeys(const DxrWindowEvent& ev) {
    if (ev.type == DxrWindowEvent::Type::FocusLost) {
        g_walkKeys = {};
    } else if (ev.type == DxrWindowEvent::Type::KeyUp ||
               (ev.type == DxrWindowEvent::Type::KeyDown && !gsbrowser::showing() &&
                (ev.mods & DxrModCtrl) == 0)) {
        if (bool* k = WalkKey(ev.keysym)) *k = ev.type == DxrWindowEvent::Type::KeyDown;
    }
}

// The Library's share of a window event while it shows; true = consumed (the
// scene never sees it). Esc (or Ctrl+O again) goes back, the paging keys scroll,
// everything else (the mode keys, the orbit) waits until it closes.
static bool BrowserWindowEvent(const DxrWindowEvent& ev) {
    auto keyOf = [](uint32_t sym, gsbrowser::Key& k) {
        switch (sym) {
            case XK_Escape: k = gsbrowser::Key::Escape; return true;
            case XK_Page_Up: k = gsbrowser::Key::PageUp; return true;
            case XK_Page_Down: k = gsbrowser::Key::PageDown; return true;
            case XK_Home: k = gsbrowser::Key::Home; return true;
            case XK_End: k = gsbrowser::Key::End; return true;
            case XK_Up: k = gsbrowser::Key::Up; return true;
            case XK_Down: k = gsbrowser::Key::Down; return true;
            case XK_Left: k = gsbrowser::Key::Left; return true;
            case XK_Right: k = gsbrowser::Key::Right; return true;
            case XK_Return: case XK_KP_Enter: k = gsbrowser::Key::Enter; return true;
            default: return false;
        }
    };
    gsbrowser::Key k;
    switch (ev.type) {
    case DxrWindowEvent::Type::KeyDown:
        if ((ev.keysym == XK_o || ev.keysym == XK_O) && (ev.mods & DxrModCtrl) != 0) {
            gsbrowser::request_back();
        } else if (keyOf(ev.keysym, k)) {
            gsbrowser::key(k, true);
        }
        return true;
    case DxrWindowEvent::Type::KeyUp:
        if (keyOf(ev.keysym, k)) gsbrowser::key(k, false);
        return true;
    case DxrWindowEvent::Type::Motion:
        gsbrowser::pointer_move((float)ev.x, (float)ev.y);
        return true;
    case DxrWindowEvent::Type::ButtonDown:
    case DxrWindowEvent::Type::ButtonUp:
        if (ev.window_drag) return false;  // the helper moves the window
        gsbrowser::pointer_move((float)ev.x, (float)ev.y);
        if (ev.button == 1 || ev.button == 2 || ev.button == 3)
            gsbrowser::pointer_button(ev.button == 1 ? 0 : ev.button == 3 ? 1 : 2,
                                      ev.type == DxrWindowEvent::Type::ButtonDown);
        return true;
    case DxrWindowEvent::Type::Scroll:
        gsbrowser::pointer_wheel((float)ev.scroll_steps);
        return true;
    case DxrWindowEvent::Type::PointerLeave:
        gsbrowser::pointer_leave();
        return false;  // the depth cursor still learns the pointer left
    default:
        return false;
    }
}

// The viewer chrome's share of a window event while the Library is hidden; true =
// consumed. A left press on the chrome owns its drag and release (never an orbit);
// the wheel over it scrolls it (never a zoom). In transparent mode the chrome draws
// nothing, so nothing hits it and every event reaches the scene as before.
static bool ChromeWindowEvent(const DxrWindowEvent& ev) {
    switch (ev.type) {
    case DxrWindowEvent::Type::KeyDown:
        // No chrome_poke(): a shortcut changes a setting and the chip names it; it
        // must not bring the auto-hidden chrome back in 3D (the pointer does).
        // (ev.keysym is shift level 0: '?' arrives as Shift+slash on most layouts.)
        if (ev.keysym == XK_F1 || ev.keysym == XK_question ||
            (ev.keysym == XK_slash && (ev.mods & DxrModShift) != 0)) {
            gsbrowser::chrome_toggle_help();
            return true;
        }
        // Esc closes an open sheet first; with none open it quits, as before.
        if (ev.keysym == XK_Escape && gsbrowser::chrome_escape()) return true;
        return false;
    case DxrWindowEvent::Type::Motion:
        gsbrowser::pointer_move((float)ev.x, (float)ev.y);  // hover: tooltips, auto-hide
        gsbrowser::chrome_poke();
        return g_chromeCapture;
    case DxrWindowEvent::Type::ButtonDown:
        gsbrowser::chrome_poke();
        if (ev.window_drag || ev.button != 1) return false;
        if (!gsbrowser::chrome_hit((float)ev.x, (float)ev.y)) return false;
        g_chromeCapture = true;
        gsbrowser::pointer_move((float)ev.x, (float)ev.y);
        gsbrowser::pointer_button(0, true);
        return true;
    case DxrWindowEvent::Type::ButtonUp:
        if (ev.button != 1 || !g_chromeCapture) return false;
        g_chromeCapture = false;
        gsbrowser::pointer_move((float)ev.x, (float)ev.y);
        gsbrowser::pointer_button(0, false);
        return true;
    case DxrWindowEvent::Type::Scroll:
        gsbrowser::chrome_poke();
        if (!gsbrowser::chrome_hit((float)ev.x, (float)ev.y)) return false;
        gsbrowser::pointer_wheel((float)ev.scroll_steps);
        return true;
    case DxrWindowEvent::Type::PointerLeave:
        gsbrowser::pointer_leave();
        return false;
    default:
        return false;
    }
}

//! The first requestable rendering mode that is (or is not) 3D, or -1.
static int32_t FirstRequestableMode(const AppXrSession& xr, bool want3D) {
    for (uint32_t i = 0; i < xr.renderingModeCount; i++)
        if (xr.renderingModeIsRequestable[i] && xr.renderingModeDisplay3D[i] == want3D) return (int32_t)i;
    return -1;
}

// The DisplayXR 2D/3D keys (displayxr-common mode_keys.h): Ctrl+Shift+3 toggles
// 2D <-> 3D, Ctrl+Shift+2 = 2D, Ctrl+Shift+1 = 3D. Matched on the PHYSICAL key:
// ev.keycode is the X11/xkb keycode (evdev + 8) on both backends, so the top-row
// 1..3 keys are 10..12 on every layout. Bare V no longer switches modes (it shows
// the chord in a toast, below); 0-8 stay the dev keys that reach each sim_display
// mode. Returns true for a chord.
static bool HandleModeKey(const AppXrSession& xr, const DxrWindowEvent& ev) {
    dxr::ModeKeyEvent mk;
    mk.ctrl = (ev.mods & DxrModCtrl) != 0;
    mk.shift = (ev.mods & DxrModShift) != 0;
    mk.alt = (ev.mods & DxrModAlt) != 0;
    mk.meta = (ev.mods & DxrModSuper) != 0;
    if (ev.keycode >= 10 && ev.keycode <= 12) mk.digit = (int)ev.keycode - 9;   // KEY_1..KEY_3
    else return false;
    // A held chord does nothing (ResolveModeKey ignores repeats), nor falls
    // through to the bare digit keys.
    if (ev.repeat) return mk.ctrl && mk.shift;
    // (dxr::ModeKeyAction{} is ModeKeyAction::None: Xlib #defines None here.)
    const dxr::ModeKeyAction a = dxr::ResolveModeKey(mk, /*bareV=*/false);
    if (a == dxr::ModeKeyAction{}) return false;
    const uint32_t cur = xr.currentRenderingMode;
    const bool is3D = cur < xr.renderingModeCount && xr.renderingModeDisplay3D[cur];
    switch (a) {
    case dxr::ModeKeyAction::Toggle:
        // 2D <-> 3D: the chord flips between the first 2D and the first 3D mode.
        g_absoluteModeRequested = is3D ? 0 : (xr.renderingModeCount > 1 ? 1 : 0);
        return true;
    case dxr::ModeKeyAction::To2D: g_absoluteModeRequested = 0; return true;
    case dxr::ModeKeyAction::To3D:
        if (xr.renderingModeCount > 1) g_absoluteModeRequested = 1;
        return true;
    default:
        return false;
    }
}

// Handle the app window's input events (displayxr::linux_window — the same
// stream on X11 and Wayland: X11 keysyms, content-relative pixels).
//
// PARITY NOTE. windows/main.cpp routes every message through displayxr-common's
// UpdateInputState (input_handler.cpp), which is <windows.h>-only and cannot be
// linked here. The bindings below are therefore transcribed from it rather than
// invented, so a key or a drag means the same thing on both legs:
//
//   LMB drag (client area) orbit the scene          input_handler.cpp:98/72
//   LMB drag (header bar)   move the window          WM_NCHITTEST -> HTCAPTION
//   wheel                   zoom, x1.1 per notch     input_handler.cpp:130
//   shift+wheel, +/-        3D strength (ipd)        input_handler.cpp:136, :210
//   V                       cycle rendering mode     input_handler.cpp:252
//   0-8                     jump to that mode        input_handler.cpp:268
//   SPACE                   reset the view           input_handler.cpp:230
//   M                       turntable on/off         input_handler.cpp:201
//   F11                     fullscreen               input_handler.cpp:237
//   ESC / Q                 quit (ESC closes an open chrome sheet first)
//   Ctrl+O                  the Library standalone, else a scene file dialog
//   Ctrl+T                  transparent background   input_handler.cpp (Ctrl+T)
//   Ctrl+Shift+3 / 2 / 1    2D <-> 3D / 2D / 3D      displayxr-common mode_keys.h
//   F1 / ?                  the chrome's shortcuts sheet
//   TAB                     the chrome's info panel
//
// WASD, E / Q and Shift walk while the Scene choice is a walk (RoamStep); they do
// nothing on the other rigs, where Q closes the window.
//
// The Library (while it shows) and the viewer chrome take their share of the
// events first (BrowserWindowEvent / ChromeWindowEvent); what they leave reaches
// the bindings above unchanged.
//
// The header bar, the window drag and F11 are the helper's; the orbit drag is
// incremental and accumulates every Motion event.
static void HandleWindowEvent(AppXrSession& xr, const DxrWindowEvent& ev) {
    TrackWalkKeys(ev);
    if (gsbrowser::showing() && BrowserWindowEvent(ev)) return;
    if (!gsbrowser::showing() && ChromeWindowEvent(ev)) return;
    switch (ev.type) {
    case DxrWindowEvent::Type::KeyDown: {
        MarkUserInput();
        // The 2D/3D chord first, before every bare key (mode_keys.h).
        if (HandleModeKey(xr, ev)) break;
        KeySym sym = (KeySym)ev.keysym;
        const bool ctrl = (ev.mods & DxrModCtrl) != 0;
        if (g_roamActive && !ctrl && WalkKey(ev.keysym)) break;  // walking: Q sinks, Esc closes
            switch (sym) {
            case XK_o: case XK_O:
                // Ctrl+O = open a scene (uniform across demos + platforms, #74).
                // Strict: Ctrl must be held (bare O does nothing). Standalone it
                // shows the Library (Ctrl+O again closes it, BrowserWindowEvent);
                // under a workspace controller, or with the Library off, the
                // zenity dialog.
                if (ctrl && !(IsStandaloneSession(xr) && gsbrowser::request_show())) StartFilePicker();
                break;
            case XK_Tab:
                g_infoVisible = !g_infoVisible;
                break;
            case XK_Escape:
            case XK_q: case XK_Q:
                // Graceful, like the Windows WM_CLOSE path: ask the runtime to
                // end the session and let the state machine drain, rather than
                // dropping the loop from under an in-flight frame. The hard
                // stop is the fallback when there is no running session.
                LOG_INFO("ESC/Q — exiting");
                if (xr.session == XR_NULL_HANDLE || !xr.sessionRunning ||
                    XR_FAILED(xrRequestExitSession(xr.session))) {
                    g_running = false;
                }
                break;
            case XK_F11:
                break; // toggled inside the window helper's pump
            case XK_v: case XK_V:
                // Bare V no longer switches modes: 2D/3D is Ctrl+Shift+3 (mode_keys.h).
                // Say so once per press, as the Windows leg does.
                if ((ev.mods & (DxrModCtrl | DxrModShift | DxrModAlt | DxrModSuper)) == 0)
                    ShowToast("%s", dxr::kModeChordHintUtf8);
                break;
            case XK_t: case XK_T:
                // Ctrl+T = transparent background. Strict: bare T does nothing.
                if (ctrl) ToggleTransparentBackground();
                break;
            case XK_r: case XK_R:
                if (!ctrl) {
                    // Render quality: Full -> Balanced -> Performance. Live, remembered.
                    g_renderQuality = gsNextRenderQuality(g_renderQuality);
                    const std::string path = gsViewerSettingsPath();
                    const bool saved = gsSaveRenderQuality(path, g_renderQuality);
                    LOG_INFO("Render quality: %s (R)%s%s", gsRenderQualityLabel(g_renderQuality),
                             saved ? ", saved to " : ", NOT saved", saved ? path.c_str() : "");
                }
                break;
            case XK_m: case XK_M:
                ToggleTurntable();
                break;
            case XK_space:
                ResetView();
                break;
            // Viewpoints (extras.displayxr.views): PageDown / ] next, PageUp / [
            // previous, Home the opening view, P prints the pose as an entry. Bare
            // keys only; the Library has the keys while it shows (above).
            case XK_Page_Down: case XK_bracketright:
                if (!ctrl) GoToView(g_views.nav.NextIndex(), "key");
                break;
            case XK_Page_Up: case XK_bracketleft:
                if (!ctrl) GoToView(g_views.nav.PrevIndex(), "key");
                break;
            case XK_Home:
                if (!ctrl) GoToView(g_views.nav.HomeIndex(), "key");
                break;
            case XK_p: case XK_P:
                if (!ctrl) PrintViewEntry();
                break;
            case XK_minus: case XK_KP_Subtract:
                AdjustDepth(-0.1f);
                break;
            case XK_equal: case XK_plus: case XK_KP_Add:
                AdjustDepth(+0.1f);
                break;
            case XK_0: case XK_1: case XK_2: case XK_3: case XK_4:
            case XK_5: case XK_6: case XK_7: case XK_8: {
                const int32_t want = (int32_t)(sym - XK_0);
                // Mode 0 is always legal (2D); the rest only if enumerated.
                if (want == 0 || (uint32_t)want < xr.renderingModeCount) {
                    g_absoluteModeRequested = want;
                } else {
                    LOG_WARN("mode %d not advertised by this display (%u modes)",
                             want, xr.renderingModeCount);
                }
                break;
            }
            default: break;
            }
        break;
    }

    case DxrWindowEvent::Type::Scroll: {
        MarkUserInput();
        // x1.1 per notch, multiplicative, matching WM_MOUSEWHEEL's `factor`.
        const int n = ev.scroll_steps;
        for (int i = 0; i < (n > 0 ? n : -n); i++) {
            const float factor = (n > 0) ? 1.1f : (1.0f / 1.1f);
            if (g_roamActive) {
                g_roamGrow /= factor;  // walking, the wheel changes how tall the user is
            } else if ((ev.mods & DxrModShift) != 0) {
                // Shift+wheel drives the 3D-effect strength, in lockstep with
                // the +/- keys (input_handler.cpp:136).
                float v = g_steadyIpd * factor;
                if (v < 0.0f) v = 0.0f;
                if (v > 1.0f) v = 1.0f;
                g_steadyIpd = v;
            } else {
                float z = g_scaleFactor * factor;
                if (z < 0.1f) z = 0.1f;
                if (z > 10.0f) z = 10.0f;
                g_scaleFactor = z;
            }
        }
        break;
    }

    case DxrWindowEvent::Type::ButtonDown:
        MarkUserInput();
        if (ev.button != 1) break;
        // Scene orbit (a press on the header bar never reaches here — it is
        // the window drag). Both rigs: the camera rig turns the SCENE about
        // the pivot, the display rig turns the display about the subject, but
        // a left-drag rotates the thing you are looking at on either.
        g_camDragging = true;
        g_dispDragging = true;
        g_camDragLastX = ev.x;
        g_camDragLastY = ev.y;
        g_dispDragLastX = ev.x;
        g_dispDragLastY = ev.y;
        break;

    case DxrWindowEvent::Type::ButtonUp:
        if (ev.button != 1) break;
        g_camDragging = false;
        g_dispDragging = false;
        break;

    case DxrWindowEvent::Type::Motion:
            if (!g_cursorAdopt.scripted() && xr.xWinW > 0 && xr.xWinH > 0) {
                // Over the chrome: the OS cursor, no depth cursor (it would sit
                // in the scene behind a flat button).
                if (gsbrowser::chrome_hit((float)ev.x, (float)ev.y))
                    g_cursor.setPointerUV(-1.0f, -1.0f);
                else
                    g_cursor.setPointerUV((float)ev.x / (float)xr.xWinW, (float)ev.y / (float)xr.xWinH);
            }
            if (g_camDragging && !g_roamActive && g_cameraRigActive && g_camRig.valid) {
                MarkUserInput();
                // Gain is per canvas FRACTION (GsOrbitFromDrag's contract), so a
                // full-width drag reaches the comfort cone and no further,
                // whatever the window size. Turntable sign and the cone are the
                // shared helper's — not re-derived here.
                const float vw = (xr.xWinW > 1u) ? (float)xr.xWinW : 1.0f;
                const float vh = (xr.xWinH > 1u) ? (float)xr.xWinH : 1.0f;
                const float dx = (float)(ev.x - g_camDragLastX) / vw;
                // X11 y grows DOWN; macOS deltaY grows up. Negate so a drag in
                // the same physical direction orbits the same way on both.
                const float dy = -(float)(ev.y - g_camDragLastY) / vh;
                g_camDragLastX = ev.x;
                g_camDragLastY = ev.y;
                const GsOrbit d = GsOrbitFromDrag(dx, dy);
                g_camOrbitYaw += d.yaw;
                g_camOrbitPitch += d.pitch;
                g_camRig.ClampOrbit(g_camOrbitYaw, g_camOrbitPitch);
            } else if (g_dispDragging) {
                MarkUserInput();
                // Walking, this is the look. Display rig — transcribed verbatim from input_handler.cpp:72-89,
                // including the things that look arbitrary:
                //   * 0.005 rad PER CLIENT PIXEL on both axes, with no window-size
                //     or DPI normalisation (unlike the camera rig, whose gain is
                //     per canvas fraction because its cone is absolute).
                //   * BOTH signs negative — camera-orbit convention, the scene
                //     appears to move opposite the finger. Note this is the
                //     opposite sense from the camera rig's turntable above, which
                //     is deliberate on Windows too.
                //   * pitch clamped to +-1.4 rad (80.21 deg), or level with the ground
                //     of a scene that has one (OrbitPitch); yaw unclamped and never
                //     wrapped.
                // Incremental, with the anchor rewritten every motion event.
                const int dx = ev.x - g_dispDragLastX;
                const int dy = ev.y - g_dispDragLastY;
                g_dispDragLastX = ev.x;
                g_dispDragLastY = ev.y;
                g_dispOrbitYaw -= (float)dx * 0.005f;
                g_dispOrbitPitch -= (float)dy * 0.005f;
                g_dispOrbitPitch = OrbitPitch(1.4f).clamp(g_dispOrbitPitch);
            }
            break;

    case DxrWindowEvent::Type::PointerLeave:
        if (!g_cursorAdopt.scripted()) g_cursor.clearPointerUV();   // off the canvas: no hint
        break;

    case DxrWindowEvent::Type::Resize:
        // The CONTENT size (the bound window/surface, header bar excluded).
        xr.xWinW = ev.width;
        xr.xWinH = ev.height;
        g_windowW = xr.xWinW;
        g_windowH = xr.xWinH;
        g_weaveSnap.set_extent(ev.width, ev.height);
        break;

    default: break;
    }
}

//! Drain the window once per frame (both backends).
static void PumpWindow(AppXrSession& xr) {
    if (!xr.hasAppWindow) return;
    bool running = true;
    g_window.pump_events([&xr](const DxrWindowEvent& ev) { HandleWindowEvent(xr, ev); }, &running);
    if (!running) {
        LOG_INFO("Window closed — exiting");
        g_running = false;
    }
}

// ============================================================================
// The viewer chrome's state and presses (3dgs_common/browser/browser_hud.h)
// ============================================================================

//! The HUD's UI scale (= the chrome's px per dp): DXR_GS_UI_SCALE, else the
//! panel's density in quarter steps from 110 dpi, 1..3 (the Model Viewer's rule).
static float ChromeUiScale(const AppXrSession& xr) {
    if (const char* e = getenv("DXR_GS_UI_SCALE"); e && atof(e) > 0.0) return (float)atof(e);
    if (xr.displayPixelWidth > 0 && xr.displayWidthM > 0.0f) {
        const double dpi = (double)xr.displayPixelWidth / ((double)xr.displayWidthM / 0.0254);
        const double q = std::floor(dpi / 110.0 * 4.0 + 0.5) / 4.0;
        return (float)std::min(3.0, std::max(1.0, q));
    }
    return 1.0f;
}

static gsbrowser::ViewerState BuildViewerState(const AppXrSession& xr, uint32_t hudW, uint32_t hudH) {
    gsbrowser::ViewerState v;
    v.title = g_gsRenderer.hasScene() ? g_loadedFileName : std::string();  // none while a load replaces it
    v.library = IsStandaloneSession(xr) && gsbrowser::available();
    bool any3D = false, requestable3D = false;
    for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
        if (!xr.renderingModeDisplay3D[i]) continue;
        any3D = true;
        if (xr.renderingModeIsRequestable[i]) requestable3D = true;
    }
    const uint32_t cur = xr.currentRenderingMode;
    v.have3D = any3D;
    v.mode_locked = !requestable3D;  // a workspace controller owns the mode
    v.is3D = cur < xr.renderingModeCount && xr.renderingModeDisplay3D[cur];
    v.mode_busy = g_modeSwitch.active();
    const bool camRig = g_cameraRigActive && g_camRig.valid;
    v.auto_rotate_available = !camRig && !g_photoScene;  // no turntable on a photo scene, on either rig
    v.auto_rotate = g_animateEnabled && v.auto_rotate_available;
    v.rig_available = g_sceneRigAvailable && g_gsRenderer.hasScene();
    v.scene_rig = camRig;
    v.roam_rig = v.rig_available && g_gsRenderer.sceneMeasurements().walk != nullptr;
    v.see_through_available = g_transparentCapable;
    v.see_through = g_transparentBg;
    char depth[16];
    snprintf(depth, sizeof(depth), "%d%%", (int)(g_steadyIpd * 100.0f + 0.5f));
    v.depth = depth;
    v.depth_down = g_steadyIpd > 0.105f;  // AdjustDepth's range
    v.depth_up = g_steadyIpd < 0.995f;
    v.info = g_infoVisible;
    if (g_infoVisible) {
        char line[320];
        if (g_gsRenderer.hasScene())
            snprintf(line, sizeof(line), "Scene: %s (%u gaussians)", g_loadedFileName.c_str(),
                     g_gsRenderer.gaussianCount());
        else
            snprintf(line, sizeof(line), "No scene loaded (Ctrl+O)");
        v.info_lines.push_back(line);
        snprintf(line, sizeof(line), "Mode: %u of %u (%s, %u view%s)", cur, xr.renderingModeCount,
                 v.is3D ? "3D" : "2D", cur < xr.renderingModeCount ? xr.renderingModeViewCounts[cur] : 1u,
                 (cur < xr.renderingModeCount && xr.renderingModeViewCounts[cur] == 1) ? "" : "s");
        v.info_lines.push_back(line);
        snprintf(line, sizeof(line), "Rig: %s  Depth: %.0f%%  Zoom: %.2fx", camRig ? "camera (Scene)" : "display (Object)",
                 g_steadyIpd * 100.0f, g_scaleFactor);
        v.info_lines.push_back(line);
        snprintf(line, sizeof(line), "Window: %ux%u  Display: %.3f x %.3f m", hudW, hudH, xr.displayWidthM,
                 xr.displayHeightM);
        v.info_lines.push_back(line);
        snprintf(line, sizeof(line), "System: %s", xr.systemName);
        v.info_lines.push_back(line);
        // A photo-lifted scene: what its file says about the camera.
        if (g_gsRenderer.hasScene())
            for (const std::string& l : GsCaptureInfoLines(g_gsRenderer.sceneCamera())) v.info_lines.push_back(l);
    }
    v.views = g_views.nav.Names();
    v.view_rigs = g_views.rigLabels;
    v.view_current = g_views.nav.Current();
    v.view_detail = g_views.nav.Detail();
    v.view_rig_now = GsRigLabel(camRig ? GsRigKind::Camera : GsRigKind::Display);
    v.toast = g_toastText;
    v.toast_alpha = ToastAlpha();
    // A scene is loading: the wait animation in place of the old scene. See-through draws no
    // HUD, so there the old scene stays until the new one is in.
    v.loading = g_loads.UpdateWait(g_gsRenderer, gsbrowser::available() && !g_transparentBg);
    return v;
}

static void HandleViewerPress(const AppXrSession& xr, const gsbrowser::ViewerPress& p) {
    MarkUserInput();
    switch (p.action) {
    case gsbrowser::ViewerAction::Back:
        if (!gsbrowser::request_show()) StartFilePicker();
        break;
    case gsbrowser::ViewerAction::Open:
        // Standalone the Library has "Other files..."; Open goes to the files directly.
        StartFilePicker();
        break;
    case gsbrowser::ViewerAction::Mode2D:
    case gsbrowser::ViewerAction::Mode3D: {
        // The same request Ctrl+Shift+2 / +1 raise, so the dxr::ModeSwitch glide runs.
        const int32_t m = FirstRequestableMode(xr, p.action == gsbrowser::ViewerAction::Mode3D);
        if (m >= 0) g_absoluteModeRequested = m;
        break;
    }
    case gsbrowser::ViewerAction::AutoRotate: ToggleTurntable(); break;
    case gsbrowser::ViewerAction::Reset: ResetView(); break;
    case gsbrowser::ViewerAction::Rig: SwitchRig(p.option == 1); break;
    case gsbrowser::ViewerAction::Viewpoint: GoToView(p.option, "dock"); break;
    case gsbrowser::ViewerAction::SeeThrough: ToggleTransparentBackground(); break;
    case gsbrowser::ViewerAction::DepthDown: AdjustDepth(-0.1f); break;
    case gsbrowser::ViewerAction::DepthUp: AdjustDepth(+0.1f); break;
    case gsbrowser::ViewerAction::Hands: break;  // no hand tracking on this leg
    case gsbrowser::ViewerAction::Info: g_infoVisible = !g_infoVisible; break;
    }
}

// ============================================================================
// main
// ============================================================================

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    signal(SIGINT, SignalHandler);
    signal(SIGTERM, SignalHandler);

    LOG_INFO("=== DXR Splat Viewer (Vulkan, Linux) ===");

    // Command line. The shared grammar is displayxr-common's launch-args parser
    // — the same one the Windows and macOS arms use, so `--vh=`, `--src=` and a
    // positional path mean exactly what they mean there rather than growing a
    // third per-platform implementation. The rig flags are a second pass over
    // the same argv (GsParseRigFlags leaves tokens it does not own alone, and
    // the launch parser only WARNS about tokens it does not know), so neither
    // parser has to learn the other's vocabulary.
    std::string cliScenePath;
    // Window platform: --platform=x11|wayland|auto (default auto, a capability
    // probe). Taken out of the argument list before the launch parser, which
    // would otherwise warn about it or take `--platform x11`'s value for a
    // scene path.
    DxrWindowBackend requestedBackend = DxrWindowBackend::Auto;
    {
        std::vector<std::string> args;
        for (int i = 1; i < argc; i++)
            if (argv[i]) args.emplace_back(argv[i]);
        {
            std::string err;
            if (!DxrLinuxWindow::take_platform_args(&args, &requestedBackend, &err)) {
                LOG_ERROR("%s", err.c_str());
                return 1;
            }
        }
        g_launch = dxr::ParseLaunchArgs(args);
        // The shared parser meets this viewer's own flags and says so; that is
        // not a problem worth a WARN, because they ARE handled — just by the
        // second pass below. See GsIsOwnFlagWarning.
        for (const std::string& w : g_launch.warnings)
            if (!GsIsOwnFlagWarning(w)) LOG_WARN("launch: %s", w.c_str());
        for (const std::string& e : g_launch.errors)   LOG_ERROR("launch: %s", e.c_str());
        // A local `--src=` and the legacy positional both name a scene; the
        // explicit flag wins. A URL src is a Windows-only capability (no
        // download cache on this arm) — name it rather than silently ignoring it.
        if (g_launch.srcKind == dxr::LaunchSrcKind::LocalPath && !g_launch.src.empty())
            cliScenePath = g_launch.src;
        else if (!g_launch.positionalPath.empty())
            cliScenePath = g_launch.positionalPath;
        // --transparent: start in transparent mode (Windows parity:
        // g_transparentBg = g_launch.transparent).
        if (g_launch.transparent) {
            g_transparentBg = true;
            LOG_INFO("launch: --transparent");
        }
        // --src URL: fetched once the window exists (StartUrlFetch, main()).
        // --pose / --margin / --vh: statements about how the ASSET is framed,
        // folded into every framing (ApplyAutoFitForLoadedScene) as on Windows.
        // --rect is placed in CreateAppWindow.
        if (g_launch.hasPose) {
            g_posePinned = true;
            LOG_INFO("launch: --pose yaw=%.1fdeg pitch=%.1fdeg zoom=%.3f (page convention)",
                     g_launch.poseYawDeg, g_launch.posePitchDeg, g_launch.poseZoom);
        }
        if (g_launch.hasMargin) LOG_INFO("launch: --margin=%.3f", g_launch.margin);
        if (g_launch.hasVh) LOG_INFO("launch: --vh=%.3f m", g_launch.vh);

        std::vector<std::string> rigWarn;
        GsParseRigFlags(argc, argv, g_rigFlags, &rigWarn);
        g_cliRigFlags = g_rigFlags;  // restored on every load (the chrome's rig switch edits g_rigFlags)
        for (const std::string& w : rigWarn) LOG_WARN("rig: %s", w.c_str());
    }

    AppXrSession xr = {};
    // Pre-session SIM_DISPLAY_OUTPUT pin. This is the only way an agent can
    // select a rendering mode headlessly (V and the number keys need a human),
    // so it takes PRECEDENCE over the adoption below rather than being a mere
    // fallback. sim_display's enumerated mode table is
    // [0]=2D [1]=Anaglyph [2]=Cropped SBS [3]=Squeezed SBS [4]=Quad; `quad`,
    // `2d`/`passthrough` and `squeezed` were all missing from this map, so the
    // 4-view and 1-view atlases — the two counts that most need exercising —
    // could not be selected at all: the app stomped the display back to
    // Anaglyph a frame after it booted into them.
    int32_t envPinnedMode = -1;
    { const char* mode = getenv("SIM_DISPLAY_OUTPUT");
      if (mode) {
          if (strcmp(mode, "2d") == 0 ||
              strcmp(mode, "passthrough") == 0) envPinnedMode = 0;
          else if (strcmp(mode, "anaglyph") == 0) envPinnedMode = 1;
          else if (strcmp(mode, "sbs") == 0) envPinnedMode = 2;
          else if (strcmp(mode, "squeezed") == 0 ||
                   strcmp(mode, "squeezed_sbs") == 0) envPinnedMode = 3;
          else if (strcmp(mode, "quad") == 0) envPinnedMode = 4;
          // "blend" is a sim_display DP pipeline, not an enumerated rendering
          // mode; left on the historical 3 as there is no index that names it.
          else if (strcmp(mode, "blend") == 0) envPinnedMode = 3;
          else envPinnedMode = 1; // unrecognised -> the first 3D mode
          xr.currentRenderingMode = (uint32_t)envPinnedMode;
      } }

    // `--mode=` wins over the env var, and — like it — over ADOPTION: it is the
    // most explicit statement of intent there is, a per-launch request typed by
    // whoever started the process, and it is what makes a rest view
    // reproducible from a script (mode 0 is the 2D passthrough, so a capture of
    // it is one view rather than a composite the DP has already mixed).
    //
    // It therefore has to set `envPinnedMode`, not just currentRenderingMode:
    // that variable is what gates the adoption below, so writing only the mode
    // would let the runtime's active mode overwrite the flag a few lines later.
    if (g_rigFlags.hasMode) {
        envPinnedMode = g_rigFlags.mode;
        xr.currentRenderingMode = (uint32_t)g_rigFlags.mode;
        LOG_INFO("Initial rendering mode from --mode=%d", g_rigFlags.mode);
    }

    if (!InitializeOpenXR(xr, requestedBackend)) { LOG_ERROR("OpenXR init failed"); return 1; }
    g_chromeDpScale = ChromeUiScale(xr);  // the chrome's px per dp (the HUD and the safe-area fit)

    // Handle app: own a window on the 3D panel — X11 or Wayland, whichever the
    // probe chose (display_info queried in InitializeOpenXR gives the panel
    // rect). Falls back to hosted-NULL when no window system answers (also
    // the CI-safe path — CI never runs this).
    CreateAppWindow(xr);
    if (!xr.hasAppWindow) {
        // hosted-NULL: the runtime's own window is opaque — no Ctrl+T.
        g_transparentCapable = false;
        g_transparentBg = false;
    }

    if (!GetVulkanGraphicsRequirements(xr)) { CleanupOpenXR(xr); return 1; }

    VkInstance vkInstance = VK_NULL_HANDLE;
    if (!CreateVulkanInstance(xr, vkInstance)) { CleanupOpenXR(xr); return 1; }

    VkPhysicalDevice physDevice = VK_NULL_HANDLE;
    if (!GetVulkanPhysicalDevice(xr, vkInstance, physDevice)) {
        vkDestroyInstance(vkInstance, nullptr); CleanupOpenXR(xr); return 1; }

    std::vector<const char*> devExts;
    std::vector<std::string> extStorage;
    if (!GetVulkanDeviceExtensions(xr, devExts, extStorage)) {
        vkDestroyInstance(vkInstance, nullptr); CleanupOpenXR(xr); return 1; }

    uint32_t queueFamilyIndex = 0;
    if (!FindGraphicsQueueFamily(physDevice, queueFamilyIndex)) {
        vkDestroyInstance(vkInstance, nullptr); CleanupOpenXR(xr); return 1; }

    VkDevice vkDevice = VK_NULL_HANDLE;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    if (!CreateVulkanDevice(physDevice, queueFamilyIndex, devExts, vkDevice, graphicsQueue)) {
        vkDestroyInstance(vkInstance, nullptr); CleanupOpenXR(xr); return 1; }

    if (!CreateSession(xr, vkInstance, physDevice, vkDevice, queueFamilyIndex)) {
        vkDestroyDevice(vkDevice, nullptr); vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr); return 1; }

    // Resolve the drag-time phase snap. Optional by construction: the entry
    // point is young (runtime #1588) and a display processor with no lattice
    // snap answers with the target unchanged anyway, so an absent pointer is
    // logged once and the drag is merely unsnapped. It is resolved AFTER
    // xrCreateSession because it is a per-session query.
    if (xr.hasAppWindow) {
        g_weaveSnap.attach(xr.hasWeaveExt ? xr.instance : XR_NULL_HANDLE, xr.session, xr.xWinW, xr.xWinH);
        g_window.set_snap_provider(&DxrWeaveSnap::callback, &g_weaveSnap);
        LOG_INFO("xrWeaveSnapWindowRectDXR: %s — a window drag %s",
                 g_weaveSnap.available() ? "RESOLVED" : "unavailable on this runtime",
                 g_weaveSnap.available() ? "will be phase-snapped by the display processor"
                                         : "lands on the raw pointer position (identity snap)");
    }

    // Settle the STARTUP rendering mode here. Same precedence as the macOS leg:
    // an explicit SIM_DISPLAY_OUTPUT / --mode pin wins, else the runtime's
    // active 3D mode, else the app default (mode 1). Everything downstream —
    // tile grid, view count, view scale — keys off xr.currentRenderingMode, and
    // CreateSwapchains below sizes the atlas worst-case across all modes, so a
    // 4-view Quad fits.
    //
    // Unlike before, this is the STARTUP mode rather than the only one: the
    // Ctrl+Shift+3/2/1 chord and '0'-'8' now drive xrRequestDisplayRenderingModeDXR through the shared
    // ModeSwitch sequencer (see the render loop). The old per-frame re-assert
    // that made an external mode change impossible is still gone — the app
    // issues a request only when the user asks for one.
    if (envPinnedMode >= 0) {
        if (xr.renderingModeCount > 0 && (uint32_t)envPinnedMode >= xr.renderingModeCount) {
            LOG_WARN("%s selects mode %d but the display has only %u mode(s) "
                     "— falling back to mode 0",
                     g_rigFlags.hasMode ? "--mode" : "SIM_DISPLAY_OUTPUT",
                     envPinnedMode, xr.renderingModeCount);
            xr.currentRenderingMode = 0;
        } else {
            xr.currentRenderingMode = (uint32_t)envPinnedMode;
        }
    } else if (xr.activeRenderingMode >= 0) {
        xr.currentRenderingMode = (uint32_t)xr.activeRenderingMode;
    }
    LOG_INFO("Startup rendering mode: %u (%s)", xr.currentRenderingMode,
             g_rigFlags.hasMode ? "--mode"
                                : envPinnedMode >= 0 ? "SIM_DISPLAY_OUTPUT"
                                : (xr.activeRenderingMode >= 0 ? "adopted from runtime"
                                                               : "app default"));

    if (!CreateSpaces(xr) || !CreateSwapchains(xr)) {
        CleanupOpenXR(xr); vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr); return 1; }

    std::vector<XrSwapchainImageVulkanKHR> swapchainImages;
    { uint32_t count = xr.swapchain.imageCount;
      swapchainImages.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
      xrEnumerateSwapchainImages(xr.swapchain.swapchain, count, &count,
          (XrSwapchainImageBaseHeader*)swapchainImages.data()); }

    {
        std::string qSource;
        g_renderQuality = gsStartupRenderQuality(qSource);
        g_gsRenderer.setRenderQuality(g_renderQuality);
        LOG_INFO("Render quality: %s (from %s; R cycles it)", gsRenderQualityLabel(g_renderQuality),
                 qSource.c_str());
        if (g_qualityCycler.initFromEnv())
            LOG_INFO("DXR_GS_QUALITY_CYCLE_S=%.1f: stepping the render quality on a timer",
                     g_qualityCycler.periodS);
    }
    if (!g_gsRenderer.init(vkInstance, physDevice, vkDevice, graphicsQueue, queueFamilyIndex,
                           xr.swapchain.width, xr.swapchain.height))
        LOG_WARN("3DGS renderer init failed");
    // Depth-aware cursor: every load from here on also builds the splat ray
    // cast (on a worker). Off when the extension is absent / opted out.
    g_gsRenderer.setCursorRayCast(xr.cursorDepthSpecVersion > 0);
    // The session is transparent-capable, so opaque frames must write alpha 1
    // everywhere (the graphics renderer otherwise emits coverage alpha).
    g_gsRenderer.setHonorTransparentBg(true);
    // The swapchain was created with XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT (#143).
    g_gsRenderer.setSwapchainMutableFormat(true);
    // The Library's picture of a user scene (gs_thumbnail.h): written off this thread, the
    // cache kept to its limit, and the Library told so it can show it.
    {
        const char* thumbWhy = "";
        g_thumb.setEnabled(GsThumbnailsEnabledFromEnv(&thumbWhy));
        if (g_thumb.enabled() && g_thumb.init(physDevice, vkDevice, graphicsQueue, queueFamilyIndex,
                                              (VkFormat)xr.swapchain.format, xr.swapchain.width,
                                              xr.swapchain.height)) {
            g_thumb.setOnWritten([](bool ok, const std::string& path) {
                if (!ok) return;
                const size_t slash = path.find_last_of('/');
                dxr::library::TrimThumbnailCache(slash == std::string::npos ? std::string() : path.substr(0, slash));
                gsbrowser::thumbnails_changed();
                LOG_INFO("Thumbnail written: %s", path.c_str());
            });
            LOG_INFO("Thumbnails on (%s)", thumbWhy);
        } else {
            LOG_INFO("Thumbnails off (%s)", thumbWhy);
        }
    }

    // Tile basis: the app window when we own one (window × scaleXY, #729-style);
    // else the full panel (hosted-NULL renders display-sized).
    if (xr.xWinW > 0 && xr.xWinH > 0) {
        g_windowW = xr.xWinW;
        g_windowH = xr.xWinH;
    } else {
        if (xr.displayPixelWidth > 0) g_windowW = xr.displayPixelWidth;
        if (xr.displayPixelHeight > 0) g_windowH = xr.displayPixelHeight;
    }

    // The Library + the viewer chrome (non-fatal: without them Ctrl+O is the
    // zenity dialog and the window carries no controls). Made on its first show,
    // at the window's size; lists on its own thread. Only with an app window:
    // hosted-NULL has no input to drive it. Brought up BEFORE the first load so
    // that load's fit already runs clear of the chrome.
    // DXR_GS_BROWSER=0 turns it off; =open shows it at start; =scene never.
    const char* browserEnv = getenv("DXR_GS_BROWSER");
    if (!xr.hasAppWindow) {
        LOG_INFO("Library off: no app window (hosted-NULL)");
    } else if (browserEnv != nullptr && browserEnv[0] == '0') {
        LOG_INFO("Library off (DXR_GS_BROWSER=0)");
    } else {
        g_places.Init(ExecutableDir());  // the samples + thumbs/ sit beside the binary
        g_depthMemory.load(g_places.Dir());
        g_steadyIpd = g_depthMemory.get();
        gsbrowser::HudInit bi;
        bi.session = xr.session;
        bi.instance = vkInstance;
        bi.physical_device = physDevice;
        bi.device = vkDevice;
        bi.queue = graphicsQueue;
        bi.queue_family = queueFamilyIndex;
        bi.ui_scale = g_chromeDpScale;
        bi.io = std::make_shared<gsbrowser::FileSplatIo>();
        bi.catalog = [](std::vector<gsbrowser::SplatEntry>& e, std::vector<dxr::browser::Source>& src) {
            g_places.List(e, src);
        };
        bi.async = true;
        bi.places = &g_places;
        // The Library is the home screen: a standalone launch that named no scene
        // (no path, no --src) opens on it; the bundled sample still loads behind
        // it, so Back shows a scene at once.
        const bool namedScene = !cliScenePath.empty() || g_launch.srcKind == dxr::LaunchSrcKind::Url;
        const bool home = browserEnv != nullptr ? strcmp(browserEnv, "open") == 0
                                                : (IsStandaloneSession(xr) && !namedScene);
        if (gsbrowser::hud_init(bi) && home) gsbrowser::request_show();
    }

    // --src=<url>: the download replaces the bundled scene. Nothing is
    // auto-loaded meanwhile — flashing the butterfly first would show a scene
    // the caller never asked for (Windows g_suppressBundledAutoLoad).
    if (g_launch.srcKind == dxr::LaunchSrcKind::Url) {
        LOG_INFO("Bundled auto-load skipped: the launch named its own asset");
        StartUrlFetch(g_launch.src, g_launch.maxBytes, g_launch.noCache);
    } else
    // Auto-load bundled butterfly.spz (copied next to the exe by CMake).
    { std::string scene = ExecutableDir() + "/butterfly.spz";
      if (!cliScenePath.empty()) scene = cliScenePath;
      // A scene named on the command line goes to Recent; the bundled sample is
      // already in Samples.
      // In the background, like every load; framed once it is on screen.
      LoadScenePath(scene, std::string(), /*recent=*/!cliScenePath.empty(), [](const std::string& p) {
#if defined(GS_RENDERER_COMPUTE)
          // Debug-scene fallback exists only on the compute renderer (GsRenderer).
          LOG_WARN("No scene at %s — loading debug splat", p.c_str());
          if (!g_gsRenderer.hasScene()) g_gsRenderer.loadDebugScene(0.0f, 0.0f, 0.0f, 0.1f);
#else
          // Graphics renderer (GsAdrenoRenderer, the Linux default) has no
          // loadDebugScene — it renders from a loaded .spz/.ply only.
          LOG_ERROR("No scene at %s and the graphics renderer has no debug-scene "
                    "fallback — pass a .spz/.ply path or bundle butterfly.spz", p.c_str());
#endif
      }); }

    g_cursorAdopt.setup(g_cursor, g_gsRenderer.rayCaster(), xr.cursorDepthSpecVersion);
    g_cursor.onDepthCursorShownChanged([](bool shown) {
        g_window.set_cursor(shown ? DxrCursor::Hidden : DxrCursor::Default);
    });

    LOG_INFO("=== Entering main loop ===");
    LOG_INFO("  mouse: drag = orbit | wheel = zoom | shift+wheel = 3D strength");
    LOG_INFO("  keys:  Ctrl+Shift+3/2/1 = 2D<->3D / 2D / 3D | 0-8 = pick mode");
    LOG_INFO("         M = turntable | SPACE = reset | +/- = 3D strength | F11 = fullscreen");
    LOG_INFO("         Ctrl+O = Library / open | Ctrl+T = transparent | TAB = info | F1 = help | ESC/Q = quit");

    auto lastTime = std::chrono::high_resolution_clock::now();
    // Seed the idle clock so the turntable starts 10 s after launch rather
    // than on frame 1 — the same shape as Windows, where lastInputTimeSec is
    // stamped by the startup pose application. (Not MarkUserInput: that is a
    // real input, and would release the --pose hold before anyone touched it.)
    g_lastInputTimeSec = NowSec();

    while (g_running && !xr.exitRequested) {
        PollEvents(xr);
        PumpWindow(xr);    // input; the helper runs the header bar, the drag and F11
        PollFilePicker();  // async zenity result → loadScene
        PollSrcFetch();    // a finished --src download → loadScene
        // The Library: what the user picked, and the mode borrow (the page
        // shows flat, or in 3D with its grid switch on; the mode in force before
        // is handed back on close).
        {
            std::string pick;
            if (gsbrowser::take_pick(pick)) {
                if (SceneFileReadable(pick)) {
                    LoadScenePath(pick, std::string(), /*recent=*/true);
                } else {
                    // A Recent entry (or a folder's file) that is gone: it leaves Recent, and
                    // the Library comes back saying so instead of closing on nothing.
                    LOG_WARN("Library pick cannot be read: %s", pick.c_str());
                    gsbrowser::forget_recent(pick);
                    gsbrowser::show_notice("Could not open " + BaseName(pick));
                    gsbrowser::request_show();
                }
            }
            if (gsbrowser::take_other_files()) StartFilePicker();
            if (gsbrowser::take_add_folder()) StartFilePicker(/*folder=*/true);
            gsbrowser::update_mode_borrow(xr.currentRenderingMode, FirstRequestableMode(xr, false),
                                          FirstRequestableMode(xr, true),
                                          [](uint32_t mode) { g_absoluteModeRequested = (int32_t)mode; });
            static bool s_browserHeldCursor = false;  // the Library parked the depth cursor
            if (gsbrowser::showing()) {
                if (!g_cursorAdopt.scripted()) g_cursor.setPointerUV(-1.0f, -1.0f);  // the OS cursor
                s_browserHeldCursor = true;
            } else if (s_browserHeldCursor) {
                s_browserHeldCursor = false;
                if (!g_cursorAdopt.scripted()) g_cursor.clearPointerUV();  // the window's pointer again
            }
        }
        RefitForContent(); // the content aspect changed -> re-derive the framed vHeight
        // This frame's base virtual display height: the scene's fit (the
        // render path divides it by g_scaleFactor for the wheel zoom).
        const float virtualDisplayHeight = g_fitValid ? g_fitVHeight : kFallbackVirtualDisplayHeightM;

        // NOTE: this used to re-assert the app's own rendering mode HERE, every
        // frame, for as long as the session ran — so nothing outside the process
        // could ever change the mode and SIM_DISPLAY_OUTPUT=quad was undone a
        // frame after it took effect. The mode is now settled once after
        // xrCreateSession (adopted from the runtime, or pinned by
        // SIM_DISPLAY_OUTPUT) and this leg issues no request at all.

        if (!xr.sessionRunning) {
            struct timespec ts = {0, 10 * 1000 * 1000}; nanosleep(&ts, nullptr);
            continue;
        }

        auto now = std::chrono::high_resolution_clock::now();
        {
            std::string line;
            if (g_qualityCycler.tick(std::chrono::duration<double>(now.time_since_epoch()).count(),
                                     g_renderQuality, line))
                LOG_INFO("%s", line.c_str());
        }
        float dt = std::chrono::duration<float>(now - lastTime).count();
        lastTime = now;
        // The move between viewpoints: a camera-rig move unwinds the scene orbit
        // it started from.
        g_views.Tick(dt, g_cameraRigActive && g_camRig.valid, g_camOrbitYaw, g_camOrbitPitch);
        if (g_roamActive) {
            RoamStep(g_roamReset, dt);
            g_roamReset = false;
        }
        // Never on the camera rig: a photo-lifted cloud has no support more than
        // ~15 deg off the capture axis, so a turntable shows floaters rather
        // than parallax — and the rest view has to stay the photograph.
        //
        // Also never WHILE THE USER IS DRAGGING, and only while the 'M' toggle
        // is on. An auto-advancing yaw fights a drag: the scene would keep
        // creeping out from under the pointer. Windows solves the same problem
        // with an idle timer on InputState.lastInputTimeSec; the toggle is the
        // same contract in a form this leg can honour without a HUD.
        // input_handler.cpp:460-470: the turntable only runs after the user has
        // been idle for more than 10 s, and every input resets the clock. That
        // is what lets an auto-orbit coexist with a drag instead of fighting
        // it. Rate and sign are the shared handler's: +18 deg/s, which is the
        // OPPOSITE sense from a rightward display-rig drag (also true on
        // Windows).
        // Held too (Windows AutoOrbitSuppressed): on the launch --pose until the
        // first input, and while the background is transparent — a floating
        // object that spins by itself reads as a glitch. Linux has no
        // workspace shell, so every session is standalone. The idle clock is
        // held at "now" so the countdown restarts when the hold lifts. And while the
        // scene is hidden for a load (gs_load_wait.h).
        g_animationActive = false;
        if (g_openingPoseHeld || g_transparentBg || g_gsRenderer.sceneHidden()) {
            g_lastInputTimeSec = NowSec();
        } else if (!g_cameraRigActive && !g_photoScene && g_animateEnabled && g_lastInputTimeSec > 0.0) {
            const double idleFor = NowSec() - g_lastInputTimeSec;
            g_animationActive = (idleFor > 10.0);
            if (g_animationActive)
                g_dispOrbitYaw += (6.2831853f / 20.0f) * dt;   // one revolution / 20 s
        }

        // ── 2D/3D mode switching (Ctrl+Shift+3/2/1, '0'-'8') ─────────────────
        // Turn a key press into a ModeSwitch request, then advance the ramp.
        // The sequencer owns the asymmetry (3D->2D flattens BEFORE switching,
        // 2D->3D switches first and eases up) and hands back the ipdFactor to
        // submit this frame plus the frame on which to fire the runtime call.
        if (xr.renderingModeCount > 0 && xr.pfnRequestDisplayRenderingModeEXT != nullptr) {
            const uint32_t cur = xr.currentRenderingMode < xr.renderingModeCount
                                     ? xr.currentRenderingMode : 0u;
            g_depthMemory.set(g_steadyIpd);  // the keys, the wheel or the stepper: kept
            const int32_t want = g_absoluteModeRequested;
            g_absoluteModeRequested = -1;

            if (want >= 0 && (uint32_t)want < xr.renderingModeCount) {
                const uint32_t targetVC = xr.renderingModeViewCounts[want];
                const uint32_t currentVC = xr.renderingModeViewCounts[cur];
                LOG_INFO("mode switch requested: %u (%u view%s) -> %d (%u view%s)",
                         cur, currentVC, currentVC == 1 ? "" : "s",
                         want, targetVC, targetVC == 1 ? "" : "s");
                // From the ramp's own value while one is in flight, else the
                // steady value the frame is actually rendering with.
                g_modeSwitch.request((uint32_t)want, targetVC, cur, currentVC,
                                     g_modeSwitch.active() ? g_modeSwitch.ipd() : g_steadyIpd,
                                     g_steadyIpd);
            }

            // The ramp's output ONLY while a switch is in flight. Idle,
            // ModeSwitch::update() reports its last ramp value — 0 before the
            // first switch — and taking it then gave every frame ipdFactor 0:
            // both eyes at one position, zero parallax, a woven image that
            // reads as flat 2D. Idle renders the steady strength (which also
            // tracks +/- at once), as modelviewer's UpdateModeSwitch does.
            float rampIpd = g_steadyIpd;
            bool fire = false;
            uint32_t fireMode = cur;
            if (g_modeSwitch.active()) {
                g_modeSwitch.update(dt, &rampIpd, &fire, &fireMode);
            }
            g_ipdFactor = rampIpd;
            if (fire && fireMode != xr.currentRenderingMode) {
                const XrResult mr = xr.pfnRequestDisplayRenderingModeEXT(xr.session, fireMode);
                if (XR_SUCCEEDED(mr)) {
                    xr.currentRenderingMode = fireMode;
                    LOG_INFO("rendering mode -> %u", fireMode);
                } else {
                    LOG_WARN("xrRequestDisplayRenderingModeDXR(%u) failed: %d", fireMode, (int)mr);
                }
            }
        } else {
            // No mode-switch entry point (or no enumerated modes): the ramp has
            // nothing to sequence, so the strength knob applies directly.
            g_ipdFactor = g_steadyIpd;
        }

        XrFrameState fs;
        if (!BeginFrame(xr, fs)) continue;

        // The Library's page and the viewer chrome: one HUD layer over everything,
        // at the content's pixel size, at the screen plane. Laid out BEFORE the
        // projection: the Library's 3D grid is drawn there, in place of the
        // splats (gsbrowser::render_grid_3d below). Submitted LAST in xrEndFrame.
        XrCompositionLayerWindowSpaceDXR browserLayer = {};
        bool browserOn = false;
        if (xr.hasAppWindow) {
            uint32_t bw = 0, bh = 0;
            g_window.current_size(&bw, &bh);
            if (bw == 0 || bh == 0) { bw = g_windowW; bh = g_windowH; }
            const gsbrowser::ViewerState viewer = BuildViewerState(xr, bw, bh);
            std::vector<gsbrowser::ViewerPress> presses;
            browserOn = gsbrowser::render(&browserLayer, bw, bh, g_chromeDpScale, &viewer, &presses);
            for (const gsbrowser::ViewerPress& press : presses) HandleViewerPress(xr, press);
        }

        std::vector<XrCompositionLayerProjectionView> projectionViews;
        // XR_DXR_depth_budget ROI for this frame's xrEndFrame (content
        // bounds, then the silhouette mask in front of it), or null.
        const void* frameEndNext = nullptr;
        if (fs.shouldRender) {
            // On the CAMERA rig the declared pose is the capture camera's REST
            // pose and never the orbit: a drag turns the scene (see
            // PumpXEvents), so feeding the turntable yaw here as well would
            // double-apply the rotation.
            const bool camRig = g_cameraRigActive && g_camRig.valid;
            // Does the ACTIVE mode render one view or a pair? Known before the
            // locate (it is a property of the mode, not of the result), and the
            // camera rig's pose depends on it: a pair straddles the head centre,
            // a single view IS the photograph.
            const bool camMonoMode =
                (xr.renderingModeCount > 0 && xr.currentRenderingMode < xr.renderingModeCount)
                    ? !xr.renderingModeDisplay3D[xr.currentRenderingMode]
                    : false;

            XrPosef cameraPose;
            // The opening rig's pose for the Library's picture (gs_thumbnail.h): no chrome
            // shift, and on the camera rig the pair's head centre with no rest anchor (its
            // viewer is centred).
            XrPosef thumbPose;
            if (camRig) {
                // The HEAD CENTRE, half a baseline right of the block's `rest`
                // (which is the LEFT capture camera) — so at rest the two
                // rendered views land on the two capture cameras; in a mono mode
                // it stays on `rest`. See GsCameraRig::RigPose.
                float rigPos[3], rigRot[4];
                // Roaming, the head centre IS the stored pose: no photograph to match.
                g_camRig.RigPose(g_roamActive, rigPos, rigRot);
                thumbPose.orientation = {rigRot[0], rigRot[1], rigRot[2], rigRot[3]};
                thumbPose.position = {rigPos[0], rigPos[1], rigPos[2]};
                g_camRig.RigPose(camMonoMode || g_roamActive, rigPos, rigRot);
                cameraPose.orientation = {rigRot[0], rigRot[1], rigRot[2], rigRot[3]};
                // Move the declared camera by MINUS the rig's displacement for
                // the rest eye's canvas offset, in the camera's own frame, so the
                // rest eye lands back on the capture camera. The offset is last
                // frame's (it comes back on the locate); see g_camRigRestOffC.
                if (g_camRigRestOffValid) {
                    float pose[2], tanUnused[2];
                    GsRestCancellation(g_camRigRestOffC[0], g_camRigRestOffC[1], true,
                                       g_camRigRestPoseGain, 0.0f, 0.0f, pose, tanUnused);
                    float ox, oy, oz;
                    quat_rotate_vec3(cameraPose.orientation, pose[0], pose[1], 0.0f,
                                     &ox, &oy, &oz);
                    rigPos[0] += ox; rigPos[1] += oy; rigPos[2] += oz;
                }
                cameraPose.position = {rigPos[0], rigPos[1], rigPos[2]};
            } else {
                // Display rig: the turntable and the left-drag orbit are the
                // same two angles, so a drag simply moves where the turntable
                // resumes from rather than fighting it.
                quat_from_yaw_pitch(g_dispOrbitYaw, g_dispOrbitPitch, &cameraPose.orientation);
                // The rig orbits the FRAMED centre (the fit), as on macOS /
                // Windows — not the world origin.
                if (g_fitValid) {
                    cameraPose.position = {g_fitCenter[0], g_fitCenter[1], g_fitCenter[2]};
                } else {
                    cameraPose.position = {0, 0, 0};
                }
                thumbPose = cameraPose;
                // Centre the scene in the rect the chrome leaves
                // (common/splat_safe_area.h): the content moves by (dx, dy) on the
                // display plane, so the rig moves by minus that along its own
                // right / up axes. z is untouched, and the orbit still turns about
                // the scene centre, which stays on the safe centre. Display rig
                // only: the camera rig's rest view IS the photograph, and
                // shifting it off the capture camera would trade a correct
                // picture for a centred one. A pinned --vh pins the framing too.
                if (g_fitValid && !g_launch.hasVh && g_windowW > 0 && g_windowH > 0) {
                    const gsdemo::SafeArea& sa = g_safeGlide.Update(g_fitSafe, dt);
                    float dx = 0.0f, dy = 0.0f;
                    gsdemo::SafeOffset(sa, virtualDisplayHeight / g_scaleFactor,
                                       (float)g_windowW / (float)g_windowH, dx, dy);
                    if (dx != 0.0f || dy != 0.0f) {
                        float ox, oy, oz;
                        quat_rotate_vec3(cameraPose.orientation, -dx, -dy, 0.0f, &ox, &oy, &oz);
                        cameraPose.position.x += ox;
                        cameraPose.position.y += oy;
                        cameraPose.position.z += oz;
                    }
                }
            }

            const bool useRig = xr.hasViewRigExt && xr.displayWidthM > 0 && xr.displayHeightM > 0;

            // Canvas aspect the runtime will derive the horizontal FOV from.
            const float canvasAspect =
                (g_windowH > 0) ? ((float)g_windowW / (float)g_windowH) : 1.0f;

            XrViewLocateInfo locateInfo = {XR_TYPE_VIEW_LOCATE_INFO};
            locateInfo.viewConfigurationType = xr.viewConfigType;
            locateInfo.displayTime = fs.predictedDisplayTime;
            locateInfo.space = xr.localSpace;

            XrViewState viewState = {XR_TYPE_VIEW_STATE};

            XrDisplayRigDXR displayRig = {XR_TYPE_DISPLAY_RIG_DXR};
            XrCameraRigDXR  camRigDesc = {XR_TYPE_CAMERA_RIG_DXR};
            // The raw channel is the only place the UNSCALED eye spread and the
            // tracker-lock flag appear, and the camera rig needs both (the
            // absolute ipdFactor is a multiplier on that spread, and the rest
            // anchor may only be sampled on an untracked frame). This leg chained
            // nothing on XrViewState::next before; the struct is inert when the
            // runtime does not fill it.
            XrViewDisplayRawDXR viewRigRaw = {XR_TYPE_VIEW_DISPLAY_RAW_DXR};
            if (useRig && camRig) {
                // DECLARE, never compute. The photo's intrinsics become an
                // XR_DXR_view_rig CAMERA descriptor and the runtime returns
                // render-ready XrView{pose, fov}; the app does no Kooima.
                //
                // ipdFactor / parallaxFactor on this rig are ABSOLUTE scales, not
                // the display rig's [0,1] factors, and they stay absolute: the eye
                // separation is the capture baseline in world metres, never
                // normalised against the convergence distance. IpdScale() divides
                // the baseline by the MEASURED eye spread because the runtime
                // scales the tracked eyes; metersToVirtual is 1 because a lifted
                // scene is already metric.
                camRigDesc.pose = cameraPose;
                // The ramp is a [0,1] STRENGTH multiplier here, not the
                // absolute scale: IpdScale() already carries the capture
                // baseline, and a switch to 2D must still be able to flatten it to zero.
                camRigDesc.ipdFactor = g_camRig.IpdScale(g_camRigMeasuredIpdM) * g_ipdFactor;
                camRigDesc.parallaxFactor = g_roamActive ? g_roamEyeScale : 1.0f;
                camRigDesc.convergenceDiopters = g_camRig.ConvergenceDiopters();
                camRigDesc.verticalFov = g_camRig.VerticalFovRad(canvasAspect);
                camRigDesc.metersToVirtual = 1.0f;
                locateInfo.next = &camRigDesc;
                viewState.next = &viewRigRaw;
            } else if (useRig) {
                displayRig.pose = cameraPose;
                // rigVH = virtualDisplayHeight / scaleFactor — the same
                // arithmetic the Windows leg uses (windows/main.cpp:2339), so
                // a wheel notch means the same thing on both: a bigger
                // scaleFactor is a SMALLER virtual display, i.e. a bigger
                // subject.
                displayRig.virtualDisplayHeight = virtualDisplayHeight / g_scaleFactor;
                displayRig.ipdFactor = g_ipdFactor * g_displayFileIpd;
                displayRig.parallaxFactor = g_displayFileParallax;
                displayRig.perspectiveFactor = 1.0f;
                locateInfo.next = &displayRig;
            } else if (camRig) {
                // No XR_DXR_view_rig on this runtime: the rig cannot be declared
                // at all, so the frame falls through to the harness's plain
                // located-fov path below. Say so once rather than silently
                // showing a scene framed by somebody else's frustum.
                static bool s_warnedNoRigExt = false;
                if (!s_warnedNoRigExt) {
                    s_warnedNoRigExt = true;
                    LOG_WARN("Camera rig: runtime does not advertise %s — rendering the "
                             "located frustum without the photo's intrinsics",
                             XR_DXR_VIEW_RIG_EXTENSION_NAME);
                }
            }

            // XR_DXR_depth_budget (windows/main.cpp #100): the runtime's
            // advisory rear depth budget, appended to the SAME viewState chain
            // after view_rig so both survive. Its `type` stays 0 unless a
            // runtime that knows the struct fills it — that is how "filled" is
            // told from "not". Only the display rig consults it (the camera
            // rig clips at its pivot, as on Windows). No content bounds / mask
            // are chained on this leg, so the runtime measures its fallback
            // region (the whole canvas).
            // A move between viewpoints (gs_viewpoints.h): the descriptor glides
            // from the one submitted last, through the shared interpolator.
            // The Library's picture of a just-opened user scene: the rig of its first
            // frame, the opening one (gs_thumbnail.h).
            if (useRig && g_thumb.wantsRig()) {
                GsThumbnailRig tr;
                if (camRig) {
                    XrCameraRigDXR c = camRigDesc;
                    c.pose = thumbPose;
                    tr.rig = GsDxrRigFromCamera(c);
                } else {
                    XrDisplayRigDXR d = displayRig;
                    d.pose = thumbPose;
                    tr.rig = GsDxrRigFromDisplay(d);
                }
                // The window's canvas in metres: its share of the panel.
                tr.canvasWidthM = xr.displayWidthM;
                tr.canvasHeightM = xr.displayHeightM;
                if (xr.displayPixelWidth > 0 && xr.displayPixelHeight > 0 && g_windowW > 0 && g_windowH > 0) {
                    tr.canvasWidthM = xr.displayWidthM * (float)g_windowW / (float)xr.displayPixelWidth;
                    tr.canvasHeightM = xr.displayHeightM * (float)g_windowH / (float)xr.displayPixelHeight;
                }
                tr.nominalZ = g_nominalViewerZ > 0.0f ? g_nominalViewerZ : 0.5f;
                tr.cameraNearM = kGsCameraRigNearM;
                tr.cameraFarM = kGsCameraRigFarM;
                g_thumb.offerRig(tr);
            }
            if (useRig) {
                const dxr_rig live = camRig ? GsDxrRigFromCamera(camRigDesc) : GsDxrRigFromDisplay(displayRig);
                dxr_rig out;
                if (g_views.Filter(live, &out)) {
                    if (out.type == DXR_RIG_CAMERA) GsDxrRigToCamera(out, camRigDesc);
                    else GsDxrRigToDisplay(out, displayRig);
                }
            }
            // The clip planes of the SUBMITTED descriptor while a move is in flight
            // (gs_viewpoints.h, "Clip planes in flight").
            XrPosef vpClipPose = cameraPose;
            float vpClipVH = virtualDisplayHeight;
            {
                dxr_pose vp_pose;
                float vh = 0.0f;
                if (g_views.DisplayClip(&vp_pose, &vh)) {
                    vpClipPose = {{vp_pose.orientation.x, vp_pose.orientation.y, vp_pose.orientation.z, vp_pose.orientation.w},
                                 {vp_pose.position.x, vp_pose.position.y, vp_pose.position.z}};
                    vpClipVH = vh * g_scaleFactor;  // the clip below takes the unzoomed height
                }
            }

            XrRearDepthBudgetDXR depthBudget{};
            if (xr.hasDepthBudgetExt) dxr::ChainRearDepthBudget(viewState, depthBudget);

            uint32_t runtimeViewCount = xr.maxViewCount > 8 ? 8 : (xr.maxViewCount ? xr.maxViewCount : 2);
            XrView views[8] = {};
            for (uint32_t v = 0; v < runtimeViewCount; v++) views[v].type = XR_TYPE_VIEW;

            g_cursor.chain(locateInfo, viewState);
            XrResult locRes = xrLocateViews(xr.session, &locateInfo, &viewState,
                runtimeViewCount, &runtimeViewCount, views);

            if (XR_SUCCEEDED(locRes) &&
                (viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) &&
                (viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {

                float camShiftU = 0.0f, camShiftV = 0.0f;
                if (camRig) {
                    // The raw channel is the only place the UNSCALED eye spread
                    // appears, and it is what the camera rig's absolute
                    // ipdFactor multiplies. Measured once per locate (it tracks
                    // a real face), used on the next — one frame of lag on a
                    // number that barely moves, versus a nominal that is simply
                    // wrong (the sim display reports 60 mm, not 63).
                    if (viewRigRaw.eyeCountOutput >= 2) {
                        const float dx = viewRigRaw.rawEyes[1].x - viewRigRaw.rawEyes[0].x;
                        const float dy = viewRigRaw.rawEyes[1].y - viewRigRaw.rawEyes[0].y;
                        const float dz = viewRigRaw.rawEyes[1].z - viewRigRaw.rawEyes[0].z;
                        const float sep = sqrtf(dx * dx + dy * dy + dz * dz);
                        if (sep > 1.0e-4f) g_camRigMeasuredIpdM = sep;
                    }

                    // The ONE intrinsic XrCameraRigDXR cannot carry: an
                    // off-centre principal point. Applied on top of the
                    // render-ready fov rather than re-derived, and exactly zero
                    // for the centred principal point every asset has today.
                    g_camRig.PrincipalShiftTan(camShiftU, camShiftV);

                    // The rest anchor, relative to the CANVAS (#162; see
                    // g_camRigRestOffC). Every frame: the window can move, go
                    // fullscreen or land on another screen at any time.
                    //
                    // The rest eye is the untracked centroid (kept across
                    // tracked frames), or the display's nominal viewer until
                    // one was seen. The gains are measured on untracked frames
                    // only — a tracked frame would bake a real head position in
                    // as if it were the rest — and reused while tracked.
                    // Roaming there is no photograph to land on.
                    if (useRig && !g_roamActive) {
                        const bool untracked = (viewRigRaw.isTracking != XR_TRUE);
                        if (untracked && viewRigRaw.eyeCountOutput > 0) {
                            float sx = 0.0f, sy = 0.0f;
                            uint32_t n = 0;
                            for (uint32_t v = 0; v < viewRigRaw.eyeCountOutput && v < 8; v++) {
                                sx += viewRigRaw.rawEyes[v].x;
                                sy += viewRigRaw.rawEyes[v].y;
                                n++;
                            }
                            g_camRigRestEyeXY[0] = sx / (float)n;
                            g_camRigRestEyeXY[1] = sy / (float)n;
                            g_camRigRestEyeKnown = true;
                        }
                        const float restEyeX = g_camRigRestEyeKnown ? g_camRigRestEyeXY[0] : xr.nominalViewerX;
                        const float restEyeY = g_camRigRestEyeKnown ? g_camRigRestEyeXY[1] : xr.nominalViewerY;
                        const XrRect2Di& cr = viewRigRaw.canvasRectPx;
                        float offX = 0.0f, offY = 0.0f, canvasCx = 0.0f, canvasCy = 0.0f;
                        if (GsRestOffsetFromCanvas(restEyeX, restEyeY, cr.offset.x, cr.offset.y,
                                                   cr.extent.width, cr.extent.height,
                                                   xr.displayPixelWidth, xr.displayPixelHeight,
                                                   xr.displayWidthM, xr.displayHeightM,
                                                   &offX, &offY, &canvasCx, &canvasCy)) {
                            // Not during a viewpoint move: the locate answers the
                            // interpolated descriptor then, not this rig.
                            if (untracked && runtimeViewCount > 0 && !g_views.trans.Active()) {
                                // Mean frustum centre and mean eye displacement
                                // over the views (the per-eye stereo terms cancel
                                // in the mean), the latter in the camera's frame.
                                float tu = 0.0f, tv = 0.0f, px = 0.0f, py = 0.0f, pz = 0.0f;
                                for (uint32_t e = 0; e < runtimeViewCount; e++) {
                                    const XrFovf& f = views[e].fov;
                                    tu += 0.5f * (tanf(f.angleRight) + tanf(f.angleLeft));
                                    tv += 0.5f * (tanf(f.angleUp) + tanf(f.angleDown));
                                    px += views[e].pose.position.x - cameraPose.position.x;
                                    py += views[e].pose.position.y - cameraPose.position.y;
                                    pz += views[e].pose.position.z - cameraPose.position.z;
                                }
                                const float inv = 1.0f / (float)runtimeViewCount;
                                tu *= inv; tv *= inv; px *= inv; py *= inv; pz *= inv;
                                const XrQuaternionf conj = {-cameraPose.orientation.x,
                                                            -cameraPose.orientation.y,
                                                            -cameraPose.orientation.z,
                                                            cameraPose.orientation.w};
                                float lx, ly, lz;
                                quat_rotate_vec3(conj, px, py, pz, &lx, &ly, &lz);
                                (void)lz;
                                float poseGain = 0.0f, tanGain = 0.0f;
                                if (GsRestGainsFromLocate(offX, offY, lx, ly, tu, tv,
                                                          &poseGain, &tanGain)) {
                                    if (!g_camRigRestSampled ||
                                        fabsf(poseGain - g_camRigRestPoseGain) > 0.02f ||
                                        fabsf(tanGain - g_camRigRestTanGain) > 0.005f) {
                                        LOG_INFO("Camera rig rest anchor: rest eye=(%.4f, %.4f) m, canvas centre="
                                                 "(%.4f, %.4f) m [%dx%d px at %d,%d] -> offset (%.4f, %.4f) m; "
                                                 "rig moves the eye %.4f m/m and shears the frustum %.5f tan/m; "
                                                 "both cancelled so the rest view is the capture camera",
                                                 restEyeX, restEyeY, canvasCx, canvasCy,
                                                 cr.extent.width, cr.extent.height, cr.offset.x, cr.offset.y,
                                                 offX, offY, poseGain, tanGain);
                                    }
                                    g_camRigRestPoseGain = poseGain;
                                    g_camRigRestTanGain = tanGain;
                                    g_camRigRestSampled = true;
                                }
                            }
                            // Log a canvas move (the gains need not change for
                            // the offset to): one INFO per SETTLED rect — the
                            // rect must hold for 30 frames, so a drag logs once
                            // where it lands, not once per frame on the way.
                            static XrRect2Di s_loggedRect = {}, s_seenRect = {};
                            static int s_stableFrames = 0;
                            auto sameRect = [](const XrRect2Di& a, const XrRect2Di& b) {
                                return a.offset.x == b.offset.x && a.offset.y == b.offset.y &&
                                       a.extent.width == b.extent.width &&
                                       a.extent.height == b.extent.height;
                            };
                            s_stableFrames = sameRect(cr, s_seenRect) ? s_stableFrames + 1 : 0;
                            s_seenRect = cr;
                            if (g_camRigRestSampled && s_stableFrames == 30 && !sameRect(cr, s_loggedRect)) {
                                s_loggedRect = cr;
                                LOG_INFO("Camera rig rest anchor: canvas %dx%d px at %d,%d -> offset "
                                         "(%.4f, %.4f) m from rest eye (%.4f, %.4f) m (%s)",
                                         cr.extent.width, cr.extent.height, cr.offset.x, cr.offset.y,
                                         offX, offY, restEyeX, restEyeY,
                                         untracked ? "untracked" : "tracked");
                            }
                            g_camRigRestOffC[0] = offX;
                            g_camRigRestOffC[1] = offY;
                            g_camRigRestOffValid = true;
                            float poseUnused[2], tanD[2];
                            GsRestCancellation(offX, offY, g_camRigRestSampled, g_camRigRestPoseGain,
                                               g_camRigRestTanGain, g_camRig.ConvergenceDiopters(),
                                               poseUnused, tanD);
                            camShiftU += tanD[0];
                            camShiftV += tanD[1];
                        }
                    }

                    // One-shot: what we DECLARED vs what came back. The camera
                    // rig lives or dies on the returned frustum matching the
                    // photo's, and a silent aspect disagreement is exactly the
                    // "wrong zoom" this rig exists to prevent.
                    static bool s_fovLogged = false;
                    if (!s_fovLogged) {
                        s_fovLogged = true;
                        const XrFovf& f = views[0].fov;
                        LOG_INFO("Camera rig fov: declared vFOV=%.3fdeg (half-tan %.5f, "
                                 "photo half-tan h=%.5f v=%.5f) -> returned "
                                 "L=%.3f R=%.3f U=%.3f D=%.3f deg canvasAspect=%.4f",
                                 g_camRig.VerticalFovRad(canvasAspect) * 57.2957795f,
                                 tanf(0.5f * g_camRig.VerticalFovRad(canvasAspect)),
                                 g_camRig.TanHalfPhotoW(), g_camRig.TanHalfPhotoH(),
                                 f.angleLeft * 57.2957795f, f.angleRight * 57.2957795f,
                                 f.angleUp * 57.2957795f, f.angleDown * 57.2957795f,
                                 canvasAspect);
                    }
                }

                // The drag's rotation is a MODEL transform folded into the view
                // matrix below (this renderer has no separate model stage).
                float camSceneOrbit[16];
                const bool camOrbiting =
                    camRig && (g_camOrbitYaw != 0.0f || g_camOrbitPitch != 0.0f);
                if (camOrbiting)
                    g_camRig.SceneOrbitMatrix(g_camOrbitYaw, g_camOrbitPitch, camSceneOrbit);

                uint32_t mode = xr.currentRenderingMode < xr.renderingModeCount ? xr.currentRenderingMode : 0;
                uint32_t modeViewCount = xr.renderingModeCount > 0 ? xr.renderingModeViewCounts[mode] : 2u;
                if (modeViewCount < 1) modeViewCount = 1;
                if (modeViewCount > runtimeViewCount) modeViewCount = runtimeViewCount;
                bool display3D = xr.renderingModeCount > 0 ? xr.renderingModeDisplay3D[mode] : true;
                bool monoMode = !display3D;
                uint32_t tileColumns = xr.renderingModeCount > 0 && xr.renderingModeTileColumns[mode] > 0
                    ? xr.renderingModeTileColumns[mode] : (monoMode ? 1u : 2u);
                uint32_t tileRows = xr.renderingModeCount > 0 && xr.renderingModeTileRows[mode] > 0
                    ? xr.renderingModeTileRows[mode] : 1u;
                int eyeCount = monoMode ? 1 : (int)modeViewCount;

                // runtime#1486 INV-3.1: eyeCount is what gets RENDERED (the layer
                // itself carries every located view — ADR-041, below), so it is the
                // single place to reconcile the counts that can disagree: the active
                // mode's view count, the count xrLocateViews returned (modeViewCount is
                // already clamped to it above), and the number of tiles the swapchain
                // atlas actually has. Never submit more views than any of them; never drop
                // to 0 (that blanks the display) — floor is 1. One-shot log per
                // distinct disagreement, never per-frame.
                {
                    const uint32_t sliceCap = tileColumns * tileRows;
                    int capped = eyeCount;
                    if (capped > (int)runtimeViewCount) capped = (int)runtimeViewCount;
                    if (capped > (int)sliceCap) capped = (int)sliceCap;
                    if (capped < 1) capped = 1;
                    if (capped != eyeCount) {
                        static uint32_t s_lastClampKey = 0;
                        const uint32_t key = ((uint32_t)eyeCount << 24) |
                                             (runtimeViewCount << 16) |
                                             (sliceCap << 8) | (uint32_t)capped;
                        if (key != s_lastClampKey) {
                            s_lastClampKey = key;
                            LOG_WARN("Submitted view count clamped %d -> %d "
                                     "(mode=%u located=%u slices=%u)",
                                     eyeCount, capped, modeViewCount,
                                     runtimeViewCount, sliceCap);
                        }
                        eyeCount = capped;
                    }
                }

                // Depth-aware cursor: the views just located are what the NEXT
                // frame's footprint rays are fired through, so describe this
                // frame's rig, near cull (the same ez - vH the render path
                // resolves through dxr::ResolveClipPlanes) and model transform.
                g_cursor.afterLocate(views, (uint32_t)eyeCount);
                {
                    gsdemo::CursorSceneState& cs = g_cursorAdopt.state();
                    cs.valid = !g_gsRenderer.sceneHidden();
                    float fx, fy, fz;
                    quat_rotate_vec3(cameraPose.orientation, 0.0f, 0.0f, -1.0f, &fx, &fy, &fz);
                    cs.forward[0] = fx; cs.forward[1] = fy; cs.forward[2] = fz;
                    cs.displayRig = !camRig;
                    cs.displayCenter[0] = cameraPose.position.x;
                    cs.displayCenter[1] = cameraPose.position.y;
                    cs.displayCenter[2] = cameraPose.position.z;
                    cs.vH = virtualDisplayHeight;
                    cs.nearDepth = kGsCameraRigNearM;
                    cs.hasModel = camOrbiting && gsdemo::InvertAffine(camSceneOrbit, cs.cloudFromLocate);
                }
                if (g_cursorAdopt.endFrame(g_cursor)) LOG_INFO("%s", g_cursorAdopt.summary());

                // Render tile = window × recommendedViewScaleXY (never the
                // swapchain/display size) — the handle-app tiling rule
                // (runtime#729, multiview-tiling.md).
                float scaleX = xr.renderingModeCount > 0 ? xr.renderingModeScaleX[mode] : 1.0f;
                float scaleY = xr.renderingModeCount > 0 ? xr.renderingModeScaleY[mode] : 1.0f;
                uint32_t renderW = (uint32_t)((double)g_windowW * scaleX);
                uint32_t renderH = (uint32_t)((double)g_windowH * scaleY);
                if (renderW == 0) renderW = 1;
                if (renderH == 0) renderH = 1;
                gsdemo::ClampTileToAtlas(renderW, renderH, tileColumns, tileRows, xr.swapchain.width, xr.swapchain.height);

                uint32_t imageIndex;
                if (AcquireSwapchainImage(xr, imageIndex)) {
                    // ADR-041 (runtime#1612): the layer carries EVERY located view;
                    // only [0, eyeCount) are rendered and the tail is aliased onto
                    // view 0 after the loop. Under PRIMARY_MULTIVIEW_DXR xrEndFrame
                    // refuses anything shorter, so a 1-view (2D) frame submitted as
                    // one view was dropped outright — the panel went 2D while still
                    // showing the last woven 3D frame. The max() only matters if the
                    // locate returned 0 views (eyeCount is floored at 1).
                    projectionViews.assign(
                        (size_t)(runtimeViewCount > (uint32_t)eyeCount ? runtimeViewCount : (uint32_t)eyeCount),
                        {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
                    VkImage targetImage = swapchainImages[imageIndex].image;
                    VkFormat swapFormat = (VkFormat)xr.swapchain.format;
                    float eyeViewProj[8][16];  // per-eye proj*view, for the content-bounds ROI

                    // Depth-budget v3 silhouette ROI (windows/main.cpp #112): the
                    // pre-cull coverage raster, armed while transparent — the
                    // mask must be the silhouette at UNRESTRICTED budget, not the
                    // clipped alpha, or the rear clip oscillates (runtime#1470).
                    const bool hasContentMaskV3 = xr.hasDepthBudgetExt && xr.depthBudgetExtVersion >= 3;
                    g_gsRenderer.setSilhouetteCoverage(hasContentMaskV3 && g_transparentBg && xr.hasAppWindow);
                    g_gsRenderer.setRenderQuality(g_renderQuality);  // R, read by the next renderEye

                    // The Library's 3D grid, when it is on, fills the atlas instead
                    // of the splats (browser_hud.h); the views and the layer are
                    // described exactly as for a scene frame.
                    const bool gridDrawn = browserOn &&
                        gsbrowser::render_grid_3d(targetImage, swapFormat, xr.swapchain.width, xr.swapchain.height,
                                                  renderW, renderH, tileColumns, (uint32_t)eyeCount);

                    // INV-4.10: every view into ONE command buffer, ONE submit,
                    // never waited (GsAdrenoRenderer's per-frame ring; a no-op
                    // bracket on the COMPUTE renderer). endFrame() runs right
                    // after the loop — before the click-through readback, the
                    // silhouette readback and the swapchain release.
                    const bool frameBracket = g_gsRenderer.hasScene() && !gridDrawn;
                    // The backdrop wall behind an object scene (gs_backdrop.h): the display rig only; a
                    // photo-lifted scene the camera rig frames fills the frame itself. Off in see-through
                    // mode (renderEye's transparentBg).
                    {
                        const float bw = g_views.BackdropWeight(!g_cameraRigActive);
                        g_gsRenderer.setBackdrop(bw > 0.0f);
                        g_gsRenderer.setBackdropStrength(bw);
                    }
                    // A scene that has just landed assembles from its dots (gs_reveal.h): the orbit
                    // pivot on the display rig, the convergence point on the camera rig. The Library
                    // covers the scene: the reveal waits for it to go.
                    if (frameBracket) {
                        // The matrices the loop below makes (the clip planes play no part here).
                        float rvView[8][16], rvProj[8][16];
                        GsRevealView rv[8] = {};
                        const int rvCount = !g_loads.Revealing() ? 0 : eyeCount < 8 ? eyeCount : 8;
                        for (int eye = 0; eye < rvCount; eye++) {
                            const XrView& v = views[eye < (int)runtimeViewCount ? eye : 0];
                            XrFovf fov = v.fov;
                            mat4_view_from_xr_pose(rvView[eye], v.pose);
                            if (useRig && camRig) {
                                fov.angleLeft  = atanf(tanf(fov.angleLeft)  + camShiftU);
                                fov.angleRight = atanf(tanf(fov.angleRight) + camShiftU);
                                fov.angleUp    = atanf(tanf(fov.angleUp)    + camShiftV);
                                fov.angleDown  = atanf(tanf(fov.angleDown)  + camShiftV);
                                if (camOrbiting) {
                                    float combined[16];
                                    mat4_multiply(combined, rvView[eye], camSceneOrbit);
                                    memcpy(rvView[eye], combined, sizeof(combined));
                                }
                            }
                            mat4_from_xr_fov(rvProj[eye], fov, 0.01f, 100.0f);
                            rv[eye] = {rvView[eye], rvProj[eye]};
                        }
                        const float convD = camRigDesc.convergenceDiopters > 0.0f ? 1.0f / camRigDesc.convergenceDiopters
                                                                                   : g_camRig.pivotM;
                        const GsRevealFocus focus = camRig ? GsRevealFocus::Ahead(convD)
                                                           : GsRevealFocus::At(thumbPose.position.x, thumbPose.position.y,
                                                                               thumbPose.position.z);
                        g_loads.UpdateReveal(g_gsRenderer, rv, rvCount, focus,
                                             !gsbrowser::showing(), gsbrowser::reduced_motion());
                    }
                    if (frameBracket) g_gsRenderer.beginFrame();
                    for (int eye = 0; eye < eyeCount; eye++) {
                        int srcView = eye < (int)runtimeViewCount ? eye : 0;
                        float viewMat[16], projMat[16];
                        float clipNear = 0.0f, clipFar = 0.0f;
                        float clipCull = 0.0f; // renderEye's far cull; 0 = none (Windows' clip.clipFar)
                        XrFovf fov = views[srcView].fov;
                        if (useRig && camRig) {
                            // Tangent-space window shift for the asset's own
                            // principal point, minus the rest frustum centre.
                            if (camShiftU != 0.0f) {
                                fov.angleLeft  = atanf(tanf(fov.angleLeft)  + camShiftU);
                                fov.angleRight = atanf(tanf(fov.angleRight) + camShiftU);
                            }
                            if (camShiftV != 0.0f) {
                                fov.angleUp   = atanf(tanf(fov.angleUp)   + camShiftV);
                                fov.angleDown = atanf(tanf(fov.angleDown) + camShiftV);
                            }
                            // Scene-absolute planes, not vHeight-relative: on
                            // this rig there is no virtual display to anchor
                            // them to. FAR is deliberately far past any content
                            // (a deconverged lift puts the sky at the depth
                            // worker's cap); a splat rasteriser sorts rather
                            // than depth-tests, so the huge near:far ratio costs
                            // no precision. Transparent mode still clips at the
                            // ZDP, which here is the pivot (windows/main.cpp).
                            clipNear = g_views.CameraNear(kGsCameraRigNearM);
                            clipFar  = g_transparentBg ? g_camRig.pivotM : kGsCameraRigFarM;
                            if (clipFar < clipNear + 1e-4f) clipFar = clipNear + 1e-4f;
                            clipCull = g_transparentBg ? clipFar : 0.0f;
                            mat4_view_from_xr_pose(viewMat, views[srcView].pose);
                            if (camOrbiting) {
                                // view * scene: rigid, so the gaussian
                                // covariances rotate with it correctly.
                                float combined[16];
                                mat4_multiply(combined, viewMat, camSceneOrbit);
                                memcpy(viewMat, combined, sizeof(combined));
                            }
                            mat4_from_xr_fov(projMat, fov, clipNear, clipFar);
                        } else if (useRig) {
                            float ez = RigLocalEyeZ(vpClipPose, views[srcView].pose.position);
                            // The Windows leg's one clip rule (clip_policy.h): opaque
                            // = unrestricted; transparent = the runtime's rear depth
                            // budget, or the standalone ZDP clip when it reports none.
                            const XrRearDepthBudgetDXR* budgetPtr =
                                (xr.hasDepthBudgetExt && depthBudget.type == XR_TYPE_REAR_DEPTH_BUDGET_DXR)
                                    ? &depthBudget : nullptr;
                            const dxr::ClipPlanes clip = dxr::ResolveClipPlanes(
                                ez, vpClipVH, budgetPtr, g_transparentBg, /*standalone=*/true);
                            if (eye == 0) {
                                // One line per change of the applied rear offset
                                // (rounded to 0.01 vH) — what the Windows HUD shows.
                                static int s_lastCenti = -1;
                                const int centi = (int)lroundf(clip.farOffsetVH * 100.0f);
                                if (centi != s_lastCenti) {
                                    s_lastCenti = centi;
                                    LOG_INFO("Rear clip: farOffsetVH=%.2f (%s, transparent=%d)",
                                             clip.farOffsetVH,
                                             budgetPtr ? dxr::RearDepthBudgetStateName(budgetPtr->state)
                                                       : "no budget",
                                             g_transparentBg ? 1 : 0);
                                }
                            }
                            clipNear = clip.near_z;
                            clipFar = clip.far_z;
                            clipCull = clip.clipFar;
                            mat4_view_from_xr_pose(viewMat, views[srcView].pose);
                            mat4_from_xr_fov(projMat, views[srcView].fov, clipNear, clipFar);
                        } else {
                            mat4_view_from_xr_pose(viewMat, views[srcView].pose);
                            mat4_from_xr_fov(projMat, views[srcView].fov, 0.01f, 100.0f);
                        }
                        if (eye < 8) mat4_multiply(eyeViewProj[eye], projMat, viewMat);

                        uint32_t tileX = (uint32_t)(eye % (int)tileColumns);
                        uint32_t tileY = (uint32_t)(eye / (int)tileColumns);
                        uint32_t vpX = tileX * renderW;
                        uint32_t vpY = tileY * renderH;

                        projectionViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                        projectionViews[eye].subImage.swapchain = xr.swapchain.swapchain;
                        projectionViews[eye].subImage.imageRect.offset = {(int32_t)vpX, (int32_t)vpY};
                        projectionViews[eye].subImage.imageRect.extent = {(int32_t)renderW, (int32_t)renderH};
                        projectionViews[eye].subImage.imageArrayIndex = 0;
                        projectionViews[eye].pose = views[srcView].pose;
                        // `fov` is the located one everywhere except the camera
                        // rig, where it also carries the principal-point shift —
                        // submit what was actually projected with.
                        projectionViews[eye].fov = fov;

                        if (gridDrawn) {
                            // Drawn by the Library above.
                        } else if (g_gsRenderer.hasScene()) {
                            g_gsRenderer.renderEye(
                                targetImage, swapFormat,
                                xr.swapchain.width, xr.swapchain.height,
                                vpX, vpY, renderW, renderH,
                                viewMat, projMat,
                                g_transparentBg,
                                clipNear, clipCull, /*clipFadeFrac=*/0.15f);
                        } else if (eye == 0) {
                            // Nothing loaded yet: the Windows leg's slate
                            // placeholder, not stale swapchain contents (which
                            // the click-through would also read as coverage).
                            RenderPlaceholder(vkDevice, graphicsQueue, queueFamilyIndex,
                                              targetImage, swapFormat);
                        }
                    }
                    if (frameBracket) g_gsRenderer.endFrame();
                    DxrAliasInactiveViews(projectionViews.data(), views, runtimeViewCount, (uint32_t)eyeCount);

                    // #833 click-through (windows/main.cpp's g_punch): while
                    // transparent, shape the window's INPUT region from the
                    // frame's own alpha — first and last view unioned — so
                    // clicks pass through to the desktop around the splats.
                    // Before the release: it hands the atlas back in
                    // COLOR_ATTACHMENT_OPTIMAL, the layout the runtime expects.
                    if (xr.hasAppWindow) {
                        uint32_t winPxW = 0, winPxH = 0;
                        g_window.current_size(&winPxW, &winPxH);
                        const uint32_t lastEye = (uint32_t)(eyeCount - 1);
                        ClickthroughParams cp;
                        cp.dev = vkDevice;
                        cp.phys = physDevice;
                        cp.queue = graphicsQueue;
                        cp.queueFamily = queueFamilyIndex;
                        cp.viewImage = targetImage;
                        cp.viewFormat = swapFormat;
                        cp.tileW = renderW;
                        cp.tileH = renderH;
                        cp.firstTileX = 0;
                        cp.firstTileY = 0;
                        cp.lastTileX = (lastEye % tileColumns) * renderW;
                        cp.lastTileY = (lastEye / tileColumns) * renderH;
                        cp.twoViews = eyeCount > 1;
                        cp.window = &g_window;
                        cp.winW = winPxW;
                        cp.winH = winPxH;
                        // The Library is opaque and full-window: no punch-through under it.
                        cp.transparentBg = g_transparentBg && !gsbrowser::showing();
                        // A WM-decorated X11 window or a fullscreen one is never
                        // shaped: the frame needs the whole window for
                        // move/resize, and a fullscreen overlay has nothing
                        // beside it to click through to.
                        static const bool s_wmDecorated = [] {
                            const char* e = getenv("DXR_X11_WM_DECORATIONS");
                            return e != nullptr && e[0] != '\0' && strcmp(e, "0") != 0;
                        }();
                        cp.decorated = g_window.is_fullscreen() ||
                                       (s_wmDecorated && g_window.backend() == DxrWindowBackend::X11);
                        cp.chromeVisible = g_window.header_bar_visible();
                        ClickthroughUpdate(cp);
                    }

                    // XR_DXR_depth_budget ROI (windows/main.cpp #100 v2/v3): tell
                    // the runtime WHERE the content is so it measures the
                    // background's disparity there, not over the whole canvas.
                    //  - bounds: the cached scene AABB projected through every
                    //    rendered eye, canvas-normalised, always chained;
                    //  - mask: the pre-cull silhouette, chained in front of the
                    //    bounds while transparent (v3 runtimes only).
                    static XrContentBoundsDXR s_contentBoundsChain{};
                    static XrContentMaskDXR s_contentMaskChain{};
                    static std::vector<uint8_t> s_silhouetteCov;
                    static std::vector<uint8_t> s_contentMaskCells;
                    bool haveBounds = false, haveMask = false;
                    XrRect2Df boundsRect{};
                    if (xr.hasDepthBudgetExt && useRig && eyeCount > 0 && g_contentAabbValid &&
                        g_gsRenderer.hasScene() && !gridDrawn) {
                        const float* vp[8];
                        const uint32_t n = (uint32_t)(eyeCount < 8 ? eyeCount : 8);
                        for (uint32_t e = 0; e < n; e++) vp[e] = eyeViewProj[e];
                        if (dxr::ProjectAabbToCanvasBounds(g_contentAabbMin, g_contentAabbMax, vp, n, &boundsRect)) {
                            XrFrameEndInfo proxy{};
                            proxy.next = nullptr;
                            dxr::ChainContentBounds(proxy, s_contentBoundsChain, boundsRect);
                            frameEndNext = proxy.next;
                            haveBounds = true;
                        }
                    }
                    if (hasContentMaskV3 && g_transparentBg && xr.hasAppWindow && !gridDrawn) {
                        const uint32_t covW = g_gsRenderer.silhouetteCoverageWidth();
                        const uint32_t covH = g_gsRenderer.silhouetteCoverageHeight();
                        uint32_t winPxW = 0, winPxH = 0;
                        g_window.current_size(&winPxW, &winPxH);
                        if (g_gsRenderer.readSilhouetteCoverage(s_silhouetteCov) && covW > 0 && covH > 0 &&
                            s_silhouetteCov.size() >= (size_t)covW * covH && winPxW > 0 && winPxH > 0) {
                            uint32_t maskW = covW < dxr::kContentMaskRecommendedCells ? covW : dxr::kContentMaskRecommendedCells;
                            uint32_t maskH = covH < dxr::kContentMaskRecommendedCells ? covH : dxr::kContentMaskRecommendedCells;
                            if (dxr::ContentMaskFromCoverage(s_silhouetteCov.data(), covW, covH, covW,
                                    winPxW, winPxH, /*srcRectPx=*/nullptr, maskW, maskH, s_contentMaskCells) &&
                                dxr::ContentMaskCoverageCells(s_contentMaskCells) > 0) {
                                XrFrameEndInfo proxy{};
                                proxy.next = frameEndNext;
                                if (dxr::ChainContentMask(proxy, s_contentMaskChain, s_contentMaskCells, maskW, maskH)) {
                                    frameEndNext = proxy.next;
                                    haveMask = true;
                                }
                            }
                        }
                    }
                    {
                        // One line when the ROI kind changes (not per frame).
                        static int s_lastRoi = -1;
                        const int roi = (haveBounds ? 1 : 0) | (haveMask ? 2 : 0);
                        if (roi != s_lastRoi) {
                            s_lastRoi = roi;
                            LOG_INFO("Depth-budget ROI: %s%s (bounds %.2f,%.2f %.2fx%.2f)",
                                     haveMask ? "silhouette mask + " : "",
                                     haveBounds ? "content bounds" : "none (runtime measures the whole canvas)",
                                     boundsRect.offset.x, boundsRect.offset.y,
                                     boundsRect.extent.width, boundsRect.extent.height);
                        }
                    }
                    ReleaseSwapchainImage(xr);
                }
            }
        }

        const XrResult endResult = EndFrame(xr, fs.predictedDisplayTime,
            projectionViews.empty() ? nullptr : projectionViews.data(),
            (uint32_t)projectionViews.size(), frameEndNext,
            browserOn ? (const XrCompositionLayerBaseHeader*)&browserLayer : nullptr);
        if (browserOn) {
            // The runtime refused the layer: stop showing it this session (Open
            // falls back to the zenity dialog).
            if (endResult == XR_ERROR_LAYER_INVALID) gsbrowser::disable();
            else gsbrowser::report_frame(XR_SUCCEEDED(endResult));
        }
        // Between frames: a scene loading in the background uploads a piece, or is
        // swapped in (and its `done` runs: the framing, Recent, the thumbnail's arming).
        g_loads.Pump(g_gsRenderer);
        // The Library's picture of a just-opened user scene, once it has settled: two
        // views offscreen, opaque, with the backdrop on the display rig.
        if (g_gsRenderer.hasScene()) {
            g_thumb.tick([](const GsThumbnailTarget& t) {
                const GsShowSceneScope<GsActiveRenderer> show(g_gsRenderer);  // another scene may be loading
                g_gsRenderer.setBackdrop(t.displayRig && g_views.wall);
                g_gsRenderer.setBackdropStrength(t.displayRig && g_views.wall ? 1.0f : 0.0f);
                g_gsRenderer.beginFrame();
                for (uint32_t v = 0; v < 2; v++)
                    g_gsRenderer.renderEye(t.image, t.format, t.width, t.height, v * t.viewSize, 0, t.viewSize,
                                           t.viewSize, t.views[v].view, t.views[v].proj, /*transparentBg=*/false,
                                           t.views[v].clipNear, t.views[v].clipFar, /*clipFadeFrac=*/0.15f);
                g_gsRenderer.endFrame();
            });
        }
    }

    LOG_INFO("Shutting down");
    // A load still being read is not waited for (gs_load_queue.h).
    g_loads.Cancel(g_gsRenderer);
    const bool loaderEnded = g_loads.Shutdown(200);
    if (xr.session) xrRequestExitSession(xr.session);
    vkDeviceWaitIdle(vkDevice);
    ClickthroughDestroy(vkDevice);
    gsbrowser::hud_destroy();   // its swapchain and Vulkan objects, while the session and device live
    g_thumb.shutdown();         // finishes a pending write; its Vulkan objects, while the device lives
    if (g_placeholderPool != VK_NULL_HANDLE) vkDestroyCommandPool(vkDevice, g_placeholderPool, nullptr);
    g_gsRenderer.cleanup();
    CleanupOpenXR(xr);
    vkDestroyDevice(vkDevice, nullptr);
    vkDestroyInstance(vkInstance, nullptr);
    g_cursor.enable(0);   // restores the OS cursor while the window still exists
    g_window.destroy();   // LAST: the runtime's VkSurfaceKHR borrowed this connection
    if (!loaderEnded) GsQuitWithoutWaiting(0);
    return 0;
}
