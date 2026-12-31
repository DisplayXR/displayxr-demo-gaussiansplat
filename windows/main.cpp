// Copyright 2025, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  SR 3DGS OpenXR Ext VK - 3D Gaussian Splatting with OpenXR (Vulkan)
 *
 * Renders 3D Gaussian Splatting scenes on tracked 3D displays via OpenXR.
 * Based on cube_handle_vk with the cube/grid renderer replaced by
 * a 3DGS.cpp compute pipeline.  The in-app Library and the viewer chrome
 * (3dgs_common/browser/) are one window-space layer at the screen plane.
 */

#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>   // DragAcceptFiles / DragQueryFileA / DragFinish (WM_DROPFILES)
#include <shlwapi.h>
#include <shlobj.h>
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

#include "logging.h"
#include "input_handler.h"
#include "xr_session.h"
#include "gs_renderer_select.h"   // GsActiveRenderer = GsAutoRenderer: compute or graphics, chosen from the GPU at init
#include "gs_scene_loader.h"
#include "gs_load_queue.h"        // GsLoadQueue — scenes load on a worker; the upload is spread over frames
#include "gs_camera_rig.h"
#include "gs_rest_anchor.h"  // the rig's rest anchor, relative to the canvas (#162)
#include "gs_scene_fit.h"  // GsCameraRig / GsRigFlags — the photo-lifted rig
#include "display3d_view.h"
#include "view_rig_math.h"
#include "color_policy.h"  // dxr::DisplayReferredToSceneLinear — the sRGB EOTF the placeholder clear needs
#include "clip_policy.h"   // dxr::ResolveClipPlanes / ChainRearDepthBudget / RearDepthBudgetStateName (#100)
#include "content_bounds.h" // dxr::ProjectAabbToCanvasBounds / ChainContentBounds (#100 v2 ROI)
#include "content_mask.h"   // dxr::ContentMaskFromCoverage / ChainContentMask (#100 v3 silhouette ROI)
#include "dxr_view_config.h" // DxrAliasInactiveViews — submit every located view (ADR-041, runtime#1612)
#include <openxr/XR_DXR_view_rig.h>
#include "gs_viewpoints.h"  // extras.displayxr.views: stepping + the move between views
#include <openxr/XR_DXR_depth_budget.h>

#include "hud_renderer.h"
#include "text_overlay.h"
#include "atlas_capture.h"
#include "auto_fit.h"         // dxr::AutoFitVHeight / FitTransition (shared width-aware framing)
#include "auto_fit_canvas.h"  // dxr::AutoFitCanvas — the runtime-resolved viewport (shell tile)
#include "gs_cursor_depth.h"  // depth-aware cursor (XR_DXR_cursor_depth): runtime-drawn, splat ray cast
#include "vk_overlay_kit.h"   // dxr::CachedLayerUploader (#837 — no per-frame HUD upload+wait)
#include "vk_clickthrough_region.h" // dxr::ClickThroughRegion (#833 — transparent-mode punch-through)
#include "win_window_drag.h"        // dxr::RmbWindowDrag (move the borderless overlay)
// The "undock" launch contract (displayxr-common): one grammar + one security
// policy shared by every DisplayXR viewer a web page or a CAD app can spawn.
#include "launch_args.h"    // dxr::ParseLaunchArgsFromCommandLine -> dxr::LaunchArgs
#include "url_fetch.h"      // dxr::FetchUrlToCache — --src=<url> into the per-user cache
#include "view_protocol.h"  // displayxr-view: registration, sibling forward, single instance
#include "gs_hand_tracking.h"  // XR_EXT_hand_tracking (Ultraleap) -> pinch samples
#include "gs_hand_gestures.h"  // pinch gestures -> orbit / zoom deltas (pure math, unit-tested)
#include "gs_hand_overlay.h"
#include "gs_orbit_motion.h"   // translucent ghost hands drawn over the splats (hands/)
#include "toast.h"          // dxr::ToastState — the only UI a shaped, chrome-free window has
#include "mode_keys.h"      // dxr::ApplyModeKey / kModeChordHint (input_handler.cpp resolves Ctrl+Shift+3/2/1)
#include "browser_hud.h"    // gsbrowser:: — the Library + the viewer chrome (displayxr::ui), one HUD layer
#include "gs_depth_memory.h"     // the 3D depth kept between runs
#include "desktop_places.h" // gsbrowser::DesktopPlaces / FileSplatIo — samples, recents, folders
#include "library_cache.h"  // dxr::library::TrimThumbnailCache — the thumbnail cache's limit
#include "gs_thumbnail.h"   // GsThumbnailMaker — the Library's picture of a user scene
#include "sample_splats.h"  // gsbrowser::SampleOpenYawRad — a sample's opening turn
#include "gs_capture_info.h" // a photo-lifted scene's capture camera, for the Info panel
#include "splat_safe_area.h" // gsdemo::SafeArea — the display-rig fit runs clear of the chrome
#include "tile_clamp.h"       // gsdemo::ClampTileToAtlas: a window larger than the display
#include <shobjidl.h>       // IFileOpenDialog (the Library's "Add folder...")

#include <atomic>
#include <cstdarg>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace DirectX;

static const char* APP_NAME = "gaussian_splatting_handle_vk_win";

static const wchar_t* WINDOW_CLASS = L"SR3DGSOpenXRExtVKClass";
static const wchar_t* WINDOW_TITLE = L"DXR Splat Viewer";

// Legacy HUD layer fractions. The HUD swapchain is still created (and its footprint
// still handed to EndFrameWithWindowSpaceLayers), but it is never submitted any more:
// the top bar, the info panel (Tab) and the toast are the viewer chrome's
// (displayxr::ui via 3dgs_common/browser/browser_hud.h), one full-window HUD layer.
static const float HUD_WIDTH_FRACTION = 0.30f;
static const float HUD_HEIGHT_FRACTION = 1.0f;
static const float HUD_FONT_BASE_FRACTION = 0.50f;


// sim_display output mode switching (legacy — replaced by unified rendering mode)
typedef void (*PFN_sim_display_set_output_mode)(int mode);
static PFN_sim_display_set_output_mode g_pfnSetOutputMode = nullptr;

// Global state
static InputState g_inputState;
static GsDepthMemory g_depthMemory;  // the 3D depth between runs; loaded before the render thread starts
// Standalone demo: bare TAB toggles the HUD (displayxr::common defaults to
// SHIFT+TAB so runtime test apps don't shadow the workspace shell's
// focus-cycle binding).
static const bool g_inputInit = [] {
    g_inputState.hudToggleRequiresShift = false;
    return true;
}();
static std::mutex g_inputMutex;
static std::atomic<bool> g_running{true};
static XrSessionManager* g_xr = nullptr;
// Stored viewpoints (extras.displayxr.views; 3dgs_common/gs_viewpoints.h). Guarded
// by g_sceneMutex (the load paths that reset it hold it; the render thread takes
// it to step, tick and filter).
static GsViewpoints g_views;
static GsPhotoLiftSignature g_lastPhotoSig;  //!< the loaded scene's, for the views' rig labels
static std::atomic<bool> g_photoScene{false};  //!< a photo scene (GsIsPhotoScene): no turntable on either rig
// A display rig placed on a stored viewpoint (GsDisplayRigPlacement): its size is
// the pose's, so a refit (resize, the chrome) leaves it alone.
static std::atomic<bool> g_viewPlaced{false};
//! The framing block's dxr.ipd_factor as the display rig takes it (GsDisplayRigFileIpd):
//! multiplied onto the depth setting in the display-rig descriptor.
static std::atomic<float> g_displayFileIpd{1.0f};
//! The same for dxr.parallax_factor (GsDisplayRigFileParallax).
static std::atomic<float> g_displayFileParallax{1.0f};
//! The scene bounds' centre from the load fit: where a display-rig view with no
//! focus looks (GsDisplayRigPlacement).
static float g_boundsCenter[3] = {0.0f, 0.0f, 0.0f};
static bool  g_boundsCenterValid = false;
// A viewpoint step from the window thread (keys), served on the render thread:
// 1 next, 2 previous, 3 the opening view, 4 print the pose.
static std::atomic<int> g_viewStepRequest{0};
static float ViewDisplayHeightM() { return g_xr ? g_xr->displayHeightM : 0.0f; }
static float ViewNominalZ() { return g_xr ? g_xr->nominalViewerZ : 0.0f; }
static UINT g_windowWidth = 1280;
static UINT g_windowHeight = 720;
// Published once the app window exists so the auto-fit viewport can be read
// live (GetClientRect) instead of trusting the WM_SIZE-updated statics — the
// bundled auto-load runs before ShowWindow.
static HWND g_appWindow = nullptr;

// 3DGS state
static GsActiveRenderer g_gsRenderer;
// Render quality (gs_render_quality.h): R cycles it on the message thread, the
// render thread hands it to the renderer every frame. Remembered per user.
static std::atomic<int> g_renderQuality{(int)GsRenderQuality::Full};
static GsRenderQualityCycler g_qualityCycler;  // DXR_GS_QUALITY_CYCLE_S (A/B aid), render thread
// Cross-thread scene-load queue: the file dialog runs on the main (message-pump)
// thread, but the actual GsRenderer::loadScene() submits Vulkan work on the
// graphics queue and so MUST run on the same thread that drives per-frame
// rendering — otherwise concurrent vkQueueSubmit/vkQueueWaitIdle from two
// threads on a single VkQueue is undefined behaviour and crashes some drivers
// (NVIDIA in particular). Main thread posts the picked path here; the render
// thread picks it up between frames.
static std::atomic<bool> g_loadRequested{false};
static std::string g_pendingLoadPath;
static std::mutex g_pendingLoadPathMutex;
// 'I' key: capture the multi-view atlas region (cols × rows × renderW × renderH)
// of the swapchain to a PNG in %USERPROFILE%\Pictures\DisplayXR\. Skipped for
// 1×1 (mono) layouts. Helper lives in test_apps/common/atlas_capture*.
static std::atomic<bool> g_captureAtlasRequested{false};
// Ctrl+T: opaque ⇄ transparent background. Always-on session-level
// transparency is wired at xrCreateSession; this flag only flips the
// renderer's output alpha (1 → 1-T) so background-uncovered pixels
// punch through to the desktop.
static std::atomic<bool> g_transparentBg{false};
// #833 punch-through (see docs/architecture/transparency-modes.md in the
// runtime repo): under baked composition (DXR_PRESENT_OPAQUE) transparent
// mode must CARVE the uncovered pixels out of the window and go borderless
// (a shaped NRB window can never paint a frame). kBorderlessMsg runs the
// style swap on the window-owning thread.
static const UINT kBorderlessMsg = WM_APP + 0x33;
static std::atomic<bool> g_borderless{false};
static dxr::ClickThroughRegion g_punch; // render-thread owned
static dxr::RmbWindowDrag g_windowDrag; // window-thread owned (WndProc)

// ── Undock launch contract state ─────────────────────────────────────────────
// Parsed once at the top of WinMain and then read-only. A second launch does
// NOT mutate it: WM_COPYDATA parses its own LaunchArgs and applies it live, so
// there is no shared mutable launch state to lock. Everything the render thread
// needs out of the launch is mirrored into an atomic below.
static dxr::LaunchArgs g_launch;
// Held for the process lifetime when this is the instance that owns the
// protocol scheme; releasing it would let a second launch open a rival window.
static HANDLE g_singleInstanceMutex = nullptr;
// A --src (local or URL) replaces the bundled butterfly.spz. For a URL the
// scene arrives seconds later on the fetch thread, so the auto-load must be
// suppressed rather than raced.
static std::atomic<bool> g_suppressBundledAutoLoad{false};
// --vh pins the virtual display height the asset was authored at. It is the
// launcher's statement about the ASSET, so it outranks the auto-fit rule (which
// only guesses from bounds) — but not the user's own zoom, which is a separate
// multiplier.
static std::atomic<bool> g_vhPinned{false};
static std::atomic<float> g_vhPinnedValue{0.0f};
// --pose=YAW,PITCH[,ZOOM] pins the ORBIT the sender was showing the asset at,
// so the undocked window opens on the same side of the object the page did
// rather than on the loader's yaw=0 anchor. Degrees, in the web SDK's
// `setPose({yaw, pitch, zoom})` convention; zoom is a multiplier on the framed
// fit. Like --vh this is a statement about how the ASSET should be presented,
// so it re-applies on every framing (see ApplyAutoFitForLoadedScene_locked).
static std::atomic<bool> g_posePinned{false};
static std::atomic<float> g_poseYawDeg{0.0f};
static std::atomic<float> g_posePitchDeg{0.0f};
static std::atomic<float> g_poseZoom{1.0f};
// --margin=<0..1> is the sender's fit margin: the fraction of the window the
// framed asset may fill. It replaces this demo's default 80% cap (see
// kAutoFitFill / AutoFitFill) so the undocked window frames the asset exactly
// as tightly as the page's tile did. --vh still wins over both.
static std::atomic<bool> g_marginPinned{false};
static std::atomic<float> g_marginValue{0.0f};
// A launch-supplied opening pose is what the user must see when the window
// appears; the idle turntable would spin off it after 10 s of nobody touching
// anything. Held until the first real user input (see AutoOrbitSuppressed and
// the WindowProc input hook that clears it).
static std::atomic<bool> g_openingPoseHeld{false};
// A WM_COPYDATA re-launch that changes only the pose/margin (same scene, no
// load to hang the framing off) sets this; the render thread re-frames.
static std::atomic<bool> g_reframeRequested{false};
// One download at a time; a second URL arriving over WM_COPYDATA while one is
// in flight is refused with a toast rather than queued.
static std::atomic<bool> g_fetchInFlight{false};
// The queued load is a --src download (a cache path): it stays out of the Library's
// Recent. Set by the fetch thread right before QueueSceneLoad, consumed by the load.
static std::atomic<bool> g_pendingLoadIsDownload{false};

// The only UI a --transparent window has: chrome is hidden by design in
// transparent mode (#833), so a download that reported nothing would be a
// window that sits empty for 20 seconds with no explanation.
static dxr::ToastState g_toast;
// ASCII in / wide out — every message this app produces is ASCII, so %hs
// widening avoids a locale dependency (same helper as the avatar demo).
static void ToastF(const char* fmt, ...) {
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    wchar_t w[224];
    swprintf(w, 224, L"%hs", buf);
    g_toast.Show(w);
}

/*!
 * DXR_LAUNCH_QUIET=1 suppresses every launch-time MessageBoxW (a refused URL,
 * a missing sibling viewer) and leaves the log line + the process exit code as
 * the whole report.
 *
 * A refusal is MODAL: the process sits there until a human clicks OK. That is
 * the right behaviour for a browser-initiated launch — nothing appeared, and
 * the user deserves to know why — but it makes the negative cases untestable
 * without a person, and an automated run that trips one leaves a dialog sitting
 * on the panel. GetEnvironmentVariableW, not getenv: the CRT's environment
 * snapshot is not the one a `set VAR=1 && app.exe` parent handed us.
 *
 * Exit codes are the machine-readable half and do not change: 2 = the launch
 * was refused, 3 = the URL belongs to a sibling viewer that is not installed.
 */
static bool LaunchQuiet() {
    wchar_t buf[16] = {};
    const DWORD n = GetEnvironmentVariableW(L"DXR_LAUNCH_QUIET", buf, 16);
    return n > 0 && n < 16 && buf[0] != L'\0' && buf[0] != L'0';
}

static void LaunchMessageBox(const std::wstring& text, UINT icon) {
    if (LaunchQuiet()) {
        LOG_WARN("DXR_LAUNCH_QUIET=1 - dialog suppressed: %ls", text.c_str());
        return;
    }
    MessageBoxW(nullptr, text.c_str(), L"DXR Splat Viewer", MB_OK | icon);
}

// Toast window-space layer resources (render-thread owned after creation).
// Sized to the chip, NOT the main HUD: RenderToastStandalone fills its whole
// texture with one pill.
static const uint32_t TOAST_TEX_W = 768;
static const uint32_t TOAST_TEX_H = 96;
static const uint32_t TOAST_FONT_BASE = TOAST_TEX_H * 11;  // ~45px glyphs in a 96px pill
static const float    TOAST_SIZE_FRACTION = 0.60f;         // of the shorter window side
static const float    TOAST_Y_FRACTION = 0.84f;
static SwapchainInfo  g_toastSwapchain;
static bool           g_hasToastSwapchain = false;
static HudRenderer    g_toastHud = {};
static bool           g_toastReady = false;
static std::vector<XrSwapchainImageVulkanKHR> g_toastSwapImages;
static std::string g_loadedFileName;
static std::mutex g_sceneMutex;
// Scenes load in the background (gs_load_queue.h): a wait animation takes the
// old scene's place until the new one is ready. Load() before the render thread starts (the
// startup scene) or on it; Pump() on the render thread between frames, under
// g_sceneMutex. g_loadingAlpha is what the chrome reads (no lock).
static GsLoadQueue g_loads;
static std::atomic<float> g_loadingAlpha{0.0f};
static std::atomic<bool> g_loaderEnded{true};  // the render thread's Shutdown() result

// Fallback vHeight when no scene is loaded or auto-fit hits a degenerate
// extent. Matches macOS demo's kDefaultVirtualDisplayHeightM (1.5m).
static constexpr float kFallbackVirtualDisplayHeightM = 1.5f;
// getMainObjectBounds bakes a 1.10x comfort margin into all three extent axes,
// so the extents we hand dxr::AutoFitVHeight are 1.10x the true object size.
// Every fill fraction below is therefore multiplied by this to cancel it and
// net a cap on the TRUE object. (Do not "fix" this by unbaking the comfort in
// getMainObjectBounds — that multiplier differs single-object vs scene and is
// shared with other legs.)
static constexpr float kBoundsComfort = 1.10f;
// Fill fraction handed to dxr::AutoFitVHeight. The shared rule's default is
// 0.80 (asset spans 80% of the viewport on its binding axis); 0.88 = 0.80 x
// 1.10 nets that 80% cap of the true object.
static constexpr float kAutoFitFill = 0.80f * kBoundsComfort;

// The fill fraction this framing should use: the launcher's --margin when it
// sent one (the page calibrated it per asset), else the 80% default. Comfort-
// compensated the same way in both cases, so --margin=0.80 and the default
// mean the same thing.
static float AutoFitFill() {
    if (g_marginPinned.load(std::memory_order_relaxed)) {
        const float m = g_marginValue.load(std::memory_order_relaxed);
        if (m > 0.0f && m <= 1.0f) return m * kBoundsComfort;
    }
    return kAutoFitFill;
}

// Cached auto-fit pose for the currently loaded scene. Reused by Reset
// so 'Space' returns to the framed pose rather than world origin — including
// the launch --pose, which IS this scene's framed pose when one was supplied.
static float g_fitCenter[3] = {0.0f, 0.0f, 0.0f};
static float g_fitVHeight   = kFallbackVirtualDisplayHeightM;
static float g_fitYaw       = 0.0f;
static float g_fitPitch     = 0.0f;
static float g_fitZoom      = 1.0f;
static std::atomic<bool> g_fitValid{false};

// Refit state (displayxr-common common/auto_fit_canvas.h). vHeight is a
// function of (content, viewport), so the CONTENT half is cached here and the
// viewport half is re-read every frame — see RefitForViewport below for why
// the load-time fit alone is not enough under the shell.
static std::atomic<float> g_fitExtentW{0.0f};  //!< content — survives viewport changes
static std::atomic<float> g_fitExtentH{0.0f};
static std::atomic<float> g_fitAspect{0.0f};   //!< viewport the current base was derived for
static dxr::AutoFitCanvas g_autoFitCanvas;     //!< runtime-resolved canvas, published post-locate
static dxr::FitTransition g_fitTransition;     //!< render-thread only

// Eased user reset (Space, double pinch): instead of snapping, the view glides
// from wherever it is to the reset pose on a critically damped spring — the
// model viewer's reset (its docs/orbit-motion.md), without the velocity it
// inherits there (this viewer has no fling). A new drag, pinch, wheel, move
// key or double-click teleport takes over mid-glide from where it is. Only the
// USER reset glides: a scene load's framing and the MCP reset_camera /
// set_camera tools stay instant (and an instant reset ends a glide).
//   DXR_GS_RESET_OMEGA=<rad/s>  spring rate (default 8: ~0.5 s to 90 %); 0 = snap.
static std::atomic<bool> g_resetEaseRequested{false};  // set with resetViewRequested by Space / double pinch
static std::atomic<bool> g_resetGlideCancel{false};    // MCP set_camera: a programmatic pose wins
static float g_resetOmega = 8.0f;
struct GsResetGlide {
    enum { kYaw, kPitch, kPosX, kPosY, kPosZ, kVH, kLogScale, kLogCamZoom, kN };
    bool active = false;
    bool camRig = false;
    float x[kN] = {}, v[kN] = {}, target[kN] = {};
    float elapsed = 0.0f;
    float lastScale = 1.0f;     // what the glide wrote last frame: a wheel changes it
    double startWheelSec = 0.0; // camera rig: g_camRigZoomLastWheelSec at the start
};
static GsResetGlide g_resetGlide;   //!< render-thread only

// Fling inertia (the model viewer's, gs_orbit_motion.h): a deliberate throw of
// the orbit, by mouse or one-hand pinch, keeps spinning and slows to a stop; a
// placed drag stops where it was put. Display rig only: on the camera rig the
// orbit eases back to neutral on release, so a throw has nowhere to coast.
// Grabbing again catches the spin; a reset, a scene load or an MCP camera tool
// ends it. Guarded by g_inputMutex. Knobs: DXR_GS_FLING=0 (off),
// DXR_GS_FLING_MOUSE=0 (pinch only), DXR_GS_FLING_TAU, DXR_GS_FLING_FRICTION,
// DXR_GS_FLING_MAX, DXR_GS_FLING_MIN_SCALE.
static gsorbit::OrbitMotion g_orbitMotion;
static constexpr float kGsOrbitPitchLimit = 1.4f;   // the shared handler's clamp, and OrbitMotion's until a scene is framed

//! The framed display-rig scene stands on a ground, and its opening pitch (OrbitPitch).
static std::atomic<bool>  g_orbitGround{false};
static std::atomic<float> g_orbitOpenPitch{0.0f};

static void LogFlingVerdict(const char* who) {
    const gsorbit::FlingVerdict& v = g_orbitMotion.lastVerdict();
    LOG_INFO("orbit: %s release -> %s: %s (%.2f rad/s, peak %.2f, travel %.2f rad)", who,
             v.fling ? "FLING" : "stop", v.reason, v.speed, v.peak, v.travel);
}

// ── The two rigs (see 3dgs_common/gs_camera_rig.h) ───────────────────────────
// Display rig (everything above): auto-fit the AABB to the virtual display and
// orbit the display around the subject. Camera rig: frame a photo-lifted scene
// through the camera it was predicted from. The rig is chosen per SCENE — a
// `camera` block in a SOG meta.json means camera rig, its absence means display
// rig — and `--rig=` overrides. g_cameraRigActive is the single live flag; when
// it is false every path below behaves exactly as it did before.
//
// THREADING. g_camRig is written only where the scene is framed
// (ApplyRigForLoadedScene_locked — the render thread, or the main thread during
// startup before that thread exists) and read on the render thread. The WINDOW
// thread touches it in exactly one place, the drag in WindowProc, and only
// through GsOrbitFromDrag / ClampOrbit, which read the shared comfort-cone
// constant and none of the object's fields — so the flag is atomic and the
// struct needs no lock. Anything new on the window thread that reads a FIELD
// does need one.
static GsRigFlags  g_rigFlags;   //!< rig flags (--rig/--fx/--size/...), parsed once in WinMain
static GsCameraRig g_camRig;     //!< resolved camera rig, valid while active
static std::atomic<bool> g_cameraRigActive{false};
static std::atomic<bool> g_roamActive{false};        //!< ... and it is a walk (gs_roam.h)
//! Eye spread the runtime last reported for this display, metres (the raw
//! channel's rawEyes[]). The camera rig's ipdFactor scales THAT, so measuring
//! it is what makes the rendered pair exactly the capture baseline instead of
//! whatever a nominal face happens to be. 0 until the first locate lands.
static float g_camRigMeasuredIpdM = 0.0f;

// ── Anchoring the camera rig's REST view to the capture camera ───────────────
//
// XrCameraRigDXR is defined against the DISPLAY: its eye displacement is the
// tracked eye measured from the panel's axis, and this panel's nominal viewer
// does not sit on that axis — it is 10 cm above the panel centre, as a seated
// viewer is. The rig faithfully renders that: at rest, with nothing tracked, it
// puts the eye 10 cm above the declared camera and shears the window to match.
// For a head-tracked scene that is exactly right. For a PHOTO it is not: the
// rest view has to be the photograph, not a synthesised viewpoint 10 cm above
// the camera that took it.
//
// So the app anchors the rest: it samples the untracked eye centroid and the
// untracked frustum centre once, then cancels both. Head motion is unaffected —
// it is a DELTA from that rest, and subtracting a constant leaves every delta
// intact. The effect is that the camera rig measures head motion FROM THE
// PHOTOGRAPH'S VIEWPOINT rather than from wherever this panel's nominal viewer
// happens to sit, which is the only reading of "the render IS the left photo"
// that survives being shown on a real display.
//
// Sampled rather than assumed, because the offset is a property of the panel
// (the display processor reports it) and no two panels agree on it.
// Render-thread only.
static bool  g_camRigRestSampled = false;           //!< the two gains below were measured
static float g_camRigRestEyeXY[2] = {0.0f, 0.0f};   //!< display-space x,y of the untracked eye centroid
static bool  g_camRigRestEyeKnown = false;          //!< an untracked centroid was seen (else: nominal viewer)
static float g_camRigRestOffC[2]  = {0.0f, 0.0f};   //!< rest eye minus the CURRENT canvas centre, metres (#162)
static bool  g_camRigRestOffValid = false;          //!< the canvas rect is known, so the offset is
static float g_camRigRestPoseGain = 1.0f;           //!< rig eye displacement per metre of that offset
static float g_camRigRestTanGain  = 0.0f;           //!< rig frustum-centre tangent per metre of that offset

// ── Camera-rig zoom and window shape ────────────────────────────────────────
// Same behaviour as the gallery's Spatial View (@displayxr/inline3d, `zoom:
// { min: 1, max: 2, relax: true }`): the wheel SCALES THE SCENE ABOUT THE FOCUS,
// never the lens, between 1x and 2x, and it eases back to 1x once the wheel has
// been idle. "A peek, not a navigation": below 1x a photo-lifted cloud shows its
// edges, and it has no support far from the capture camera.
//
// Scaling the scene by z about the pivot is the same picture as shrinking the
// RIG by 1/z about it: the camera moves to pivot/z, the eye separation and the
// head-motion gain divide by z, the convergence distance divides by z, and the
// field of view does not change. That is what is declared to the runtime, so
// the splats themselves are never rescaled.
constexpr float  kGsCameraRigZoomMin = 1.0f;
constexpr float  kGsCameraRigZoomMax = 2.0f;
constexpr double kGsCameraRigZoomIdleSec = 0.150;    //!< no wheel for this long = gesture over
constexpr float  kGsCameraRigZoomTauDragSec = 0.2f;  //!< easing toward the wheel's target
constexpr float  kGsCameraRigZoomTauRestSec = 0.6f;  //!< easing of the relax (the orbit's)
constexpr float  kGsCameraRigZoomRelaxMinRate = 0.025f;  //!< log-zoom per second floor, so it lands
//! The drag orbit relaxes too, as the gallery's does ("tilt-and-relax"): once
//! the button is up the scene eases back to the capture view with this time
//! constant. Any deviation from neutral on this rig is a peek.
constexpr float  kGsCameraRigOrbitTauRestSec = 0.6f;
constexpr float  kGsCameraRigOrbitSnapRad = 1.7453e-4f;  //!< 0.01 deg: close enough to land
static std::atomic<float>  g_camRigZoomTarget{1.0f};   //!< where the wheel asked to be
static std::atomic<float>  g_camRigZoomCur{1.0f};      //!< eased value, render thread writes
static std::atomic<bool>   g_camRigZoomRelaxing{false};
static std::atomic<double> g_camRigZoomLastWheelSec{-1.0e9};
//! Photo size of a camera-rig scene that the window has not been shaped to yet
//! (width << 16 | height; 0 = nothing pending). Set where the scene is framed,
//! posted to the window thread by the render loop.
static std::atomic<uint32_t> g_camRigAspectPending{0};
static const UINT kPhotoAspectMsg = WM_APP + 0x34;

static inline double GsSteadyNowSec() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static inline float GsClampCameraRigZoom(float z) {
    if (!(z > kGsCameraRigZoomMin)) return kGsCameraRigZoomMin;
    return (z < kGsCameraRigZoomMax) ? z : kGsCameraRigZoomMax;
}

// #100 v2: world-space content AABB for the XR_DXR_depth_budget content-bounds
// ROI (XrContentBoundsDXR). GsRenderer::getSceneBBox() is an O(N) scan over
// every splat, so it is cached once per load (CacheSceneAabbForContentRoi_locked,
// already under g_sceneMutex) instead of being re-scanned every frame. A small
// dedicated mutex (not g_sceneMutex) guards the read on the render thread so
// the per-frame ROI projection never contends with a scene load in progress.
static std::mutex g_contentAabbMutex;
static float g_contentAabbMin[3] = {0.0f, 0.0f, 0.0f};
static float g_contentAabbMax[3] = {0.0f, 0.0f, 0.0f};
static bool  g_contentAabbValid = false;

// Latest computed frames-per-second, published each frame by the render thread
// (after UpdatePerformanceStats) so the XR_DXR_mcp_tools get_status handler can
// report it without reaching into the render thread's local PerformanceStats.
static std::atomic<float> g_currentFps{0.0f};

// Viewport the auto-fit width rule frames against. Only the aspect ratio
// matters to dxr::AutoFitVHeight, so pixels and meters mix freely.
//
// The app's own client rect is NOT the viewport under the shell. A
// shell-launched app is composed into a 3D window tile the shell owns; this
// window is hidden (SW_HIDE) and is never what the user sees, and the runtime
// only resizes it to the tile later — deferred and async, once the client is
// placed. The bundled scene auto-loads during init, long before that, so this
// used to fit the 1280x720 CREATION size on every run, shell or not (the
// "viewport=1280x720 aspect=1.778" in every log). In a square tile the
// butterfly then came out ~15% oversized and overflowed the sides.
//
// So: prefer the canvas the runtime RESOLVED (XR_DXR_view_rig's raw channel —
// the shell tile under a workspace, this window's client rect standalone), and
// keep the client rect only as the bootstrap for the fit that runs before the
// first locate. RefitForViewport re-derives once the real canvas arrives.
// Returns true when the dims came from the runtime canvas (metres) rather than
// the client-rect bootstrap (pixels) — the two are not comparable numbers, only
// their aspects are, so anything logging them must say which it got.
static bool GetAutoFitViewport(float& outW, float& outH) {
    float fallbackW = (float)g_windowWidth;
    float fallbackH = (float)g_windowHeight;
    RECT client = {};
    if (g_appWindow && GetClientRect(g_appWindow, &client) &&
        client.right > client.left && client.bottom > client.top) {
        fallbackW = (float)(client.right - client.left);
        fallbackH = (float)(client.bottom - client.top);
    }
    return g_autoFitCanvas.Viewport(fallbackW, fallbackH, outW, outH);
}

// ...minus the viewer chrome (common/splat_safe_area.h). The display-rig fit frames
// against the rect under the top bar and left of the right rail (landscape) / above
// the dock (portrait), so no flat chrome sits over the scene, and the render loop
// centres the scene in it by a display-plane XY offset on the rig pose (depth is
// untouched). The chrome is laid out in client pixels at the window's DPI scale; its
// fractions apply to the runtime canvas (the same window). The rect is the chrome as
// LAID OUT, so it does not move when the chrome auto-hides in 3D. None (the whole
// window) in see-through (no chrome) or for an undock launch (`--rect`: the page tile
// framed against its full rect, and the copy must match it). The camera (photo) rig
// never uses it: its rest view IS the photograph. Every caller publishes the rect it
// used (g_viewSafe), for the vH scale and the per-frame offset.
static std::mutex g_safeMutex;
static gsdemo::SafeArea g_viewSafe;       //!< the safe rect the last fit / refit framed against
static gsdemo::SafeAreaGlide g_safeGlide; //!< render thread: the offset's eased centre

static gsdemo::SafeArea ViewSafeArea() {
    std::lock_guard<std::mutex> lock(g_safeMutex);
    return g_viewSafe;
}

static bool GetSafeFitViewport(float& outW, float& outH) {
    const bool fromCanvas = GetAutoFitViewport(outW, outH);
    float winW = (float)g_windowWidth, winH = (float)g_windowHeight;
    RECT client = {};
    if (g_appWindow && GetClientRect(g_appWindow, &client) &&
        client.right > client.left && client.bottom > client.top) {
        winW = (float)(client.right - client.left);
        winH = (float)(client.bottom - client.top);
    }
    const UINT dpi = g_appWindow ? GetDpiForWindow(g_appWindow) : 0;
    const float pxPerDp = dpi > 0 ? (float)dpi / 96.0f : 1.0f;
    // DXR_GS_BROWSER=0: no Library and no chrome, so nothing to frame around.
    static const bool s_chromeOff = [] {
        char v[8] = {};
        GetEnvironmentVariableA("DXR_GS_BROWSER", v, (DWORD)sizeof(v));
        return v[0] == '0';
    }();
    float frac[4];
    gsbrowser::chrome_content_area(winW, winH, pxPerDp, nullptr, false,
                                   !s_chromeOff && !g_launch.hasRect && !g_transparentBg.load(), frac);
    const gsdemo::SafeArea safe = gsdemo::SafeAreaFrom(frac);
    gsdemo::SafeViewport(safe, outW, outH);
    {
        std::lock_guard<std::mutex> lock(g_safeMutex);
        g_viewSafe = safe;
    }
    return fromCanvas;
}

// Fold a launch --pose into the cached framed pose (g_fitYaw/g_fitPitch/
// g_fitZoom), which is both what the first post-load frame lands on and what
// Space returns to. No-op when no --pose was supplied.
//
// SIGN CONVENTION — the two viewers rotate opposite things.
//
// The page (`inline3d-viewer.js`) leaves the camera on +Z looking at the
// origin and rotates the SUBJECT: `_pivot.rotation.set(pitch, yaw, 0, 'XYZ')`,
// i.e. R = Rx(pitch)·Ry(yaw) applied to the object. This demo does the
// opposite — the object never moves and the display rig orbits it, with the
// rig's eye at `centre + ez·(sin yaw·cos pitch, −sin pitch, cos yaw·cos pitch)`
// (the rig looks down its own −Z; see the HUD's fwd vector).
//
// Viewing an object turned by R from a fixed camera C is the same picture as
// viewing the untouched object from Rᵀ·C, and
//
//     Rᵀ·(0,0,d) = d·(−cos pitch·sin yaw,  sin pitch,  cos pitch·cos yaw)
//
// which matches this demo's eye only for yaw_rig = −yaw_page and
// pitch_rig = −pitch_page. Hence the negation on both axes. Both viewers
// upright the splats the same way first — the page with
// `mesh.quaternion.set(1,0,0,0)` (180° about X), the SPZ loader with the
// source coordinate system it now honours (#103) — so the two frames agree
// before the orbit is applied, which is what makes a shared convention
// possible at all.
//
// Zoom is a multiplier on the framed fit in both: the page scales the pivot by
// `_fitScale * _zoom`, and here the render path divides the base vHeight by
// `viewParams.scaleFactor`, so a bigger number means a bigger subject either
// way. Keeping it in scaleFactor (rather than folding it into vHeight) is what
// lets RefitForViewport move the base on a viewport change without disturbing
// it.
static void ApplyLaunchPoseToFit() {
    if (!g_posePinned.load(std::memory_order_relaxed)) return;
    constexpr float kDeg2Rad = 0.01745329252f;
    const float yawDeg = g_poseYawDeg.load(std::memory_order_relaxed);
    const float pitchDeg = g_posePitchDeg.load(std::memory_order_relaxed);
    const float zoom = g_poseZoom.load(std::memory_order_relaxed);
    g_fitYaw = -yawDeg * kDeg2Rad;
    g_fitPitch = -pitchDeg * kDeg2Rad;
    g_fitZoom = (zoom > 0.01f) ? zoom : 1.0f;
    LOG_INFO("Launch --pose applied: page yaw=%.1fdeg pitch=%.1fdeg zoom=%.3f -> "
             "rig yaw=%.1fdeg pitch=%.1fdeg scaleFactor=%.3f (mirrored: the page turns "
             "the subject, the rig orbits it)",
             yawDeg, pitchDeg, zoom,
             g_fitYaw * 57.2957795f, g_fitPitch * 57.2957795f, g_fitZoom);
    // The turntable must not spin off the opening pose while nobody has
    // touched anything. Re-armed on every framing, cleared by the first input.
    g_openingPoseHeld.store(true, std::memory_order_relaxed);
}

// #100 v2: cache the outlier-trimmed scene bbox (the FULL loaded scene, not
// getMainObjectBounds' single-object floor) for the content-bounds ROI
// projected every frame. Independent of which rig frames the scene and of
// whether the auto-fit flood-fill succeeds — the depth budget's ROI is a
// property of the CONTENT, so the camera rig owes it just as much as the
// display rig, which is why it is its own function.
// Caller must hold g_sceneMutex.
static void CacheSceneAabbForContentRoi_locked() {
    float aabbMin[3], aabbMax[3];
    bool aabbOk = g_gsRenderer.getSceneBBox(aabbMin, aabbMax);
    std::lock_guard<std::mutex> aabbLock(g_contentAabbMutex);
    g_contentAabbValid = aabbOk;
    if (aabbOk) {
        for (int i = 0; i < 3; i++) {
            g_contentAabbMin[i] = aabbMin[i];
            g_contentAabbMax[i] = aabbMax[i];
        }
    }
}

// Compute robust scene bounds (5th–95th percentile per axis) and stage
// new display-rig pose + vHeight on g_inputState. Display orientation is
// kept identity (forward = world −Z): splats have no canonical front, and
// any heuristic (PCA, etc.) can pick the wrong side; the user can rotate
// with mouse drag from a predictable starting pose.
// Caller must hold g_sceneMutex (we read pickData_ from the renderer).
//
// The DISPLAY-rig half of the framing: ApplyRigForLoadedScene_locked below is
// what every load path actually calls.
// The bounds the current --fit mode frames, and the comfort model it frames
// them with. Both legs cache two candidate bounds at load; this picks.
static const GsFitBounds& ActiveFitBounds() {
    return (g_rigFlags.fitMode == GsFitMode::Legacy) ? g_gsRenderer.fitBoundsLegacy()
                                                     : g_gsRenderer.fitBounds();
}

static GsFitComfort ActiveFitComfort() {
    GsFitComfort c;
    if (g_rigFlags.hasFitDisparity) c.maxDisparityVH = g_rigFlags.fitDisparityVH;
    return c;
}

//! Run the display-rig fit for a viewport, in whichever mode is selected.
//! `legacy`/`flood` differ only in WHICH bounds they frame — both keep the old
//! flat x/y rule; `depth` additionally lets the disparity budget bound it.
static GsFitFrameResult RunFit(const GsFitBounds& bounds,
                               float viewportW, float viewportH,
                               float yaw, float pitch) {
    GsFitFrameResult r = GsFitFrameEx(bounds, viewportW, viewportH, AutoFitFill(),
                                      yaw, pitch, ActiveFitComfort());
    if (g_rigFlags.fitMode != GsFitMode::Depth && r.valid) {
        r.vHeight = r.vHeightFlat;
        r.boundBy = (r.screenH > 0.0f && viewportH > 0.0f &&
                     (r.screenW * viewportH / viewportW) > r.screenH) ? "width" : "height";
        r.depthBudgetSatisfied = true;
    }
    return r;
}

static const char* FitModeName() {
    switch (g_rigFlags.fitMode) {
        case GsFitMode::Legacy: return "legacy";
        case GsFitMode::Flood:  return "flood";
        default:                return "depth";
    }
}

static const char* FitSourceName(GsBoundsSource s) {
    switch (s) {
        case GsBoundsSource::FloodFillObject: return "flood/object";
        case GsBoundsSource::FloodFillScene:  return "flood/scene";
        case GsBoundsSource::Percentile:      return "percentile";
        default:                              return "none";
    }
}

static void ApplyAutoFitForLoadedScene_locked() {
    CacheSceneAabbForContentRoi_locked();

    // Measured at LOAD by the shared module, on the same post-cull point set
    // on every platform — the change that makes this arm and the macOS/Android
    // one frame a scene the same way. They used to disagree by 47%.
    const GsFitBounds& bounds = ActiveFitBounds();
    const bool ok = bounds.valid;
    GsFitFrameResult fr;
    if (ok) {
        g_fitCenter[0] = bounds.center[0];
        g_fitCenter[1] = bounds.center[1];
        g_fitCenter[2] = bounds.center[2];
        for (int k = 0; k < 3; k++) g_boundsCenter[k] = bounds.center[k];
        g_boundsCenterValid = true;
        // Shared width-aware rule (displayxr-common common/auto_fit.h):
        // vHeight = max(H, W / aspect) / fill — the scene caps at `fill` of
        // the viewport in BOTH axes, so a wide scene no longer overflows
        // horizontally. See kAutoFitFill for why fill is 0.88, not 0.80.
        float viewportW = 0.0f, viewportH = 0.0f;
        const bool fromCanvas = GetSafeFitViewport(viewportW, viewportH);
        const float fill = AutoFitFill();
        // Fit at the pose the viewer will be at: yaw 0, or a bundled sample's
        // opening turn (sample_splats.h), pitch 0.
        const float openYaw = gsbrowser::SampleOpenYawRad(g_loadedFileName.c_str());
        fr = RunFit(bounds, viewportW, viewportH, openYaw, 0.0f);
        // The fit ran on the safe rect: its vH spans the safe height, the rig's the window's.
        const gsdemo::SafeArea fitSafe = ViewSafeArea();
        float vh = fr.valid ? fr.vHeight * gsdemo::SafeVHeightScale(fitSafe) : 0.0f;
        // Degenerate scene (all splats in a thin slice) — fall back to a
        // sensible vHeight rather than failing the fit. Mirrors macOS:1399.
        if (!(vh > 1e-3f)) vh = kFallbackVirtualDisplayHeightM;
        // --vh wins over the guess. The launcher knows the metres the asset was
        // authored at; auto-fit only infers them from the bounding box, so
        // letting the fit overwrite an explicit --vh would silently discard the
        // one number the caller actually knew.
        if (g_vhPinned.load(std::memory_order_relaxed)) {
            const float pinned = g_vhPinnedValue.load(std::memory_order_relaxed);
            if (pinned > 1e-3f) {
                LOG_INFO("Auto-fit vHeight %.3f overridden by --vh=%.3f", vh, pinned);
                vh = pinned;
            }
        }
        g_fitVHeight = vh;
        // Cache the CONTENT half of the fit (extents are scene properties) and
        // the viewport this base was derived for, so RefitForViewport can
        // re-derive on an aspect change without re-measuring the splats.
        g_fitExtentW.store(fr.screenW, std::memory_order_relaxed);
        g_fitExtentH.store(fr.screenH, std::memory_order_relaxed);
        g_fitAspect.store((viewportH > 0.0f) ? (viewportW / viewportH) : 0.0f,
                          std::memory_order_relaxed);
        // A load lands the base immediately — the framing IS the load's result,
        // so there is nothing to animate away from.
        g_fitTransition.start(vh, vh, 0.0f);
        // Anchor at yaw=0 and trust the loader's RUB convention (PLY loader
        // converts RDF+X-mirror → RUB at load time; SPZ is RUB-native and
        // SuperSplat-authored scenes already face −Z at yaw=0). Matches
        // macOS:1407 — the user can drag with LMB if a particular asset's
        // authored orientation is off.
        //
        // ...unless the launcher told us which side it was showing. --pose is
        // the page's own orbit, and the two conventions are MIRRORED: the web
        // viewer rotates the SUBJECT (`_pivot.rotation.set(pitch, yaw, 0,
        // 'XYZ')` with a fixed camera on +Z), while this demo rotates the
        // CAMERA rig about the subject. Turning the object +yaw and turning
        // the camera +yaw show opposite sides, so the sign flips on both axes
        // — see ApplyLaunchPoseToFit.
        // A bundled sample authored side-on opens on its three-quarter view
        // (sample_splats.h); a launch --pose still wins.
        g_fitYaw = openYaw;
        g_fitPitch = 0.0f;
        g_fitZoom = 1.0f;
        ApplyLaunchPoseToFit();
        LOG_INFO("Fit: mode=%s bounds=%s center=(%.3f, %.3f, %.3f) "
                 "screen=(%.3f, %.3f) depth=%.3f viewport=%.3fx%.3f (%s) "
                 "bound=%s fill=%.2f%s vHeight=%.3f (flat %.3f, depth asks %.3f) "
                 "shift=%.3f budgetOK=%s yaw=%.0fdeg safe=x%.3f..%.3f y%.3f..%.3f",
                 FitModeName(), FitSourceName(bounds.source),
                 bounds.center[0], bounds.center[1], bounds.center[2],
                 fr.screenW, fr.screenH, fr.screenD,
                 viewportW, viewportH, fromCanvas ? "runtime canvas, m" : "client rect, px",
                 fr.boundBy, fill,
                 g_marginPinned.load(std::memory_order_relaxed) ? " (--margin)" : "",
                 vh, fr.vHeightFlat, fr.vHeightDepth, fr.pivotDepthShift,
                 fr.depthBudgetSatisfied ? "yes" : "NO", g_fitYaw * 57.2957795f,
                 fitSafe.x0, fitSafe.x1, fitSafe.y0, fitSafe.y1);
    } else {
        LOG_WARN("Fit: mode=%s found no bounds to frame — falling back to vHeight %.3f",
                 FitModeName(), kFallbackVirtualDisplayHeightM);
    }
    g_fitValid.store(ok);

    std::lock_guard<std::mutex> lock(g_inputMutex);
    g_inputState.cameraPosX = ok ? g_fitCenter[0] : 0.0f;
    g_inputState.cameraPosY = ok ? g_fitCenter[1] : 0.0f;
    g_inputState.cameraPosZ = ok ? g_fitCenter[2] : 0.0f;
    g_inputState.yaw = ok ? g_fitYaw : 0.0f;
    g_inputState.pitch = ok ? g_fitPitch : 0.0f;
    g_inputState.viewParams.virtualDisplayHeight = ok ? g_fitVHeight : kFallbackVirtualDisplayHeightM;
    // Zoom lives here, not in vHeight — see ApplyLaunchPoseToFit. 1.0 when no
    // --pose was supplied, i.e. exactly the previous behavior.
    g_inputState.viewParams.scaleFactor = ok ? g_fitZoom : 1.0f;

    // Per-format orientation correction is now done at load time (PLY loader
    // converts RDF+X-mirror → canonical RUB; SPZ loader uses RUB natively).
    // Renderer's GsRenderer::updateUniforms negates the Y row of proj_mat to
    // match the +Y-up convention. No runtime view-stage flips needed.

    // Route the first post-load frame through the same reset path Space uses,
    // so app-start view params (perspectiveFactor, scaleFactor, etc.) match
    // the Space-reset state.
    g_inputState.resetViewRequested = true;

    // Treat scene load as a fresh user interaction so the auto-orbit idle
    // timer restarts. Without this, an asset loaded after the 10s idle
    // threshold starts rotating immediately on first display.
    {
        using namespace std::chrono;
        g_inputState.lastInputTimeSec = (double)duration_cast<microseconds>(
            high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
        g_inputState.animationActive = false;
    }
}

//! How far the orbit may tilt, for a leg limit of `limit` radians: a scene that stands on a
//! ground is not seen from below on the display rig (gs_roam.h GsSceneHasGround). The
//! camera rig, a walk's look included, keeps the limit both ways.
static gsorbit::PitchRange OrbitPitch(float limit) {
    if (g_cameraRigActive.load(std::memory_order_relaxed)) return gsorbit::OrbitPitchRange(limit, false, 0.0f);
    return gsorbit::OrbitPitchRange(limit, g_orbitGround.load(), g_orbitOpenPitch.load());
}

// Frame the freshly-loaded scene with whichever rig it asked for.
//
// This is the ONE place the choice is made, so every load path (startup, the
// Open dialog, drag-and-drop, the URL fetch, the MCP tool) agrees. Camera rig
// when the scene declared a capture camera (or --rig=camera supplied one),
// display rig otherwise — and a camera rig that cannot be resolved falls back
// to the display rig with a WARN rather than inventing intrinsics.
// Caller must hold g_sceneMutex (same contract as ApplyAutoFitForLoadedScene_locked).
// Called through ApplyRigForLoadedScene_locked (a load) or SwitchRig_locked (the
// chrome's Object | Scene switch), below.
// `cam` frames the view: the file's `camera` for the opening (default) view, or a
// viewpoint's block (gs_viewpoints.h).
static void ApplyRigForCamera_locked(const GsSceneCamera& cam, bool isDefaultView) {
    g_roamActive.store(false);  // any framing ends a walk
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
    g_photoScene.store(GsIsPhotoScene(g_gsRenderer.sceneCamera(), sig), std::memory_order_relaxed);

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
            g_cameraRigActive.store(true, std::memory_order_relaxed);
            g_viewPlaced.store(false, std::memory_order_relaxed);
            // The content ROI is still owed to the depth budget; only the
            // FRAMING half of ApplyAutoFitForLoadedScene_locked is skipped.
            CacheSceneAabbForContentRoi_locked();
            g_fitValid.store(false);          // nothing to return to but the rest pose
            // The rest anchor is a property of (panel, rig): a new camera rig
            // must re-sample it rather than inherit the previous scene's.
            g_camRigRestSampled = false;
            g_camRigRestOffValid = false;
            g_camRigZoomTarget.store(1.0f);
            g_camRigZoomCur.store(1.0f);
            g_camRigZoomRelaxing.store(false);
            if (g_camRig.width > 0 && g_camRig.height > 0 &&
                g_camRig.width < 65536 && g_camRig.height < 65536) {
                g_camRigAspectPending.store(((uint32_t)g_camRig.width << 16) | (uint32_t)g_camRig.height);
            }
            g_camRigRestPoseGain = 1.0f;
            g_camRigRestTanGain = 0.0f;

            {
                std::lock_guard<std::mutex> lock(g_inputMutex);
                g_inputState.yaw = 0.0f;      // the orbit is the SCENE's, and rest is 0
                g_inputState.pitch = 0.0f;
                g_inputState.cameraPosX = g_camRig.restPosition[0];
                g_inputState.cameraPosY = g_camRig.restPosition[1];
                g_inputState.cameraPosZ = g_camRig.restPosition[2];
                g_inputState.viewParams.scaleFactor = 1.0f;
                g_inputState.transitioning = false;
                g_inputState.animationActive = false;
                // The idle turntable is a display-rig gesture: a photo-lifted
                // scene has no support more than ~15 deg off the capture axis,
                // so spinning it shows floaters, not the subject. macOS clears
                // animateEnabled here; this arm cannot, because the Space-reset
                // path re-asserts it (see the render loop) — AutoOrbitSuppressed
                // holds it off instead, the same outcome through this arm's own
                // existing gate.
                using namespace std::chrono;
                g_inputState.lastInputTimeSec = (double)duration_cast<microseconds>(
                    high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
            }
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
    g_cameraRigActive.store(false, std::memory_order_relaxed);
    g_viewPlaced.store(false, std::memory_order_relaxed);
    ApplyAutoFitForLoadedScene_locked();

    // A view that names its viewpoint (a viewpoint entry, or a `camera` with rig
    // "display" and a rest pose) lands exactly on it: the shared rule
    // (gs_viewpoints.h GsDisplayRigPlacement), the same on every leg. The
    // auto-fit above queued a reset to g_fit*; the placement just moves g_fit*.
    GsDisplayViewPose dv;
    if (GsDisplayRigPlacement(cam, isDefaultView, ViewDisplayHeightM(), ViewNominalZ(), dv,
                              g_boundsCenterValid ? g_boundsCenter : nullptr)) {
        for (int i = 0; i < 3; i++) g_fitCenter[i] = dv.center[i];
        g_fitYaw = dv.yaw;
        g_fitPitch = dv.pitch;
        g_fitZoom = 1.0f;
        if (dv.vHeight > 1e-4f) {
            g_fitVHeight = dv.vHeight;
            g_fitTransition.start(dv.vHeight, dv.vHeight, 0.0f);
            g_viewPlaced.store(true, std::memory_order_relaxed);
        }
        g_fitValid.store(true);
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            g_inputState.cameraPosX = dv.center[0];
            g_inputState.cameraPosY = dv.center[1];
            g_inputState.cameraPosZ = dv.center[2];
            g_inputState.yaw = dv.yaw;
            g_inputState.pitch = dv.pitch;
            g_inputState.viewParams.virtualDisplayHeight = g_fitVHeight;
            g_inputState.viewParams.scaleFactor = 1.0f;
            g_inputState.resetViewRequested = true;  // the same path a load takes
        }
        LOG_INFO("Display rig: placed on the %s: centre (%.3f, %.3f, %.3f) yaw %.1fdeg "
                 "pitch %.1fdeg vHeight %.3f", isDefaultView ? "opening viewpoint" : "viewpoint",
                 dv.center[0], dv.center[1], dv.center[2], dv.yaw * 57.2957795f,
                 dv.pitch * 57.2957795f, g_fitVHeight);
    }
    // Calm it when its visible background lies far behind the display (gs_comfort.h).
    float ipd = GsDisplayRigFileIpd(cam), parallax = GsDisplayRigFileParallax(cam);
    const GsComfortResult calm = GsCalmDisplayRig(
        g_gsRenderer.sceneMeasurements().depthSamples, g_fitCenter, g_fitYaw, g_fitPitch,
        g_fitVHeight, ViewDisplayHeightM(), ViewNominalZ(), ipd, parallax);
    g_displayFileIpd.store(ipd, std::memory_order_relaxed);
    g_displayFileParallax.store(parallax, std::memory_order_relaxed);
    LOG_INFO("Display rig: visible background %.3f behind the display (%.2f deg at full depth), "
             "ipd %.2f parallax %.2f", calm.backgroundM, calm.separationDeg, ipd, parallax);
    g_orbitGround.store(GsSceneHasGround(g_gsRenderer.sceneCamera(), g_gsRenderer.sceneMeasurements()));
    g_orbitOpenPitch.store(g_fitPitch);
    const gsorbit::PitchRange range = OrbitPitch(kGsOrbitPitchLimit);
    {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        g_orbitMotion.setPitchRange(range);  // a fling eases into the same ends
    }
    LOG_INFO("Orbit: %s, pitch %.0f..%.0f deg", g_orbitGround.load() ? "stands on a ground" : "no ground",
             range.min * 57.2957795f, range.max * 57.2957795f);
}

// The chrome's View switch (Object | Scene): a scene the waterfall framed with the
// CAMERA rig on its own (a photo-lifted scene, or one that declared its capture
// camera) can be switched to the DISPLAY rig and back. Only offered when the camera
// rig won by itself: forcing a camera rig onto an object scan would invent
// intrinsics for it. The command line's --rig still decides the first framing of
// every load (g_cliRigFlags is restored on each one).
static GsRigFlags g_cliRigFlags;                     //!< g_rigFlags as parsed in WinMain
static std::atomic<bool> g_sceneRigAvailable{false}; //!< the loaded scene can take either rig

// Roaming (gs_roam.h): the Scene choice of a scene no camera stands in. It drives
// g_camRig, one pose per frame, so everything the camera rig does applies; yaw and
// pitch are where the user LOOKS, not an orbit of the scene. All but the atomics
// (g_roamActive is up with g_cameraRigActive) under g_sceneMutex.
static std::atomic<float> g_roamGrow{1.0f};          //!< wheel, consumed by the render thread
static GsRoamer g_roamer;
static std::shared_ptr<const GsWalkScene> g_roamScene;
static float g_roamEyeScale = 1.0f;
//! A click in the walk, for the render thread: 0 none, 1 walk there, 2 run (double-click).
static std::atomic<int> g_roamClick{0};
static std::atomic<float> g_roamClickX{0.0f}, g_roamClickY{0.0f};  //!< -1..1, y up

static void RoamEnter_locked();
static void RoamStep_locked(InputState& in, bool reset, float dt);
static bool SceneRigAvailable_locked() {
    // Not for a photo that names its camera: it has one right framing (GsHasCaptureCamera).
    return (g_cameraRigActive.load(std::memory_order_relaxed) && !g_roamActive.load() &&
            !GsHasCaptureCamera(g_gsRenderer.sceneCamera())) ||
           g_gsRenderer.sceneMeasurements().walk != nullptr;
}

// Every load path (startup, the dialogs, the Library, drag-and-drop, the URL fetch,
// the MCP tool, a re-frame) frames through here. Caller must hold g_sceneMutex.
// What the loaded scene's file says about its capture camera (gs_capture_info.h),
// for the Info panel: set at load (any thread, under g_sceneMutex), read by the
// panel's twice-a-second rebuild, hence its own lock.
static std::mutex g_captureInfoMutex;
static std::vector<std::string> g_captureInfoLines;

static dxr_rig_display_info ViewRigInfo() {
    dxr_rig_display_info info = {};
    info.physical_height_m = ViewDisplayHeightM() > 0.0f ? ViewDisplayHeightM() : 0.2f;
    info.nominal_distance_m = ViewNominalZ() > 0.0f ? ViewNominalZ() : 0.5f;
    std::lock_guard<std::mutex> lock(g_inputMutex);
    info.aspect = (g_windowHeight > 0) ? (float)g_windowWidth / (float)g_windowHeight : 1.0f;
    return info;
}

// Frame view `i` now, with no move. Caller holds g_sceneMutex, not g_inputMutex.
static void ApplyView_locked(int i) {
    const GsSceneCamera& scene = g_gsRenderer.sceneCamera();
    g_rigFlags = g_views.Flags(scene, i, g_cliRigFlags);
    ApplyRigForCamera_locked(g_views.Camera(scene, i), GsViewpoints::IsDefault(scene, i));
    g_sceneRigAvailable.store(SceneRigAvailable_locked(), std::memory_order_relaxed);
    g_views.nav.SetCurrent(i);
}

// Step to view `target` with the move the two views call for (gs_viewpoints.h).
// Render thread; caller holds g_sceneMutex, not g_inputMutex.
static void GoToView_locked(int target, const char* why) {
    const bool camRig = g_cameraRigActive.load(std::memory_order_relaxed);
    float yaw = 0.0f, pitch = 0.0f;
    {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        yaw = g_inputState.yaw;
        pitch = g_inputState.pitch;
    }
    float curQ[4];
    if (camRig) for (int k = 0; k < 4; k++) curQ[k] = g_camRig.restRotation[k];
    else GsQuatFromYawPitch(yaw, pitch, curQ);
    if (g_roamActive.load()) yaw = pitch = 0.0f;  // a look, already in the rig: no orbit to unwind
    const dxr_rig_display_info info = ViewRigInfo();
    if (g_views.Begin(target, g_gsRenderer.sceneCamera(), g_cliRigFlags, camRig, curQ, info, yaw,
                      pitch, why))
        ApplyView_locked(target);
}

// The authoring aid (P): the current pose as a ready-to-paste `views` entry.
static void PrintViewEntry_locked() {
    const std::string id = "view-" + std::to_string(g_views.nav.Count() + 1);
    InputState in;
    {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        in = g_inputState;
    }
    std::string json;
    if (g_cameraRigActive.load(std::memory_order_relaxed) && g_camRig.valid) {
        const bool roaming = g_roamActive.load();  // the look is already in the rig
        json = GsCameraRigViewEntry(g_camRig, roaming ? 0.0f : in.yaw, roaming ? 0.0f : in.pitch, id);
    } else {
        const float centre[3] = {in.cameraPosX, in.cameraPosY, in.cameraPosZ};
        const float vh = in.viewParams.virtualDisplayHeight /
                         (in.viewParams.scaleFactor > 0.0f ? in.viewParams.scaleFactor : 1.0f);
        json = GsDisplayRigViewEntry(centre, in.yaw, in.pitch, vh, ViewDisplayHeightM(), ViewNominalZ(), id);
    }
    LOG_INFO("--- views entry (paste into extras.displayxr.views) ---\n%s\n---", json.c_str());
    ToastF("View printed to the log");
}

// The Library's places (desktop_places.h): samples, Recent, folders, thumbnails.
static gsbrowser::DesktopPlaces g_places;
// The Library's picture of a user scene, made the first time it opens (gs_thumbnail.h):
// armed by a load (under g_sceneMutex, any thread), rendered by the render thread.
static GsThumbnailMaker g_thumb;

static void ApplyRigForLoadedScene_locked() {
    g_rigFlags = g_cliRigFlags;
    ApplyRigForCamera_locked(g_gsRenderer.sceneCamera(), true);
    g_sceneRigAvailable.store(SceneRigAvailable_locked(), std::memory_order_relaxed);
    const GsSceneCamera& cam = g_gsRenderer.sceneCamera();
    {
        GsRigResolveInput in;
        in.measurements = &g_gsRenderer.sceneMeasurements();
        g_views.OnLoad(cam, g_cliRigFlags, g_lastPhotoSig,
                       g_cameraRigActive.load(std::memory_order_relaxed), g_camRig, g_fitVHeight,
                       ViewDisplayHeightM(), ViewNominalZ(), in);
    }
    if (g_cliRigFlags.roam) RoamEnter_locked();
    {
        std::lock_guard<std::mutex> lk(g_captureInfoMutex);
        g_captureInfoLines = GsCaptureInfoLines(cam);
    }
    // A photo-lifted scene opens with a chip naming its capture camera.
    const std::string chip = GsCaptureChip(cam);
    if (!chip.empty()) g_toast.Show(dxr::WideFromUtf8(chip), 4.0f);
    // A user scene opened for the first time: the Library's picture of it, once it settles
    // (gs_thumbnail.h). A bundled sample has its own; any other load replaces a pending one.
    {
        const std::string& p = g_gsRenderer.scenePath();
        g_thumb.arm(p.empty() || g_places.IsSample(p) ? std::string() : g_places.ThumbnailCachePath(p));
    }
}

// Caller must hold g_sceneMutex and NOT g_inputMutex (the framing takes it).
static void SwitchRig_locked(bool sceneRig) {
    if (!g_sceneRigAvailable.load(std::memory_order_relaxed) ||
        sceneRig == g_cameraRigActive.load(std::memory_order_relaxed)) {
        return;
    }
    if (sceneRig && g_gsRenderer.sceneMeasurements().walk) {
        g_views.trans.Cancel();
        RoamEnter_locked();
        return;
    }
    g_rigFlags.hasRig = true;
    g_rigFlags.rig = sceneRig ? GsRigKind::Camera : GsRigKind::Display;
    // The current viewpoint's block, re-framed with the other rig.
    g_views.trans.Cancel();
    const int cv = g_views.nav.Current();
    const GsSceneCamera& scene = g_gsRenderer.sceneCamera();
    ApplyRigForCamera_locked(g_views.Camera(scene, cv), GsViewpoints::IsDefault(scene, cv));
    LOG_INFO("Rig switched to %s from the chrome",
             g_cameraRigActive.load(std::memory_order_relaxed) ? "camera (Scene)" : "display (Object)");
}

static void RoamPlace_locked() {
    const GsRoamRig r = g_roamer.Rig(ViewDisplayHeightM(), ViewNominalZ());
    GsRoamToCameraRig(r, g_camRig);
    g_roamEyeScale = r.eyeScale;
}

static void RoamEnter_locked() {
    g_roamScene = g_gsRenderer.sceneMeasurements().walk;
    if (!g_roamScene) return;
    g_roamer.Enter(g_roamScene->grid, g_roamScene->spot);
    g_roamGrow.store(1.0f);
    g_camRig = GsCameraRig();
    g_camRig.focusSource = "roaming";
    RoamPlace_locked();
    g_fitValid.store(false);
    g_viewPlaced.store(false, std::memory_order_relaxed);
    g_camRigRestSampled = false;
    g_camRigRestOffValid = false;
    g_camRigZoomTarget.store(1.0f);
    g_camRigZoomCur.store(1.0f);
    g_camRigZoomRelaxing.store(false);
    {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        g_inputState.yaw = g_roamScene->spot.yaw;
        g_inputState.pitch = 0.0f;
        g_inputState.viewParams.scaleFactor = 1.0f;
        g_inputState.transitioning = false;
        g_inputState.animationActive = false;
    }
    g_roamActive.store(true);
    g_cameraRigActive.store(true, std::memory_order_relaxed);
    const float* e = g_roamer.Eye();
    LOG_INFO("Roaming: eye (%.3f, %.3f, %.3f), eye height %.3f, enclosure %.2f, plane at %.3f, eye scale %.3f",
             e[0], e[1], e[2], g_roamScene->grid.EyeHeight(), g_roamScene->spot.enclosure,
             g_roamer.Convergence(), g_roamEyeScale);
}

// One frame: consumes the look, the keys and the wheel, and leaves `in` without an orbit.
static void RoamStep_locked(InputState& in, bool reset, float dt) {
    if (!g_roamScene) return;
    if (reset) {
        g_roamer.Enter(g_roamScene->grid, g_roamScene->spot);
        in.yaw = g_roamScene->spot.yaw;
        in.pitch = 0.0f;
    }
    g_roamer.Grow(g_roamGrow.exchange(1.0f));
    GsRoamInput m;
    m.forward = (in.keyW ? 1.0f : 0.0f) - (in.keyS ? 1.0f : 0.0f) + in.padMoveY;
    m.right = (in.keyD ? 1.0f : 0.0f) - (in.keyA ? 1.0f : 0.0f) + in.padMoveX;
    m.up = (in.keyE ? 1.0f : 0.0f) - (in.keyQ ? 1.0f : 0.0f) + in.padAscend - in.padDescend;
    m.fast = GetForegroundWindow() == g_appWindow && (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    m.yaw = in.yaw;
    m.pitch = in.pitch;
    if (const int click = reset ? 0 : g_roamClick.exchange(0))
        g_roamer.WalkTo(g_roamScene->grid, g_roamClickX.load(), g_roamClickY.load(),
                        (float)g_windowWidth / (float)(g_windowHeight ? g_windowHeight : 1), click == 2);
    g_roamer.Follow(g_roamScene->grid, m, dt);
    in.yaw = m.yaw;
    g_roamer.Step(g_roamScene->grid, m, dt);
    RoamPlace_locked();
}

// Re-derive the base vHeight when the viewport's ASPECT changes, and animate
// the move. Render thread only.
//
// This is what makes the load-time fit correct under the shell. The scene
// auto-loads during init, before the first xrLocateViews, so the only viewport
// available then is this window's own client rect — which under a workspace is
// the hidden creation-size window, not the tile the user sees. The first
// located frame publishes the real canvas, the aspect gate sees it differ from
// the bootstrap one, and the fit lands on the tile. The same path handles a
// live 3D-window resize, which mis-framed identically before.
//
// Only the BASE moves: the render path computes rigVH = virtualDisplayHeight /
// scaleFactor, so the user's zoom stays relative (2x of the old fit becomes 2x
// of the new one) and orbit/pivot are untouched. A viewport change is not a
// request to undo deliberate user state — recentring belongs on Space.
static void RefitForViewport(float dtSeconds) {
    if (!g_fitValid.load(std::memory_order_relaxed)) {
        return;
    }
    // A pinned --vh is an absolute statement in metres, so it does not follow
    // the viewport. Returning before the transition update also leaves the
    // load-time value in place rather than animating away from it. A display rig
    // placed on a stored viewpoint is the same kind of statement (its size is
    // the pose's).
    if (g_vhPinned.load(std::memory_order_relaxed) || g_viewPlaced.load(std::memory_order_relaxed)) {
        return;
    }
    // These are now the POSE-PROJECTED on-screen extents the last fit
    // produced, kept only as a "has a fit ever run" guard — the refit
    // re-derives from the cached bounds, not from them.
    const float extW = g_fitExtentW.load(std::memory_order_relaxed);
    const float extH = g_fitExtentH.load(std::memory_order_relaxed);
    if (!(extH > 0.0f) || !(extW > 0.0f)) {
        return;
    }

    float vpW = 0.0f, vpH = 0.0f;
    const bool fromCanvas = GetSafeFitViewport(vpW, vpH);
    const float aspect = (vpH > 0.0f) ? (vpW / vpH) : 0.0f;
    if (dxr::AutoFitAspectChanged(g_fitAspect.load(std::memory_order_relaxed), aspect)) {
        // Re-run the WHOLE fit against the cached bounds, not a flat rule
        // against cached extents: the depth term reads all three axes and the
        // pose, so re-deriving flat here would drop it on every resize.
        float refitYaw = 0.0f, refitPitch = 0.0f;
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            refitYaw = g_inputState.yaw;
            refitPitch = g_inputState.pitch;
        }
        const GsFitFrameResult fr = RunFit(ActiveFitBounds(), vpW, vpH, refitYaw, refitPitch);
        const float vh = fr.valid ? fr.vHeight * gsdemo::SafeVHeightScale(ViewSafeArea()) : 0.0f;
        if (vh > 1e-3f) {
            // Retarget rather than restart: a resize that settles in two steps
            // must not snap back to where it started.
            g_fitTransition.start(g_fitTransition.value(), vh);
            const float prev = g_fitVHeight;
            g_fitAspect.store(aspect, std::memory_order_relaxed);
            g_fitVHeight = vh;  // Space-reset target follows the live viewport
            g_fitExtentW.store(fr.screenW, std::memory_order_relaxed);
            g_fitExtentH.store(fr.screenH, std::memory_order_relaxed);
            LOG_INFO("Fit refit: mode=%s viewport=%.3fx%.3f (%s) aspect=%.3f bound=%s "
                     "base %.3f -> %.3f (flat %.3f, depth asks %.3f, budgetOK=%s; "
                     "zoom preserved)",
                     FitModeName(), vpW, vpH,
                     fromCanvas ? "runtime canvas, m" : "client rect, px", aspect,
                     fr.boundBy, prev, vh, fr.vHeightFlat, fr.vHeightDepth,
                     fr.depthBudgetSatisfied ? "yes" : "NO");
        }
    }

    float animated = 0.0f;
    if (g_fitTransition.update(dtSeconds, &animated)) {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        g_inputState.viewParams.virtualDisplayHeight = animated;
    }
}

// ============================================================================
// Agent tools (XR_DXR_mcp_tools, #66) — dispatch, wired to the Windows viewer
// ============================================================================
//
// Windows port of the macOS build's HandleMcpToolCall. RegisterAgentTools()
// (windows/xr_session.cpp) declares the appId + tools and installs this as
// xr.mcpToolHandler; displayxr-common's shared PollEvents (v2.1.0 / #18) then
// fetches the call args, invokes this to map (toolName, argsJson) -> resultJson,
// and submits the result — so this must NOT call xrGetMCPToolCallArgsDXR /
// xrSubmitMCPToolResultDXR itself. It runs on the render thread (from
// PollEvents), so it mutates g_inputState under g_inputMutex and touches the
// renderer/scene state under g_sceneMutex — the same locks the render loop uses.
// The tool set, descriptions, schemas, and result JSON key shapes are identical
// to macOS (macos/main.mm).

static constexpr float kMcpRad2Deg   = 57.2957795f;
static constexpr float kMcpDeg2Rad   = 0.0174532925f;
static constexpr float kMcpMaxPitchRad = 1.5f;  // OrbitPitch adds the ground

// Find the value position of `"key" :` in a flat JSON object. Returns nullptr if
// absent. Does not handle keys nested inside sub-objects or string values — the
// registered schemas keep all arguments top-level.
static const char* JsonFindValue(const char* json, const char* key) {
    char quoted[96];
    snprintf(quoted, sizeof(quoted), "\"%s\"", key);
    const char* p = json;
    while ((p = strstr(p, quoted)) != nullptr) {
        const char* q = p + strlen(quoted);
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q == ':') {
            q++;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            return q;
        }
        p = q;
    }
    return nullptr;
}

static bool JsonGetNumber(const char* json, const char* key, double* out) {
    const char* v = JsonFindValue(json, key);
    if (!v) return false;
    char* end = nullptr;
    double d = strtod(v, &end);
    if (end == v) return false;
    *out = d;
    return true;
}

static bool JsonGetBool(const char* json, const char* key, bool* out) {
    const char* v = JsonFindValue(json, key);
    if (!v) return false;
    if (strncmp(v, "true", 4) == 0)  { *out = true;  return true; }
    if (strncmp(v, "false", 5) == 0) { *out = false; return true; }
    return false;
}

// Extract + unescape a JSON string value. Handles the standard escapes and BMP
// \uXXXX (encoded back to UTF-8; surrogate halves degrade to '?').
static bool JsonGetString(const char* json, const char* key, std::string* out) {
    const char* v = JsonFindValue(json, key);
    if (!v || *v != '"') return false;
    out->clear();
    for (const char* c = v + 1; *c; c++) {
        if (*c == '"') return true;
        if (*c != '\\') { out->push_back(*c); continue; }
        c++;
        switch (*c) {
            case '"':  out->push_back('"');  break;
            case '\\': out->push_back('\\'); break;
            case '/':  out->push_back('/');  break;
            case 'n':  out->push_back('\n'); break;
            case 't':  out->push_back('\t'); break;
            case 'r':  out->push_back('\r'); break;
            case 'b':  out->push_back('\b'); break;
            case 'f':  out->push_back('\f'); break;
            case 'u': {
                unsigned cp = 0;
                for (int i = 1; i <= 4; i++) {
                    char h = c[i];
                    if (!isxdigit((unsigned char)h)) return false;
                    cp = cp * 16 + (unsigned)(isdigit((unsigned char)h) ? h - '0'
                                                                        : (tolower(h) - 'a' + 10));
                }
                c += 4;
                if (cp < 0x80) {
                    out->push_back((char)cp);
                } else if (cp < 0x800) {
                    out->push_back((char)(0xC0 | (cp >> 6)));
                    out->push_back((char)(0x80 | (cp & 0x3F)));
                } else if (cp >= 0xD800 && cp <= 0xDFFF) {
                    out->push_back('?'); // unpaired surrogate
                } else {
                    out->push_back((char)(0xE0 | (cp >> 12)));
                    out->push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                    out->push_back((char)(0x80 | (cp & 0x3F)));
                }
                break;
            }
            default: return false; // invalid escape
        }
    }
    return false; // unterminated string
}

static std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof(b), "\\u%04x", c);
                    out += b;
                } else {
                    out.push_back((char)c);
                }
        }
    }
    return out;
}

// Monotonic wall-clock seconds — matches the idle-timer stamp ApplyAutoFit uses.
static double McpNowSec() {
    using namespace std::chrono;
    return (double)duration_cast<microseconds>(
        high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
}

// Hand gestures (XR_EXT_hand_tracking; the Ultraleap provider on Windows):
// joints -> pinch gestures -> the SAME orbit / zoom state the mouse drives.
// One-hand pinch + drag orbits, two-hand pinch zooms, a double pinch is Space
// (reset view). Inert when the runtime has no hand-tracking provider. Render
// thread only; g_inputState is written under g_inputMutex like the mouse.
static gshands::HandTracking          g_handTracking;
static gshands::HandGestureController g_handGestures;
static std::atomic<bool> g_handDragging{false};  // a pinch holds the camera-rig relax
static float g_handCanvasHeightM = 0.f;  // last canvas height (m) from the rig's raw channel
static bool  g_handsEverSeen = false;    // first detection -> toast
// Ghost hands (the model viewer's translucent hands, hands/): drawn over the
// splats from the rig-scoped joints. H toggles; DXR_GS_HANDS_DRAW=0 starts
// hidden; DXR_GS_HANDS_LOOK=mesh|capsules picks the look.
static gshands::HandOverlay g_handOverlay;
static std::atomic<bool> g_handsDraw{true};
static const float kHandColorLeft[3]  = {0.30f, 0.75f, 1.00f};   // cyan (the model viewer's)
static const float kHandColorRight[3] = {1.00f, 0.62f, 0.28f};   // amber

// Camera sub-object shared by get_status and set_camera responses. Locks
// g_inputMutex (the render loop / message pump both touch g_inputState); do NOT
// call while already holding it.
static std::string McpCameraJson() {
    float px, py, pz, yaw, pitch, zoom;
    {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        px = g_inputState.cameraPosX;
        py = g_inputState.cameraPosY;
        pz = g_inputState.cameraPosZ;
        yaw = g_inputState.yaw;
        pitch = g_inputState.pitch;
        zoom = g_inputState.viewParams.scaleFactor;
    }
    char buf[192];
    snprintf(buf, sizeof(buf),
        "{\"position\":[%.4f,%.4f,%.4f],\"yaw_deg\":%.2f,\"pitch_deg\":%.2f,\"zoom\":%.3f}",
        px, py, pz, yaw * kMcpRad2Deg, pitch * kMcpRad2Deg, zoom);
    return buf;
}

std::string HandleAgentToolCall(XrSessionManager& xr, const std::string& toolName,
                                const std::string& argsJson, bool& success) {
    // PollEvents already fetched the JSON args (empty string == no args) and
    // will submit whatever we return. A no-arg tool gets ""; the flat-JSON
    // helpers below simply find no keys, matching the old "{}" default.
    const char* a = argsJson.c_str();
    const char* toolName_c = toolName.c_str();

    bool ok = true;
    std::string result;
    char buf[768];

    if (strcmp(toolName_c, "load_splat") == 0) {
        std::string path;
        if (!JsonGetString(a, "path", &path) || path.empty()) {
            ok = false;
            result = "{\"error\":\"missing required string arg 'path'\"}";
        } else if (!ValidateSceneFile(path)) {
            ok = false;
            result = "{\"error\":\"not a readable .ply/.spz/.sog scene: '" + JsonEscape(path) + "'\"}";
        } else {
            // On the render thread (same thread that drives per-frame Vulkan
            // submits), so loading here is safe; the agent waits for it (a load in
            // the background is dropped). Hold g_sceneMutex across the load + auto-fit.
            std::lock_guard<std::mutex> lock(g_sceneMutex);
            if (!g_loads.LoadNow(g_gsRenderer, path)) {
                ok = false;
                const std::string why = g_gsRenderer.lastLoadError();
                result = "{\"error\":\"failed to load '" + JsonEscape(path) + "' (" +
                         JsonEscape(why.empty() ? std::string("corrupt or unsupported") : why) + ")\"}";
            } else {
                g_loadedFileName = GetPlyFilename(path);
                ApplyRigForLoadedScene_locked();
                snprintf(buf, sizeof(buf), "\",\"splat_count\":%u}", g_gsRenderer.gaussianCount());
                result = "{\"file\":\"" + JsonEscape(path) + buf;
                LOG_INFO("Agent loaded scene: %s (%u splats)",
                         g_loadedFileName.c_str(), g_gsRenderer.gaussianCount());
            }
        }
    } else if (strcmp(toolName_c, "get_status") == 0) {
        const char* modeName = (xr.renderingModeCount > 0 &&
            xr.currentModeIndex < xr.renderingModeCount &&
            xr.renderingModeNames[xr.currentModeIndex][0] != '\0')
            ? xr.renderingModeNames[xr.currentModeIndex] : "unknown";
        double fps = (double)g_currentFps.load(std::memory_order_relaxed);
        std::string cameraJson = McpCameraJson();
        float vHeight; bool autoOrbit; bool orbitingNow;
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            vHeight = g_inputState.viewParams.virtualDisplayHeight;
            autoOrbit = g_inputState.animateEnabled;
            orbitingNow = g_inputState.animationActive;
        }
        snprintf(buf, sizeof(buf),
            "\",\"has_scene\":%s,\"splat_count\":%u,\"fps\":%.1f,\"camera\":%s,"
            "\"virtual_display_height_m\":%.4f,"
            "\"rendering_mode\":{\"index\":%u,\"name\":\"%s\"},"
            "\"transparent_background\":%s,\"auto_orbit\":%s,\"orbiting_now\":%s,"
            "\"session_running\":%s}",
            g_gsRenderer.hasScene() ? "true" : "false",
            g_gsRenderer.gaussianCount(), fps, cameraJson.c_str(),
            vHeight, xr.currentModeIndex, modeName,
            g_transparentBg.load() ? "true" : "false",
            autoOrbit ? "true" : "false",
            orbitingNow ? "true" : "false",
            xr.sessionRunning ? "true" : "false");
        result = "{\"file\":\"" + JsonEscape(g_loadedFileName) + buf;
    } else if (strcmp(toolName_c, "set_camera") == 0) {
        double v;
        bool any = false;
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            if (JsonGetNumber(a, "position_x", &v)) { g_inputState.cameraPosX = (float)v; any = true; }
            if (JsonGetNumber(a, "position_y", &v)) { g_inputState.cameraPosY = (float)v; any = true; }
            if (JsonGetNumber(a, "position_z", &v)) { g_inputState.cameraPosZ = (float)v; any = true; }
            if (JsonGetNumber(a, "yaw_deg", &v))    { g_inputState.yaw = (float)(v * kMcpDeg2Rad); any = true; }
            if (JsonGetNumber(a, "pitch_deg", &v)) {
                g_inputState.pitch = OrbitPitch(kMcpMaxPitchRad).clamp((float)(v * kMcpDeg2Rad));
                any = true;
            }
            if (JsonGetNumber(a, "zoom", &v)) {
                float z = (float)v;
                if (z < 0.1f) z = 0.1f;
                g_inputState.viewParams.scaleFactor = z;
                any = true;
            }
            if (any) {
                g_inputState.transitioning = false;  // agent pose wins over a running focus transition
                g_resetGlideCancel.store(true);      // ... and over a running reset glide (stays instant)
                g_orbitMotion.stop();                // ... and over a fling coast
                g_inputState.lastInputTimeSec = McpNowSec();  // restart auto-orbit idle countdown
                g_inputState.animationActive = false;
            }
        }
        if (!any) {
            ok = false;
            result = "{\"error\":\"no recognized args (position_x/y/z, yaw_deg, pitch_deg, zoom)\"}";
        } else {
            result = "{\"camera\":" + McpCameraJson() + "}";
        }
    } else if (strcmp(toolName_c, "orbit") == 0) {
        double az = 0.0, el = 0.0;
        bool hasAz = JsonGetNumber(a, "azimuth_deg", &az);
        bool hasEl = JsonGetNumber(a, "elevation_deg", &el);
        if (!hasAz && !hasEl) {
            ok = false;
            result = "{\"error\":\"need azimuth_deg and/or elevation_deg\"}";
        } else {
            float yawDeg, pitchDeg;
            {
                std::lock_guard<std::mutex> lock(g_inputMutex);
                g_inputState.yaw += (float)(az * kMcpDeg2Rad);
                g_inputState.pitch =
                    OrbitPitch(kMcpMaxPitchRad).clamp(g_inputState.pitch + (float)(el * kMcpDeg2Rad));
                g_inputState.transitioning = false;
                g_resetGlideCancel.store(true);   // instant: a running reset glide must not undo it
                g_orbitMotion.stop();             // ... nor a fling coast
                g_inputState.lastInputTimeSec = McpNowSec();
                g_inputState.animationActive = false;
                yawDeg = g_inputState.yaw * kMcpRad2Deg;
                pitchDeg = g_inputState.pitch * kMcpRad2Deg;
            }
            snprintf(buf, sizeof(buf), "{\"yaw_deg\":%.2f,\"pitch_deg\":%.2f}", yawDeg, pitchDeg);
            result = buf;
        }
    } else if (strcmp(toolName_c, "reset_camera") == 0) {
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            g_inputState.resetViewRequested = true;  // applied by the render loop next frame
            g_orbitMotion.stop();
        }
        bool fitValid = g_fitValid.load();
        snprintf(buf, sizeof(buf),
            "{\"framed\":%s,\"position\":[%.4f,%.4f,%.4f],\"yaw_deg\":%.2f,"
            "\"virtual_display_height_m\":%.4f}",
            fitValid ? "true" : "false",
            fitValid ? g_fitCenter[0] : 0.0f,
            fitValid ? g_fitCenter[1] : 0.0f,
            fitValid ? g_fitCenter[2] : 0.0f,
            (fitValid ? g_fitYaw : 0.0f) * kMcpRad2Deg,
            fitValid ? g_fitVHeight : kFallbackVirtualDisplayHeightM);
        result = buf;
    } else if (strcmp(toolName_c, "set_auto_orbit") == 0) {
        bool enabled = false;
        if (!JsonGetBool(a, "enabled", &enabled)) {
            ok = false;
            result = "{\"error\":\"missing required boolean arg 'enabled'\"}";
        } else {
            {
                std::lock_guard<std::mutex> lock(g_inputMutex);
                g_inputState.animateEnabled = enabled;
                g_inputState.animationActive = false;
                g_inputState.lastInputTimeSec = McpNowSec(); // don't snap-start on enable
            }
            result = enabled ? "{\"auto_orbit\":true}" : "{\"auto_orbit\":false}";
        }
    } else if (strcmp(toolName_c, "set_transparent_background") == 0) {
        // Same code path as Ctrl+T: raise the shared input handler's request
        // flag and let the render loop stay the single place that flips
        // g_transparentBg, logs, and posts kBorderlessMsg. Omitting 'enabled'
        // toggles; passing it makes the call idempotent — the flag is raised
        // only when the target differs from the live state.
        const bool current = g_transparentBg.load();
        bool want = !current;                 // no 'enabled' -> toggle, like Ctrl+T
        JsonGetBool(a, "enabled", &want);     // absent/non-boolean keeps the toggle target
        const bool changing = (want != current);
        if (changing) {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            g_inputState.transparentBgToggleRequested = true;
        }
        snprintf(buf, sizeof(buf), "{\"transparent_background\":%s,\"changed\":%s}",
                 want ? "true" : "false", changing ? "true" : "false");
        result = buf;
    } else {
        ok = false;
        result = std::string("{\"error\":\"unhandled tool '") + toolName + "'\"}";
    }

    success = ok;
    return result;
}

// Fullscreen state
static bool g_fullscreen = false;
static RECT g_savedWindowRect = {};
static DWORD g_savedWindowStyle = 0;

static void ToggleFullscreen(HWND hwnd) {
    // Same rule as kBorderlessMsg below: a style swap must never change whether
    // this window is on screen. Under the DisplayXR workspace the runtime hides
    // the HWND at xrCreateSession, so preserve the WS_VISIBLE / WS_MINIMIZE bits
    // and only touch the z-order while the window is actually on screen.
    const LONG cur = GetWindowLong(hwnd, GWL_STYLE);
    const LONG keep = cur & (WS_VISIBLE | WS_MINIMIZE);
    const bool onScreen = (cur & WS_VISIBLE) != 0 && (cur & WS_MINIMIZE) == 0;
    HWND zOrder = onScreen ? HWND_TOP : nullptr;
    UINT swpFlags = SWP_FRAMECHANGED | (onScreen ? 0u : SWP_NOZORDER);
    if (g_fullscreen) {
        SetWindowLong(hwnd, GWL_STYLE,
            (LONG)((g_savedWindowStyle & ~(DWORD)(WS_VISIBLE | WS_MINIMIZE)) | (DWORD)keep));
        SetWindowPos(hwnd, zOrder,
            g_savedWindowRect.left, g_savedWindowRect.top,
            g_savedWindowRect.right - g_savedWindowRect.left,
            g_savedWindowRect.bottom - g_savedWindowRect.top,
            swpFlags);
        g_fullscreen = false;
        LOG_INFO("Exited fullscreen mode");
    } else {
        g_savedWindowStyle = (DWORD)cur;
        GetWindowRect(hwnd, &g_savedWindowRect);

        HMONITOR hMonitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfo(hMonitor, &mi);

        SetWindowLong(hwnd, GWL_STYLE, (LONG)(WS_POPUP | (DWORD)keep));
        SetWindowPos(hwnd, zOrder,
            mi.rcMonitor.left, mi.rcMonitor.top,
            mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top,
            swpFlags);
        g_fullscreen = true;
        LOG_INFO("Entered fullscreen mode");
    }
}

// Atlas capture is runtime-owned via xrCaptureAtlasDXR (XR_DXR_atlas_capture).
// App-side helpers (filename numbering + flash overlay) live in
// common/atlas_capture* — see dxr_capture::MakeCaptureAtlasPrefix /
// TriggerCaptureFlash / PostFlashRequest.

// Load `path` in the background (gs_load_queue.h). Once it is on screen (render
// thread, under g_sceneMutex): the title, the framing, Recent (`recent`) and the
// thumbnail, in the order a load always had; a scene that arrived while the Library
// shows replaces it (`backFromLibrary`). A failure keeps the old scene and says why in
// the toast, plus the modal box for a file the user picked (`box`). Called before the
// render thread starts (the startup scene) or on it.
static void StartSceneLoad(HWND hwnd, const std::string& path, bool recent, bool backFromLibrary, bool box) {
    g_loads.Load(g_gsRenderer, path, [hwnd, path, recent, backFromLibrary, box](const GsLoadOutcome& o) {
        if (o.ok) {
            g_loadedFileName = GetPlyFilename(path);
            LOG_INFO("Scene loaded: %s (%s, %u gaussians)", g_loadedFileName.c_str(),
                     GetPlyFileSize(path).c_str(), g_gsRenderer.gaussianCount());
            ApplyRigForLoadedScene_locked();
            if (recent) gsbrowser::note_opened(path);  // the Library's Recent
            // A scene arrived some other way (a drop, "Other files...", a
            // forwarded launch) while the Library shows: show the scene.
            if (backFromLibrary && gsbrowser::showing()) gsbrowser::request_back();
            return;
        }
        // The window STAYS UP. A bad file is a message, not an exit and not a
        // crash — in transparent mode the toast is the only chrome there is, so
        // it carries the reason (which names the SPZ version for an .spz).
        const std::string& why = o.error;
        LOG_ERROR("Failed to load scene: %s - %s", path.c_str(),
                  why.empty() ? "corrupt or unsupported" : why.c_str());
        ToastF("Can't open %s - %s", GetPlyFilename(path).c_str(),
               why.empty() ? "corrupt or unsupported" : why.c_str());
        gsbrowser::forget_recent(path);  // a file that cannot be opened does not stay in Recent
        // The load had freed the old scene for room (gs_scene_prepare.h): back to the Library.
        if (!g_gsRenderer.hasScene()) gsbrowser::request_show();
        // A modal box stops the render thread (this runs on it) and is
        // invisible-by-design in transparent mode.
        if (box && !g_transparentBg.load() && !LaunchQuiet()) {
            MessageBoxA(hwnd, ("Failed to load scene file.\n" +
                               (why.empty() ? std::string("The file may be corrupt or unsupported.") : why)).c_str(),
                        "Load Error", MB_OK | MB_ICONERROR);
        }
    });
}

// The startup scene (before the render thread starts): checked here, then read in the
// background like every other load; the render thread swaps it in.
static bool LoadSceneAtStartup(const std::string& path, const char* why) {
    if (!PathFileExistsA(path.c_str())) {
        LOG_WARN("%s: no file at %s", why, path.c_str());
        return false;
    }
    if (!ValidateSceneFile(path)) return false;
    LOG_INFO("%s: %s", why, path.c_str());
    StartSceneLoad(nullptr, path, /*recent=*/false, /*backFromLibrary=*/false, /*box=*/false);
    return true;
}

// Attempt to auto-load butterfly.spz from next to the exe.
static void TryAutoLoadBundledScene() {
    // A launch that named its own asset (positional path, --src, or a protocol
    // URL) must not flash the bundled butterfly first — and for a URL the real
    // scene only arrives once the fetch thread lands, so the slot has to stay
    // empty rather than be raced.
    if (g_suppressBundledAutoLoad.load(std::memory_order_relaxed)) {
        LOG_INFO("Bundled auto-load skipped: the launch named its own asset");
        return;
    }
    char exePath[MAX_PATH] = {0};
    if (!GetModuleFileNameA(nullptr, exePath, MAX_PATH)) return;
    // Strip basename
    char *lastSlash = strrchr(exePath, '\\');
    if (!lastSlash) lastSlash = strrchr(exePath, '/');
    if (!lastSlash) return;
    *(lastSlash + 1) = '\0';
    std::string path = std::string(exePath) + "butterfly.spz";
    if (!PathFileExistsA(path.c_str())) {
        LOG_INFO("No bundled scene at %s (skipping auto-load)", path.c_str());
        return;
    }
    LoadSceneAtStartup(path, "Auto-loading bundled scene");
}

// Hand a picked path off to the render thread for scene load. Validates the
// extension first; on failure pops a MessageBox and returns false. Used by
// both the Win32 GetOpenFileNameA path and the #228 spatial picker result
// drained in the main loop.
static bool QueueSceneLoad(HWND hwnd, const std::string& path) {
    if (!ValidateSceneFile(path)) {
        MessageBoxA(hwnd, "Invalid scene file. Supported formats: .ply, .spz, .sog", "Load Error", MB_OK | MB_ICONERROR);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_pendingLoadPathMutex);
        g_pendingLoadPath = path;
    }
    g_loadRequested.store(true, std::memory_order_release);
    LOG_INFO("Queued 3DGS scene load: %s", path.c_str());
    return true;
}

// ── --src=<url>: fetch on a worker thread, load on the render thread ─────────

// Percent-encode everything outside the unreserved set, so the re-check below
// parses the FINAL url through exactly the same grammar the requested one went
// through (rather than a hand-rolled second opinion that could drift from it).
static std::string PercentEncodeAll(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                                c == '.' || c == '~';
        if (unreserved) {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

// Policy re-check for the URL a redirect chain actually landed on. A hostile
// page cannot get a `file:` or off-loopback `http:` src past launch_args.h, but
// nothing stops an https host it IS allowed to name from 302-ing somewhere
// else — so the final URL is re-parsed AS IF it had arrived over the protocol,
// which is the strictest of the two policies and needs no second implementation.
static bool LaunchPolicyAllowsFinalUrl(const std::string& finalUrl) {
    const std::string probe =
        "displayxr-view://open?src=" + PercentEncodeAll(finalUrl) + "&v=1";
    const dxr::LaunchArgs a = dxr::ParseLaunchArgs({probe});
    const bool allowed = a.ok() && a.srcKind == dxr::LaunchSrcKind::Url;
    if (!allowed) {
        LOG_WARN("Redirect target refused by launch policy: %s", finalUrl.c_str());
    }
    return allowed;
}

// Kick a detached download. Synchronous inside the thread (FetchUrlToCache
// blocks); progress lands on the toast, the finished file goes through the same
// cross-thread queue Ctrl+O uses. NEVER loads from this thread.
static void StartUrlFetch(HWND hwnd, const std::string& url, uint64_t maxBytes, bool noCache) {
    bool expected = false;
    if (!g_fetchInFlight.compare_exchange_strong(expected, true)) {
        ToastF("Busy - a download is already running");
        LOG_WARN("Download refused, one already in flight: %s", url.c_str());
        return;
    }
    LOG_INFO("Fetching --src URL: %s (maxBytes=%llu noCache=%d)",
             url.c_str(), (unsigned long long)maxBytes, noCache ? 1 : 0);
    ToastF("Downloading...");
    std::thread([hwnd, url, maxBytes, noCache]() {
        dxr::UrlFetchOptions opts;
        opts.cacheDir = dxr::DefaultCacheDir(L"GaussianSplat");
        opts.allowedExtensions = {".ply", ".spz", ".sog"};
        opts.maxBytes = maxBytes;
        opts.noCache = noCache;
        opts.urlAllowed = &LaunchPolicyAllowsFinalUrl;
        opts.progress = [](uint64_t done, uint64_t total) {
            // Throttled: the toast replaces its own message, and re-rasterizing
            // a chip per network chunk would be pure waste.
            static uint64_t s_lastTick = 0;
            const uint64_t now = GetTickCount64();
            if (now - s_lastTick < 300) return;
            s_lastTick = now;
            if (total > 0) {
                ToastF("Downloading  %llu%%  (%.1f / %.1f MB)",
                       (unsigned long long)(done * 100ull / total),
                       (double)done / (1024.0 * 1024.0),
                       (double)total / (1024.0 * 1024.0));
            } else {
                ToastF("Downloading  %.1f MB", (double)done / (1024.0 * 1024.0));
            }
        };
        const dxr::UrlFetchResult r = dxr::FetchUrlToCache(url, opts);
        g_fetchInFlight.store(false);
        if (!r.ok) {
            LOG_ERROR("Download failed for %s: %s", url.c_str(), r.error.c_str());
            ToastF("Download failed - %s", r.error.c_str());
            return;
        }
        const std::string path = dxr::NarrowPathForFopen(dxr::Utf8FromWide(r.path));
        LOG_INFO("Downloaded %llu bytes%s -> %s",
                 (unsigned long long)r.bytes, r.fromCache ? " (cache hit)" : "", path.c_str());
        if (!ValidateSceneFile(path)) {
            // Unreachable while allowedExtensions matches ValidateSceneFile; toast rather
            // than MessageBox because this is not the UI thread.
            ToastF("Unsupported scene file");
            LOG_ERROR("Fetched file rejected by ValidateSceneFile: %s", path.c_str());
            return;
        }
        ToastF(r.fromCache ? "Loading (cached)" : "Loading");
        g_pendingLoadIsDownload.store(true);
        QueueSceneLoad(hwnd, path);
    }).detach();
}

// Nudge a requested --rect back INSIDE the panel monitor, and only that: a
// launcher that deliberately straddles two monitors keeps its geometry, we just
// refuse to place the window entirely off the panel. Never snaps to the panel
// origin, and does nothing at all when the runtime did not confirm the panel
// (sim_display, or a platform whose panel-origin plumbing is still open) or
// reported an all-zero rect — an unconfirmed rect is a valid monitor, but not
// evidence that the 3D panel is there.
static void ClampRectIntoPanel(int32_t& x, int32_t& y, int32_t w, int32_t h) {
    if (!g_displayPanelConfirmed) return;
    const XrRect2Di& p = g_displayDesktopRect;
    if (p.extent.width <= 0 || p.extent.height <= 0) return;
    const int32_t right = p.offset.x + p.extent.width;
    const int32_t bottom = p.offset.y + p.extent.height;
    if (x + w > right)  x = right - w;
    if (y + h > bottom) y = bottom - h;
    if (x < p.offset.x) x = p.offset.x;
    if (y < p.offset.y) y = p.offset.y;
}

// Apply a SECOND launch's arguments to this running instance (the WM_COPYDATA
// hand-off from view_protocol.h's single-instance path). Deliberately narrower
// than the startup path: geometry moves with SetWindowPos ONLY. A style change
// on a shaped window is the one thing transparency Rule 2 forbids, and the
// second launch has no way to know whether this window is currently shaped.
static void ApplyLaunchArgsLive(HWND hwnd, const dxr::LaunchArgs& a) {
    if (a.hasRect) {
        int32_t x = a.rectX, y = a.rectY;
        ClampRectIntoPanel(x, y, a.rectW, a.rectH);
        SetWindowPos(hwnd, nullptr, x, y, a.rectW, a.rectH, SWP_NOZORDER | SWP_NOACTIVATE);
        LOG_INFO("WM_COPYDATA rect: requested (%d,%d %dx%d) -> final (%d,%d %dx%d)",
                 a.rectX, a.rectY, a.rectW, a.rectH, x, y, a.rectW, a.rectH);
    }
    if (a.hasVh) {
        g_vhPinned.store(true, std::memory_order_relaxed);
        g_vhPinnedValue.store(a.vh, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(g_inputMutex);
        g_inputState.viewParams.virtualDisplayHeight = a.vh;
        LOG_INFO("WM_COPYDATA vh: %.3f m", a.vh);
    }
    // --margin and --pose are properties of the ASSET the second launch is
    // handing us, so they are staged BEFORE the load below: the framing that
    // runs at the end of that load is the one that must consume them.
    if (a.hasMargin) {
        g_marginPinned.store(true, std::memory_order_relaxed);
        g_marginValue.store(a.margin, std::memory_order_relaxed);
        LOG_INFO("WM_COPYDATA margin: %.3f", a.margin);
    }
    if (a.hasPose) {
        g_poseYawDeg.store(a.poseYawDeg, std::memory_order_relaxed);
        g_posePitchDeg.store(a.posePitchDeg, std::memory_order_relaxed);
        g_poseZoom.store(a.poseZoom, std::memory_order_relaxed);
        g_posePinned.store(true, std::memory_order_relaxed);
        LOG_INFO("WM_COPYDATA pose: yaw=%.1fdeg pitch=%.1fdeg zoom=%.3f",
                 a.poseYawDeg, a.posePitchDeg, a.poseZoom);
    }
    const bool willLoad = a.srcKind != dxr::LaunchSrcKind::None || !a.positionalPath.empty();
    if (a.srcKind == dxr::LaunchSrcKind::Url) {
        StartUrlFetch(hwnd, a.src, a.maxBytes, a.noCache);
    } else if (a.srcKind == dxr::LaunchSrcKind::LocalPath) {
        QueueSceneLoad(hwnd, dxr::NarrowPathForFopen(a.src));
    } else if (!a.positionalPath.empty()) {
        QueueSceneLoad(hwnd, dxr::NarrowPathForFopen(a.positionalPath));
    }
    // Re-pointing the SAME scene at a new pose/margin: no load will run, so
    // nothing would consume what we just staged. Ask the render thread to
    // re-frame — this is the window thread, and framing reads the renderer's
    // splat data, which only the render thread may touch.
    if (!willLoad && (a.hasPose || a.hasMargin) && g_fitValid.load()) {
        g_reframeRequested.store(true, std::memory_order_relaxed);
    }
}

// Open a file dialog and load a .ply or .spz scene (called from main thread).
//
// Path A — workspace + Tier 1 picker available:
//     xrRequestFilePickerDXR fires async. The completion event is drained
//     by the shared PollEvents (displayxr-common) into xr.filePickerLast*;
//     the main loop dispatches to QueueSceneLoad on result arrival.
//
// Path B — workspace mode but no controller / no Tier 1 picker, OR running
// outside a workspace (standalone window), OR running on a non-DisplayXR
// OpenXR runtime: xrRequestFilePickerDXR either returns
// XR_FILE_PICKER_FALLBACK_TIER0_DXR (workspace fallback) or the PFN is
// null (extension absent). Either way fall through to GetOpenFileNameA
// and keep the existing standalone UX.
static void OpenSystemLoadDialog(HWND hwnd) {
    // Already showing a spatial picker — second click on Open is a
    // no-op. Without this guard the prior "filePickerInFlight" check
    // would skip Path A and fall through to GetOpenFileNameA, opening
    // BOTH the spatial picker AND a flat Win32 dialog stacked on top.
    if (g_xr != nullptr && g_xr->filePickerInFlight) {
        LOG_INFO("[#228] OpenLoadDialog: spatial picker already in flight, ignoring");
        return;
    }

    // Path A: spatial picker, when available + not already in flight.
    if (g_xr != nullptr && g_xr->pfnRequestFilePickerEXT != nullptr &&
        !g_xr->filePickerInFlight) {
        XrFilePickerInfoDXR info = {XR_TYPE_FILE_PICKER_INFO_DXR};
        info.mode = XR_FILE_PICKER_MODE_OPEN_DXR;
        strncpy(info.title, "Load Gaussian Splatting Scene",
                sizeof(info.title) - 1);
        info.filterCount = 4;
        strncpy(info.filters[0].description, "3DGS Files",
                sizeof(info.filters[0].description) - 1);
        strncpy(info.filters[0].extensions, "*.ply;*.spz;*.sog",
                sizeof(info.filters[0].extensions) - 1);
        strncpy(info.filters[1].description, "PLY Files",
                sizeof(info.filters[1].description) - 1);
        strncpy(info.filters[1].extensions, "*.ply",
                sizeof(info.filters[1].extensions) - 1);
        strncpy(info.filters[2].description, "SPZ Files",
                sizeof(info.filters[2].description) - 1);
        strncpy(info.filters[2].extensions, "*.spz",
                sizeof(info.filters[2].extensions) - 1);
        strncpy(info.filters[3].description, "SOG Files",
                sizeof(info.filters[3].description) - 1);
        strncpy(info.filters[3].extensions, "*.sog",
                sizeof(info.filters[3].extensions) - 1);

        XrAsyncRequestIdDXR rid = 0;
        XrResult r = g_xr->pfnRequestFilePickerEXT(g_xr->session, &info, &rid);
        if (r == XR_SUCCESS) {
            g_xr->filePickerInFlight = true;
            g_xr->filePickerRequestId = rid;
            LOG_INFO("[#228] xrRequestFilePickerDXR -> rc=0x%x requestId=%llu",
                r, (unsigned long long)rid);
            return; // wait for completion event in the main loop
        }
        // r == XR_FILE_PICKER_FALLBACK_TIER0_DXR or an error → fall through.
        LOG_INFO("[#228] xrRequestFilePickerDXR -> rc=0x%x (falling back to Win32)", r);
    }

    // Path B: existing Win32 file dialog (unchanged behavior).
    OPENFILENAMEA ofn = {};
    char filePath[MAX_PATH] = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = "3DGS Files (*.ply;*.spz;*.sog)\0*.ply;*.spz;*.sog\0PLY Files (*.ply)\0*.ply\0SPZ Files (*.spz)\0*.spz\0SOG Files (*.sog)\0*.sog\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = filePath;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = "Load Gaussian Splatting Scene";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetOpenFileNameA(&ofn)) {
        QueueSceneLoad(hwnd, std::string(filePath));
    }
}

// ── The Library (3dgs_common/browser/) ─────────────────────────────────────
// Standalone (no workspace controller), Ctrl+O and the chrome's Library button show
// it: Samples, Recent and the user's folders, with "Other files..." for the system
// dialog above (kBrowserOtherFilesMsg). Under a workspace controller Open keeps
// asking the workspace for the file (Path A). The Library is a full-window
// XR_DXR window-space layer over everything (the last layer at xrEndFrame); while it
// shows, the panel is asked for its 2D mode and handed back its previous one on
// close, and the window's mouse and keys go to it.
static bool IsStandaloneSession(const XrSessionManager* xr);  // below, with the render loop
// g_places, g_thumb: defined above ApplyRigForLoadedScene_locked, their first user.
static constexpr UINT kBrowserOtherFilesMsg = WM_USER + 2;  // "Other files...": the system dialog
static constexpr UINT kBrowserAddFolderMsg = WM_USER + 3;   // "Add folder...": a folder dialog

static void OpenLoadDialog(HWND hwnd) {
    if (gsbrowser::showing()) {  // Ctrl+O again closes it
        gsbrowser::request_back();
        return;
    }
    if (g_xr != nullptr && IsStandaloneSession(g_xr) && gsbrowser::request_show()) return;
    OpenSystemLoadDialog(hwnd);
}

// "Add folder...": the shell's folder picker; the Library lists the folder and shows it.
//
// On a thread of its own. The picker is a single-threaded-apartment COM object, and the
// window thread may already be in the multithreaded apartment (a loaded library can put
// it there, and CoInitializeEx cannot change that afterwards). The dialog then runs in
// another apartment and needs its owner window to answer messages, while the window
// thread waits inside Show() without pumping: the app hangs. From this thread the window
// thread keeps pumping, so the owner works. gsbrowser::add_folder takes its own lock.
static std::atomic<bool> g_folderPickerOpen{false};

static void ChooseBrowserFolder(HWND hwnd) {
    if (g_folderPickerOpen.exchange(true)) return;  // one picker at a time
    std::thread([hwnd] {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        IFileOpenDialog* dlg = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
            DWORD opts = 0;
            dlg->GetOptions(&opts);
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
            dlg->SetTitle(L"Add a folder of scenes");
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->Show(hwnd)) && SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR wpath = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &wpath)) && wpath != nullptr) {
                    // The viewer's paths are narrow (the ANSI code page), as GetOpenFileNameA's are.
                    char path[MAX_PATH * 2] = {};
                    if (WideCharToMultiByte(CP_ACP, 0, wpath, -1, path, (int)sizeof(path), nullptr, nullptr) > 0)
                        gsbrowser::add_folder(path);
                    CoTaskMemFree(wpath);
                }
                item->Release();
            }
            dlg->Release();
        }
        if (SUCCEEDED(init)) CoUninitialize();
        g_folderPickerOpen.store(false);
    }).detach();
}

// Client-pixel mouse position from a mouse message's lParam (signed: a captured drag
// can leave the client area). HUD pixels are client pixels.
static inline float MsgX(LPARAM lParam) { return (float)(short)LOWORD(lParam); }
static inline float MsgY(LPARAM lParam) { return (float)(short)HIWORD(lParam); }

// The Library's keys, by virtual key.
static bool BrowserKeyFromVk(WPARAM vk, gsbrowser::Key& k) {
    switch (vk) {
        case VK_ESCAPE: k = gsbrowser::Key::Escape; return true;
        case VK_PRIOR: k = gsbrowser::Key::PageUp; return true;
        case VK_NEXT: k = gsbrowser::Key::PageDown; return true;
        case VK_HOME: k = gsbrowser::Key::Home; return true;
        case VK_END: k = gsbrowser::Key::End; return true;
        case VK_UP: k = gsbrowser::Key::Up; return true;
        case VK_DOWN: k = gsbrowser::Key::Down; return true;
        case VK_LEFT: k = gsbrowser::Key::Left; return true;
        case VK_RIGHT: k = gsbrowser::Key::Right; return true;
        case VK_RETURN: k = gsbrowser::Key::Enter; return true;
        default: return false;
    }
}

// The Library's share of a window message while it shows; true = consumed.
static bool BrowserWindowMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    gsbrowser::Key k;
    switch (msg) {
    case WM_MOUSEMOVE: {
        gsbrowser::pointer_move(MsgX(lParam), MsgY(lParam));
        TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return true;
    }
    case WM_MOUSELEAVE:
        gsbrowser::pointer_leave();
        return true;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
    case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_MBUTTONDBLCLK:
        SetCapture(hwnd);
        gsbrowser::pointer_move(MsgX(lParam), MsgY(lParam));
        gsbrowser::pointer_button(msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK ? 0
                                  : msg == WM_RBUTTONDOWN || msg == WM_RBUTTONDBLCLK ? 1 : 2, true);
        return true;
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP:
        ReleaseCapture();
        gsbrowser::pointer_move(MsgX(lParam), MsgY(lParam));
        gsbrowser::pointer_button(msg == WM_LBUTTONUP ? 0 : msg == WM_RBUTTONUP ? 1 : 2, false);
        return true;
    case WM_MOUSEWHEEL:
        gsbrowser::pointer_wheel((float)GET_WHEEL_DELTA_WPARAM(wParam) / (float)WHEEL_DELTA);
        return true;
    case WM_KEYDOWN:
        // Esc (or Ctrl+O again) goes back; the paging keys scroll; F11 still
        // toggles full screen; the rest (the mode keys, WASD) waits until it closes.
        if (wParam == VK_F11) return false;
        if (wParam == 'O' && (GetKeyState(VK_CONTROL) & 0x8000)) gsbrowser::request_back();
        else if (BrowserKeyFromVk(wParam, k)) gsbrowser::key(k, true);
        return true;
    case WM_KEYUP:
        if (BrowserKeyFromVk(wParam, k)) gsbrowser::key(k, false);
        return false;  // the app's own key-up bookkeeping still runs
    case WM_CHAR:
        return true;
    default:
        return false;
    }
}

// ── The viewer chrome (displayxr::ui via browser_hud.h) ────────────────────
// The top bar, the dock, More, the shortcuts sheet, the info panel (Tab) and the
// toast: the Library's full-window HUD layer, drawn by 3dgs_common/browser/
// browser_hud.cpp while the Library page is hidden, at the screen plane (a
// window-space layer, disparity 0). Replaces the old top button bar (Open / Mode)
// and the Tab info panel. The window thread routes presses on it here; the render
// thread describes the viewer every frame (BuildViewerState) and services the
// presses (HandleViewerPress). See-through (Ctrl+T) shows NO chrome at all: the
// splats float clean over the desktop; only the legacy toast layer stays.
static bool g_chromeCapture = false;  // window thread: a left press started on the chrome

// The chrome's share of a window message while the Library page is hidden; true =
// consumed (the scene never sees it).
static bool ChromeWindowMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_MOUSEMOVE: {
        gsbrowser::pointer_move(MsgX(lParam), MsgY(lParam));  // hover, tooltips
        gsbrowser::chrome_poke();
        TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return g_chromeCapture;
    }
    case WM_MOUSELEAVE:
        gsbrowser::pointer_leave();
        return false;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        gsbrowser::chrome_poke();
        const float x = MsgX(lParam), y = MsgY(lParam);
        if (!gsbrowser::chrome_hit(x, y)) return false;
        g_chromeCapture = true;
        SetCapture(hwnd);
        gsbrowser::pointer_move(x, y);
        gsbrowser::pointer_button(0, true);
        return true;
    }
    case WM_LBUTTONUP:
        if (!g_chromeCapture) return false;
        g_chromeCapture = false;
        ReleaseCapture();
        gsbrowser::pointer_move(MsgX(lParam), MsgY(lParam));
        gsbrowser::pointer_button(0, false);
        return true;
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
        gsbrowser::chrome_poke();
        return false;
    case WM_MOUSEWHEEL: {
        gsbrowser::chrome_poke();
        POINT pt = {(short)LOWORD(lParam), (short)HIWORD(lParam)};  // screen coordinates
        ScreenToClient(hwnd, &pt);
        if (!gsbrowser::chrome_hit((float)pt.x, (float)pt.y)) return false;
        gsbrowser::pointer_wheel((float)GET_WHEEL_DELTA_WPARAM(wParam) / (float)WHEEL_DELTA);
        return true;
    }
    case WM_KEYDOWN:
        // No chrome_poke(): a shortcut changes a setting and the kit's setting chip
        // names it; it must not bring the auto-hidden chrome back in 3D.
        if (wParam == VK_F1) {
            gsbrowser::chrome_toggle_help();
            return true;
        }
        // Esc closes the chrome's open sheet first; with none open it quits as before.
        if (wParam == VK_ESCAPE && gsbrowser::chrome_escape()) return true;
        return false;
    case WM_CHAR:
        if (wParam == L'?') {
            gsbrowser::chrome_toggle_help();
            return true;
        }
        return false;
    default:
        return false;
    }
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (gsbrowser::showing()) {
        g_chromeCapture = false;  // the page owns the mouse now (it releases any capture)
        if (BrowserWindowMessage(hwnd, msg, wParam, lParam)) return 0;
    } else if (ChromeWindowMessage(hwnd, msg, wParam, lParam)) {
        return 0;
    }
    // #833: RMB-drag moves the borderless punch-through window (Unity
    // desktop-avatar convention). Consumed BEFORE the input handler so a
    // window-drag doesn't double as camera input.
    if (g_windowDrag.handleMessage(hwnd, msg, wParam, lParam, g_borderless.load())) {
        return 0;
    }

    {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        // The shared handler stamps lastInputTimeSec on every message it
        // treats as real user input, so a change in it is the cheapest honest
        // "the user touched something" signal there is — no second opinion
        // about which messages count. First such touch releases the launch
        // --pose hold on the idle turntable (see AutoOrbitSuppressed).
        const double inputStampBefore = g_inputState.lastInputTimeSec;
        // Camera rig: the shared handler is about to turn this drag into a
        // CAMERA orbit (yaw -= dx, pitch -= dy). On the camera rig the camera
        // must not move — the eyes are the runtime's (head-tracked) and
        // displacing them would fight the tracker, and on a flat panel an
        // off-axis window shift reads as shear rather than rotation — so the
        // drag turns the SCENE about the pivot instead. Capture the anchor the
        // handler is about to consume, let it run (this arm does NOT fork the
        // shared input handler), then put yaw/pitch back and re-derive them
        // with the turntable sign and the comfort cone. Reconstructing the
        // pixel delta from dragStart rather than from the applied radians keeps
        // this independent of displayxr-common's own drag gain.
        const int   dragAnchorX = g_inputState.dragStartX;
        const int   dragAnchorY = g_inputState.dragStartY;
        const bool  wasDragging = g_inputState.dragging;
        const float yawBeforeInput = g_inputState.yaw;
        const float pitchBeforeInput = g_inputState.pitch;
        const float scaleBeforeInput = g_inputState.viewParams.scaleFactor;
        UpdateInputState(g_inputState, msg, wParam, lParam);
        if (msg == WM_MOUSEWHEEL && g_cameraRigActive.load(std::memory_order_relaxed)) {
            // The shared handler multiplied scaleFactor (plain wheel only; the
            // modified wheels drive other knobs and leave it alone). Take that
            // ratio as the camera rig's zoom step and put scaleFactor back: it is
            // the display rig's zoom and must not carry over to the next scene.
            const float after = g_inputState.viewParams.scaleFactor;
            if (scaleBeforeInput > 0.0f && after > 0.0f && after != scaleBeforeInput &&
                g_roamActive.load()) {
                // Roaming, the wheel changes how tall the user is.
                g_roamGrow.store(g_roamGrow.load() * scaleBeforeInput / after);
                g_inputState.viewParams.scaleFactor = scaleBeforeInput;
            } else if (scaleBeforeInput > 0.0f && after > 0.0f && after != scaleBeforeInput) {
                const float from = g_camRigZoomRelaxing.load() ? g_camRigZoomCur.load()
                                                               : g_camRigZoomTarget.load();
                g_camRigZoomTarget.store(GsClampCameraRigZoom(from * (after / scaleBeforeInput)));
                g_camRigZoomRelaxing.store(false);
                g_camRigZoomLastWheelSec.store(GsSteadyNowSec());
                g_inputState.viewParams.scaleFactor = scaleBeforeInput;
            }
        }
        if (msg == WM_MOUSEMOVE && wasDragging && !g_roamActive.load() &&
            g_cameraRigActive.load(std::memory_order_relaxed)) {
            const float vw = (g_windowWidth > 1u) ? (float)g_windowWidth : 1.0f;
            const float vh = (g_windowHeight > 1u) ? (float)g_windowHeight : 1.0f;
            // Same sign as macOS: the scene follows the finger. GsOrbitFromDrag's
            // gain is per canvas fraction, so a full-width drag reaches the cap
            // and no further.
            const GsOrbit d = GsOrbitFromDrag((float)(g_inputState.mouseX - dragAnchorX) / vw,
                                              (float)(g_inputState.mouseY - dragAnchorY) / vh);
            g_inputState.yaw = yawBeforeInput + d.yaw;
            g_inputState.pitch = pitchBeforeInput + d.pitch;
            g_camRig.ClampOrbit(g_inputState.yaw, g_inputState.pitch);
        }
        // The shared handler clamps the drag the same way up and down.
        if (msg == WM_MOUSEMOVE && wasDragging && !g_cameraRigActive.load(std::memory_order_relaxed))
            g_inputState.pitch = OrbitPitch(kGsOrbitPitchLimit).clamp(g_inputState.pitch);
        if (g_inputState.lastInputTimeSec != inputStampBefore) {
            g_openingPoseHeld.store(false, std::memory_order_relaxed);
        }
        // Fling, mouse side: sample the absolute yaw/pitch the drag drove, with
        // the message time, so the release speed comes from the events.
        {
            const bool mouseDrag = g_orbitMotion.dragging() &&
                                   g_orbitMotion.dragSource() == gsorbit::OrbitSource::Mouse;
            const bool camRig = g_cameraRigActive.load(std::memory_order_relaxed);
            if (msg == WM_LBUTTONDOWN) {
                // A press catches a coasting spin, like a hand on a spinning globe.
                if (!g_orbitMotion.inputSuppressed()) g_orbitMotion.stop();
            } else if (msg == WM_MOUSEMOVE && g_inputState.dragging && !camRig) {
                const double t = GsSteadyNowSec();
                if (!mouseDrag)
                    g_orbitMotion.beginDrag(gsorbit::OrbitSource::Mouse, t, g_inputState.yaw, g_inputState.pitch);
                if (g_orbitMotion.dragging() && g_orbitMotion.dragSource() == gsorbit::OrbitSource::Mouse)
                    g_orbitMotion.dragSample(t, g_inputState.yaw, g_inputState.pitch);
            } else if (msg == WM_LBUTTONUP) {
                if (mouseDrag && !camRig) {
                    g_orbitMotion.endDrag(GsSteadyNowSec(), g_inputState.yaw, g_inputState.pitch);
                    LogFlingVerdict("mouse");
                } else {
                    g_orbitMotion.cancelDrag();
                }
            }
        }
    }

    // A click that did not drag, in the walk: go there.
    if (g_roamActive.load()) {
        static float downX = 0.0f, downY = 0.0f;
        static int clicks = 0;
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
            downX = MsgX(lParam);
            downY = MsgY(lParam);
            clicks = msg == WM_LBUTTONDBLCLK ? 2 : 1;
        } else if (msg == WM_LBUTTONUP && clicks) {
            RECT rc;
            const float x = MsgX(lParam), y = MsgY(lParam), slack = 0.05f * (float)GetDpiForWindow(hwnd);
            if (GetClientRect(hwnd, &rc) && rc.right > 0 && rc.bottom > 0 &&
                std::fabs(x - downX) < slack && std::fabs(y - downY) < slack) {
                g_roamClickX.store(2.0f * x / (float)rc.right - 1.0f);
                g_roamClickY.store(1.0f - 2.0f * y / (float)rc.bottom);
                g_roamClick.store(clicks);
            }
            clicks = 0;
        }
    }

    switch (msg) {
    case WM_COPYDATA: {
        // A second launch of this viewer handed us its URL instead of opening a
        // rival window (view_protocol.h AcquireSingleInstanceOrForward). The
        // payload is attacker-influenced text, so it goes through the SAME
        // parser + policy as argv — never straight to a loader.
        const COPYDATASTRUCT* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
        if (!cds || cds->dwData != dxr::kViewProtocolCopyDataId || !cds->lpData ||
            cds->cbData == 0) {
            break;
        }
        // Length-bounded: trust cbData, not a NUL the sender may have omitted.
        const char* raw = static_cast<const char*>(cds->lpData);
        size_t n = strnlen(raw, cds->cbData);
        const std::string url(raw, n);
        LOG_INFO("WM_COPYDATA launch URL received (%zu bytes)", n);
        const dxr::LaunchArgs a = dxr::ParseLaunchArgs({url});
        for (const std::string& w : a.warnings)
            if (!GsIsOwnFlagWarning(w)) LOG_WARN("launch: %s", w.c_str());
        if (!a.ok()) {
            for (const std::string& e : a.errors) LOG_ERROR("launch: %s", e.c_str());
            ToastF("Refused: %s", a.errors.empty() ? "bad launch URL" : a.errors[0].c_str());
            return TRUE;
        }
        ApplyLaunchArgsLive(hwnd, a);
        return TRUE;
    }
    case WM_NCHITTEST:
        // Shaped borderless mode: the OS only delivers hits inside the
        // region; claim them for normal app input.
        if (g_borderless.load()) return HTCLIENT;
        break;

    case kPhotoAspectMsg: {
        // A camera-rig scene was framed: give the window the photo's shape, so
        // the rest view is the whole photo and not a crop of it. Same area as
        // the window has now, inside the monitor's work area. Only for a plain
        // visible window: never in fullscreen or maximised, never when the
        // launch named its own rect, never borderless or hidden (a workspace
        // owns those), and never again after this (a later user resize stays).
        const int photoW = (int)wParam, photoH = (int)lParam;
        const LONG style = GetWindowLong(hwnd, GWL_STYLE);
        if (photoW <= 0 || photoH <= 0 || g_fullscreen || g_launch.hasRect ||
            g_borderless.load() || IsZoomed(hwnd) || IsIconic(hwnd) ||
            (style & WS_VISIBLE) == 0 || (style & WS_POPUP) != 0) {
            return 0;
        }
        RECT client{};
        GetClientRect(hwnd, &client);
        const double area = (double)(client.right - client.left) * (double)(client.bottom - client.top);
        if (area < 1.0) return 0;
        const double aspect = (double)photoW / (double)photoH;
        double newW = sqrt(area * aspect), newH = newW / aspect;
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfo(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        // The frame as it is on this screen. AdjustWindowRectEx does not know the screen's
        // scaling: on a scaled one it is too small, and the window shrank with every scene.
        RECT outer{};
        GetWindowRect(hwnd, &outer);
        const double padW = (double)((outer.right - outer.left) - (client.right - client.left));
        const double padH = (double)((outer.bottom - outer.top) - (client.bottom - client.top));
        const double maxW = 0.9 * (double)(mi.rcWork.right - mi.rcWork.left) - padW;
        const double maxH = 0.9 * (double)(mi.rcWork.bottom - mi.rcWork.top) - padH;
        if (maxW > 16.0 && newW > maxW) { newW = maxW; newH = newW / aspect; }
        if (maxH > 16.0 && newH > maxH) { newH = maxH; newW = newH * aspect; }
        const int cw = (int)(newW + 0.5), ch = (int)(newH + 0.5);
        if (abs(cw - (int)(client.right - client.left)) < 2 && abs(ch - (int)(client.bottom - client.top)) < 2) {
            return 0;
        }
        const int ow = cw + (int)padW, oh = ch + (int)padH;
        int ox = outer.left, oy = outer.top;
        if (ox + ow > mi.rcWork.right) ox = mi.rcWork.right - ow;
        if (oy + oh > mi.rcWork.bottom) oy = mi.rcWork.bottom - oh;
        if (ox < mi.rcWork.left) ox = mi.rcWork.left;
        if (oy < mi.rcWork.top) oy = mi.rcWork.top;
        SetWindowPos(hwnd, nullptr, ox, oy, ow, oh, SWP_NOZORDER | SWP_NOACTIVATE);
        LOG_INFO("Camera rig window: shaped to the photo's %dx%d (aspect %.4f): client %dx%d -> %dx%d",
                 photoW, photoH, aspect, (int)(client.right - client.left),
                 (int)(client.bottom - client.top), cw, ch);
        return 0;
    }
    case kBorderlessMsg: {
        // Ctrl+T style swap on the window-owning thread; client rect
        // preserved (the avatar recipe). Shaping follows on the render
        // thread once coverage lands.
        const bool borderless = wParam != 0;
        RECT client = {};
        GetClientRect(hwnd, &client);
        POINT tl = {0, 0};
        ClientToScreen(hwnd, &tl);
        // Ctrl+T must never change whether this window is on screen. Under the
        // DisplayXR workspace the runtime hides this HWND at xrCreateSession
        // (its pixels reach the panel through the composed atlas); writing
        // WS_VISIBLE here un-hid it and HWND_TOPMOST then put it on top of the
        // shell. Keep the WS_VISIBLE / WS_MINIMIZE bits exactly as they are,
        // and only touch the z-order while the window is actually on screen.
        const LONG cur = GetWindowLong(hwnd, GWL_STYLE);
        const LONG keep = cur & (WS_VISIBLE | WS_MINIMIZE);
        const bool onScreen = (cur & WS_VISIBLE) != 0 && (cur & WS_MINIMIZE) == 0;
        const DWORD style = (borderless ? WS_POPUP : WS_OVERLAPPEDWINDOW) | (DWORD)keep;
        SetWindowLong(hwnd, GWL_STYLE, (LONG)style);
        RECT want = {tl.x, tl.y, tl.x + client.right, tl.y + client.bottom};
        AdjustWindowRect(&want, style, FALSE);
        // Transparent mode floats above other apps (the avatar behavior):
        // clicks punched through to a window behind activate it, but the
        // scene stays on top. Ctrl+T off returns to the normal z-band.
        HWND zOrder = onScreen ? (borderless ? HWND_TOPMOST : HWND_NOTOPMOST) : nullptr;
        UINT swpFlags = SWP_FRAMECHANGED | SWP_NOACTIVATE | (onScreen ? 0u : SWP_NOZORDER);
        SetWindowPos(hwnd, zOrder, want.left, want.top,
                     want.right - want.left, want.bottom - want.top,
                     swpFlags);
        g_borderless.store(borderless);
        return 0;
    }
    case WM_LBUTTONDOWN:
        // A press on the viewer chrome (or anywhere while the Library shows) never
        // gets here: ChromeWindowMessage / BrowserWindowMessage consumed it.
        SetCapture(hwnd);
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        return 0;

    case WM_USER + 1:
        OpenLoadDialog(hwnd);
        return 0;

    case kBrowserOtherFilesMsg:
        OpenSystemLoadDialog(hwnd);
        return 0;

    case kBrowserAddFolderMsg:
        ChooseBrowserFolder(hwnd);
        return 0;

    case WM_DROPFILES: {
        // Drop a .ply / .spz / .sog scene onto the window. macOS has had this since the
        // Cocoa entry point was written; Windows never wired it. The path goes
        // through the existing QueueSceneLoad — the same entry Ctrl+O and the
        // #228 spatial picker use, with its ValidateSceneFile check and the
        // mutex-guarded handoff to the render thread — so a drop is
        // indistinguishable downstream.
        HDROP drop = (HDROP)wParam;
        const UINT count = DragQueryFileA(drop, 0xFFFFFFFF, nullptr, 0);
        if (count > 0) {
            char path[MAX_PATH] = {};
            if (DragQueryFileA(drop, 0, path, MAX_PATH) > 0) {
                if (count > 1)
                    LOG_INFO("Drop: %u files, loading the first (%s)", count, path);
                QueueSceneLoad(hwnd, std::string(path));
            }
        }
        DragFinish(drop);
        return 0;
    }

    case dxr_capture::kFlashUserMsg:
        // Render thread requested a capture-flash; start it on this thread
        // (the message-pump thread that owns the HWND).
        dxr_capture::TriggerCaptureFlash(hwnd);
        return 0;

    case WM_TIMER:
        if (wParam == dxr_capture::kFlashTimerId) {
            dxr_capture::TickCaptureFlash(hwnd);
            return 0;
        }
        break;

    case WM_KEYDOWN:
        // Space is the user reset: the shared handler raises resetViewRequested
        // for it; this marks that reset as the eased one.
        if (wParam == VK_SPACE) g_resetEaseRequested.store(true);
        if (wParam == VK_ESCAPE) {
            PostMessage(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        if (wParam == VK_F11) {
            ToggleFullscreen(hwnd);
            return 0;
        }
        // Ctrl+O = open a scene (uniform across all demos + platforms, incl. the
        // mediaplayer). Strict: Ctrl must be held. WM_USER+1 runs the picker on
        // the message loop. (Was bare L — retired for the uniform chord.)
        if (wParam == 'O' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            PostMessage(hwnd, WM_USER + 1, 0, 0);
            return 0;
        }
        // I key = capture multi-view atlas
        if (wParam == 'I' || wParam == 'i') {
            g_captureAtlasRequested.store(true);
        }
        // Viewpoints (extras.displayxr.views): PageDown / ] next, PageUp / [
        // previous, Home the opening view, P prints the pose as an entry. Bare
        // keys only; served on the render thread. The Library has the keys while
        // it shows (its handler above returned first).
        if ((GetKeyState(VK_CONTROL) & 0x8000) == 0 && (GetKeyState(VK_MENU) & 0x8000) == 0) {
            if (wParam == VK_NEXT || wParam == VK_OEM_6) g_viewStepRequest.store(1);
            else if (wParam == VK_PRIOR || wParam == VK_OEM_4) g_viewStepRequest.store(2);
            else if (wParam == VK_HOME) g_viewStepRequest.store(3);
            else if (wParam == 'P') g_viewStepRequest.store(4);
        }
        // R = cycle the render quality (Full -> Balanced -> Performance):
        // how many pixels each view renders at on a big window. Live, and
        // remembered for the next launch (gs_render_quality.h).
        if (wParam == 'R' && !(GetKeyState(VK_CONTROL) & 0x8000)) {
            const GsRenderQuality q = gsNextRenderQuality((GsRenderQuality)g_renderQuality.load());
            g_renderQuality.store((int)q);
            const std::string path = gsViewerSettingsPath();
            const bool saved = gsSaveRenderQuality(path, q);
            ToastF("Render quality: %s", gsRenderQualityLabel(q));
            LOG_INFO("Render quality: %s (R)%s%s", gsRenderQualityLabel(q),
                     saved ? ", saved to " : ", NOT saved", saved ? path.c_str() : "");
            return 0;
        }
        // H = show / hide the ghost hands (gestures keep working either way).
        if (wParam == 'H' && g_handOverlay.ready()) {
            const bool on = !g_handsDraw.load();
            g_handsDraw.store(on);
            // The viewer chrome's setting chip names the change by itself (from the
            // ViewerState); the toast is for when no chrome is drawn (see-through,
            // or the chrome unavailable).
            if (!gsbrowser::available() || g_transparentBg.load()) ToastF("Hands %s", on ? "shown" : "hidden");
            LOG_INFO("Hands: ghost hands %s (H)", on ? "shown" : "hidden");
        }
        break;

    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            g_windowWidth = LOWORD(lParam);
            g_windowHeight = HIWORD(lParam);
        }
        return 0;

    case WM_CLOSE:
        // Leave the closing to the session's own exit only while the render thread still
        // reads its events. After a lost session (exitRequested) nobody does, and the
        // window would never close.
        if (g_xr && g_xr->session != XR_NULL_HANDLE && g_xr->sessionRunning && !g_xr->exitRequested &&
            XR_SUCCEEDED(xrRequestExitSession(g_xr->session))) {
            return 0;
        }
        g_running.store(false);
        PostQuitMessage(0);
        return 0;

    case WM_DESTROY:
        // The window can go without the WM_CLOSE above: then nothing else ends the message
        // loop, and the process stays behind without a window.
        g_running.store(false);
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProc(hwnd, msg, wParam, lParam);
}

/*!
 * Create the app window.
 *
 * `borderless` is the --transparent launch: the window is born WS_POPUP +
 * WS_EX_TOPMOST and stays that way. This is transparency Rule 2 — a shaped
 * WS_EX_NOREDIRECTIONBITMAP window can never paint an OS frame, so the style
 * must be right from creation rather than swapped afterwards (the Ctrl+T
 * kBorderlessMsg path exists for the interactive toggle, and posting it at
 * startup would produce exactly the flip this contract promises not to do).
 * `titleSuffix` is APPENDED to WINDOW_TITLE — a launcher can label its window,
 * never impersonate a different app.
 */
static HWND CreateAppWindow(HINSTANCE hInstance, int width, int height, int32_t screenLeft, int32_t screenTop,
                            bool borderless, const std::wstring& titleSuffix) {
    LOG_INFO("Creating application window (%dx%d) at (%d, %d) style=%s", width, height,
             screenLeft, screenTop, borderless ? "WS_POPUP (transparent launch)" : "WS_OVERLAPPEDWINDOW");

    WNDCLASSEX wc = {};
    wc.cbSize = sizeof(WNDCLASSEX);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    // Null background brush + WS_EX_NOREDIRECTIONBITMAP (below) are required
    // by the runtime's transparent-window bridge (DComp + KMT shared texture).
    // Both must be set even when the demo defaults to opaque, because session
    // transparency is wired at xrCreateSession time and cannot be toggled later.
    wc.hbrBackground = nullptr;
    wc.lpszClassName = WINDOW_CLASS;

    if (!RegisterClassEx(&wc)) {
        DWORD err = GetLastError();
        if (err != ERROR_CLASS_ALREADY_EXISTS) {
            LOG_ERROR("Failed to register window class, error: %lu", err);
            return nullptr;
        }
    }

    // Borderless has no non-client area, so AdjustWindowRect would inflate the
    // window past the rect the launcher asked for. Skip it: for WS_POPUP the
    // window rect IS the client rect.
    RECT rect = { 0, 0, width, height };
    if (!borderless) AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);

    std::wstring title = WINDOW_TITLE;
    if (!titleSuffix.empty()) title += L" - " + titleSuffix;

    // INV-1.3: open on the 3D panel (runtime#715 — handle apps otherwise open
    // on the primary monitor on multi-monitor boxes). (screenLeft, screenTop)
    // is the panel top-left in virtual-desktop pixels from
    // XrDisplayDesktopPositionDXR; (0,0) = primary/unknown, a safe default.
    // WS_EX_TOPMOST on the transparent launch matches the avatar: a click
    // punched through to a window behind activates it, but the scene stays on
    // top instead of disappearing under the app the user just clicked.
    const DWORD exStyle = WS_EX_NOREDIRECTIONBITMAP | (borderless ? WS_EX_TOPMOST : 0u);
    const DWORD style = borderless ? (WS_POPUP | WS_VISIBLE) : WS_OVERLAPPEDWINDOW;
    HWND hwnd = CreateWindowEx(exStyle, WINDOW_CLASS, title.c_str(),
        style,
        screenLeft, screenTop,
        rect.right - rect.left, rect.bottom - rect.top,
        nullptr, nullptr, hInstance, nullptr);

    if (!hwnd) {
        LOG_ERROR("Failed to create window, error: %lu", GetLastError());
        return nullptr;
    }

    // Accept dropped .ply / .spz / .sog scenes (WM_DROPFILES). This sets the
    // WS_EX_ACCEPTFILES *extended* style, so it survives any later GWL_STYLE
    // rewrite (borderless/fullscreen swaps touch the plain style only).
    DragAcceptFiles(hwnd, TRUE);

    LOG_INFO("Window created: 0x%p", hwnd);
    return hwnd;
}

struct PerformanceStats {
    std::chrono::high_resolution_clock::time_point lastTime;
    float deltaTime = 0.0f;
    float fps = 0.0f;
    float frameTimeMs = 0.0f;
    int frameCount = 0;
    float fpsAccumulator = 0.0f;
};

static void UpdatePerformanceStats(PerformanceStats& stats) {
    auto now = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::microseconds>(now - stats.lastTime);
    stats.deltaTime = duration.count() / 1000000.0f;
    stats.frameTimeMs = duration.count() / 1000.0f;
    stats.lastTime = now;
    stats.fpsAccumulator += stats.deltaTime;
    stats.frameCount++;
    if (stats.fpsAccumulator >= 1.0f) {
        stats.fps = stats.frameCount / stats.fpsAccumulator;
        stats.frameCount = 0;
        stats.fpsAccumulator = 0.0f;
    }
}

// Render a simple "no scene" placeholder by clearing to dark gray.
//
// `vkCmdClearColorImage` is NOT a byte write — like every other image write it
// converts through the image's FORMAT. This app asks for an honest `_SRGB`
// swapchain (displayxr-common's color_policy.h picks it), so a clear value goes
// in as scene-linear and is sRGB-ENCODED on the way to memory: the authored
// {0.1, 0.1, 0.12} stored (89, 89, 97) where the authored bytes are (26, 26,
// 31) — far too bright. So the authored display-referred colour is linearised
// first, and the hardware's encode puts the authored bytes back.
//
// This is the same question #124 answered for the splat path (which composites
// display-referred into an UNORM target and reaches the swapchain by a
// byte-exact copy), reusing its predicate `gsIsSrgbFormat`. This clear was the
// one write left going in raw. Alpha is deliberately untouched: an `_SRGB`
// format encodes RGB only, its alpha channel is plain UNORM.
static void RenderPlaceholder(VkDevice device, VkQueue queue, VkCommandPool cmdPool,
                               VkImage image, VkFormat format,
                               uint32_t width, uint32_t height) {
    VkCommandBufferAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocInfo.commandPool = cmdPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;

    VkCommandBuffer cmd;
    vkAllocateCommandBuffers(device, &allocInfo, &cmd);

    VkCommandBufferBeginInfo beginInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &beginInfo);

    // Transition to TRANSFER_DST
    VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    // Authored display-referred (sRGB-encoded), like every colour picked by eye.
    static const float kPlaceholderRgb[3] = {0.1f, 0.1f, 0.12f};
    const bool srgbTarget = gsIsSrgbFormat(format);
    auto ch = [&](int i) {
        return srgbTarget ? dxr::DisplayReferredToSceneLinear(kPlaceholderRgb[i])
                          : kPlaceholderRgb[i];
    };
    VkClearColorValue clearColor = {{ch(0), ch(1), ch(2), 1.0f}};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearColor, 1, &range);

    // Transition to COLOR_ATTACHMENT
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    vkEndCommandBuffer(cmd);

    VkSubmitInfo submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    vkQueueSubmit(queue, 1, &submitInfo, VK_NULL_HANDLE);  // dxr-lint: allow-blocking-submit no-scene placeholder only
    vkQueueWaitIdle(queue);

    vkFreeCommandBuffers(device, cmdPool, 1, &cmd);
}

// Standalone (own window) vs. running as a client of the workspace shell's
// external multi-compositor — signalled by the current rendering mode not being
// requestable (the shell owns the mode). Same predicate the foreground-clip
// path uses; kept in one place so the two can't drift.
static bool IsStandaloneSession(const XrSessionManager* xr) {
    return (xr->renderingModeCount == 0) ||
           (xr->currentModeIndex < xr->renderingModeCount &&
            xr->renderingModeIsRequestable[xr->currentModeIndex]);
}

// Idle auto-orbit gate. The turntable is a screensaver for a scene sitting in
// its own opaque window. In standalone transparent mode (Ctrl+T) the scene is
// punched through onto the user's desktop as a floating object, and a floating
// object that spins by itself reads as a glitch rather than as an idle
// screensaver. Under the workspace shell there is no punch-through illusion to
// break (the app is a framed tile in a composed scene), so the turntable keeps
// running there.
//
// This is a live gate, NOT a state change: 'M' (and the set_auto_orbit MCP
// tool) still own animateEnabled, and the turntable resumes — after a fresh
// 10 s idle countdown, since the caller holds lastInputTimeSec at "now" while
// engaged — as soon as the condition clears.
//
// The modelviewer's sibling gate has a second arm for a playing animation clip;
// splat scenes carry no clips, so there is nothing to hold against here.
// Second arm: a launch --pose. The sender picked the side of the object the
// window must open on, so the turntable would quietly undo the one thing the
// launch asked for after 10 s of nobody touching anything. This does not
// depend on transparency — a framed (`transparent=0`) undock is just as much a
// "show it like this" statement — and it lifts on the first user input, which
// is the point at which the opening pose has served its purpose.
static bool AutoOrbitSuppressed(const XrSessionManager* xr) {
    if (g_openingPoseHeld.load(std::memory_order_relaxed)) return true;
    // Never on the camera rig: a photo-lifted cloud has no support more than
    // ~15 deg off the capture axis, so a turntable shows floaters rather than
    // parallax. Gated here rather than by clearing animateEnabled, because the
    // Space-reset path re-asserts that flag every time.
    if (g_cameraRigActive.load(std::memory_order_relaxed)) return true;
    // Nor when the chrome's Object choice puts a photo scene on the display rig.
    if (g_photoScene.load(std::memory_order_relaxed)) return true;
    // Nor while the scene is hidden for a load (gs_load_wait.h). Render thread, like the
    // queue that hides it.
    if (g_gsRenderer.sceneHidden()) return true;
    return g_transparentBg.load() && IsStandaloneSession(xr);
}

// Locate both hands at display time, run the pinch gestures and fold the
// result into the shared input state exactly where the mouse would put it:
//   display rig: yaw/pitch += (shared handler sign, pitch clamp 1.4 rad),
//                zoom multiplies scaleFactor (zoomFactor in camera mode);
//   camera rig:  the scene turns (mouse turntable sign) inside the comfort
//                cone, zoom drives the camera-rig zoom target like the wheel.
static void ApplyHandGestures(XrSessionManager& xr, XrTime displayTime) {
    g_handTracking.locate(xr.localSpace, displayTime);
    gshands::HandGestureFrame hf;
    hf.timeSec = McpNowSec();
    // LOCAL joints are canvas-scaled when the window is smaller than the panel
    // (runtime ADR-034 Amendment 7): measure drags in full-display metres.
    hf.lengthScale = (g_handCanvasHeightM > 0.f && xr.displayHeightM > 0.f)
                         ? xr.displayHeightM / g_handCanvasHeightM
                         : 1.f;
    for (int h = 0; h < 2; ++h)
        gshands::HandTracking::toGestureSample(g_handTracking.hand(h), hf.hand[h]);
    const gshands::HandGestureDelta hg = g_handGestures.update(hf);
    g_handDragging.store(hg.any(), std::memory_order_relaxed);

    // Fling, hand side: a clean one-hand release may fling, a lost hand never
    // does, a two-hand gesture catches any coast.
    if (hg.any() || hg.orbitEnd != gshands::OrbitEnd::Ongoing) {
        const bool camRig = g_cameraRigActive.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(g_inputMutex);
        const double ht = McpNowSec();
        const bool handDrag = g_orbitMotion.dragging() &&
                              g_orbitMotion.dragSource() == gsorbit::OrbitSource::Hand;
        if (hg.orbitEnd == gshands::OrbitEnd::Released && handDrag && !camRig) {
            g_orbitMotion.endDrag(ht, g_inputState.yaw, g_inputState.pitch);
            LogFlingVerdict("pinch");
        } else if (hg.orbitEnd != gshands::OrbitEnd::Ongoing) {
            g_orbitMotion.cancelDrag();
        }
        if (hg.oneHandOrbit && !camRig) {
            if (!(g_orbitMotion.dragging() && g_orbitMotion.dragSource() == gsorbit::OrbitSource::Hand))
                g_orbitMotion.beginDrag(gsorbit::OrbitSource::Hand, ht, g_inputState.yaw, g_inputState.pitch);
        } else if (hg.twoHand && !g_orbitMotion.inputSuppressed()) {
            if (g_orbitMotion.dragging()) g_orbitMotion.cancelDrag();
            g_orbitMotion.stop();
        }
    }

    if (hg.doublePinch || hg.any()) {
        const double now = McpNowSec();
        const bool camRig = g_cameraRigActive.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(g_inputMutex);
        if (hg.doublePinch) {
            g_inputState.resetViewRequested = true;   // what Space does
            g_resetEaseRequested.store(true);         // ... and glides like Space
            LOG_INFO("Hands: double pinch -> reset view");
        }
        if (hg.any()) {
            if (camRig && !g_roamActive.load()) {
                // The mouse turns the scene by GsOrbitFromDrag's gain per canvas
                // fraction; the hand's drag in display heights gets the same.
                const float k = g_handGestures.config().orbitRadPerM;
                // Per axis, like the mouse: dx over the width, dy over the height.
                const float wM = xr.displayWidthM > 0.f ? xr.displayWidthM : 0.53f;
                const float hM = xr.displayHeightM > 0.f ? xr.displayHeightM : 0.3f;
                const GsOrbit d = GsOrbitFromDrag(-hg.yaw / k / wM, -hg.pitch / k / hM);
                g_inputState.yaw += d.yaw;
                g_inputState.pitch += d.pitch;
                g_camRig.ClampOrbit(g_inputState.yaw, g_inputState.pitch);
                if (hg.zoom != 1.f) {
                    const float from = g_camRigZoomRelaxing.load() ? g_camRigZoomCur.load()
                                                                   : g_camRigZoomTarget.load();
                    g_camRigZoomTarget.store(GsClampCameraRigZoom(from * hg.zoom));
                    g_camRigZoomRelaxing.store(false);
                    g_camRigZoomLastWheelSec.store(now);
                }
            } else {
                // Glitch guard: a tracking jump (or a hand that reappears
                // mid-pinch) must not spin the scene round in one frame.
                const float kMaxStep = 0.35f;   // rad per frame, ~20 deg
                g_inputState.yaw += std::clamp(hg.yaw, -kMaxStep, kMaxStep);
                g_inputState.pitch += std::clamp(hg.pitch, -kMaxStep, kMaxStep);
                g_inputState.pitch = OrbitPitch(kGsOrbitPitchLimit).clamp(g_inputState.pitch);
                float& z = g_inputState.cameraMode ? g_inputState.viewParams.zoomFactor
                                                   : g_inputState.viewParams.scaleFactor;
                z *= hg.zoom;
                if (z < 0.1f) z = 0.1f;
                if (z > 10.0f) z = 10.0f;
            }
        }
        static bool s_firstGestureLogged = false;
        if (hg.any() && !s_firstGestureLogged &&
            (hg.yaw != 0.f || hg.pitch != 0.f || hg.zoom != 1.f)) {
            s_firstGestureLogged = true;
            LOG_INFO("Hands: first %s gesture moved the view (%s rig): d_yaw %.4f d_pitch %.4f zoom x%.4f "
                     "(lengthScale %.3f = display %.3f m / canvas %.3f m)",
                     hg.twoHand ? "two-hand" : "one-hand", camRig ? "camera" : "display",
                     hg.yaw, hg.pitch, hg.zoom, hf.lengthScale, xr.displayHeightM, g_handCanvasHeightM);
        }
        if (hg.oneHandOrbit && g_orbitMotion.dragging() &&
            g_orbitMotion.dragSource() == gsorbit::OrbitSource::Hand)
            g_orbitMotion.dragSample(McpNowSec(), g_inputState.yaw, g_inputState.pitch);
        // A pinch is user input: parks the idle turntable and lifts a
        // launch --pose hold, as the mouse does.
        g_inputState.lastInputTimeSec = now;
        g_inputState.animationActive = false;
        g_openingPoseHeld.store(false, std::memory_order_relaxed);
    }

    if (g_handTracking.anyActive() && !g_handsEverSeen) {
        g_handsEverSeen = true;
        ToastF("Hands detected - pinch+drag rotates, two-hand pinch zooms");
        LOG_INFO("Hands detected: pinch+drag rotates, two-hand pinch zooms, double pinch resets");
    }
}

// ============================================================================
// The viewer chrome's state and presses (3dgs_common/browser/browser_hud.h)
// ============================================================================

// The info panel (Tab): rebuilt by the render thread from the old HUD readout, at
// 4 Hz while it shows; read by BuildViewerState (same thread).
static std::vector<std::string> g_infoLines;

static std::string ChromeUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n, nullptr, nullptr);
    return out;
}

// 3D depth (the dock's - / =): the same edit the shared handler's - / = keys make
// (steadyIpdFactor is the ModeSwitch ramp target; ipdFactor is seeded in lockstep for
// the idle path). Caller holds g_inputMutex.
static void AdjustDepth_locked(float delta) {
    ViewParams& vp = g_inputState.viewParams;
    float v = vp.steadyIpdFactor + delta;
    if (v < 0.1f) v = 0.1f;
    if (!g_inputState.cameraMode && v > 1.0f) v = 1.0f;
    vp.steadyIpdFactor = v;
    vp.ipdFactor = v;
    vp.steadyParallaxFactor = v;
    vp.parallaxFactor = v;
}

// Render thread, every frame: the viewer as the chrome shows it. `autoRotate` is the
// user's M state (the snapshot's flag is cleared for a frame the auto-orbit is held);
// `chromeToast`: the chrome draws the toast (dxr::ToastState) this frame.
static gsbrowser::ViewerState BuildViewerState(const XrSessionManager* xr, const InputState& in,
                                               bool autoRotate, bool camRig, bool chromeToast) {
    gsbrowser::ViewerState v;
    bool haveScene = false;
    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        haveScene = g_gsRenderer.hasScene();
        if (haveScene) v.title = g_loadedFileName;  // none while a load replaces it
        v.roam_rig = haveScene && g_gsRenderer.sceneMeasurements().walk != nullptr;
    }
    v.library = IsStandaloneSession(xr) && gsbrowser::available();
    v.mac_keys = false;
    bool any3D = false, requestable3D = false;
    for (uint32_t i = 0; i < xr->renderingModeCount && i < 8; i++) {
        if (!xr->renderingModeDisplay3D[i]) continue;
        any3D = true;
        if (xr->renderingModeIsRequestable[i]) requestable3D = true;
    }
    v.have3D = any3D;
    v.mode_locked = !requestable3D;  // a workspace controller owns the mode
    v.is3D = xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount &&
             xr->renderingModeDisplay3D[xr->currentModeIndex];
    v.mode_busy = xr->modeSwitch.active();
    // No turntable on a photo scene, on either rig.
    v.auto_rotate_available = !camRig && !g_photoScene.load(std::memory_order_relaxed);
    v.auto_rotate = autoRotate && v.auto_rotate_available;
    v.rig_available = g_sceneRigAvailable.load(std::memory_order_relaxed) && haveScene;
    v.scene_rig = camRig;
    // Ctrl+T works in every session (standalone: borderless + region punch-through).
    v.see_through_available = true;
    v.see_through = g_transparentBg.load();
    // See-through: draw nothing (no bars, no dock, no chip); the legacy toast layer
    // carries the messages a --transparent window still owes (a download's progress).
    v.visible = !v.see_through;
    char depth[16];
    snprintf(depth, sizeof(depth), "%d%%", (int)(in.viewParams.steadyIpdFactor * 100.0f + 0.5f));
    v.depth = depth;
    v.depth_down = in.viewParams.steadyIpdFactor > 0.105f;  // AdjustDepth_locked's range
    v.depth_up = in.cameraMode || in.viewParams.steadyIpdFactor < 0.995f;
    v.hands_available = g_handOverlay.ready();
    v.hands = v.hands_available && g_handsDraw.load(std::memory_order_relaxed);
    v.info = in.hudVisible;
    if (in.hudVisible) v.info_lines = g_infoLines;
    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        v.views = g_views.nav.Names();
        v.view_rigs = g_views.rigLabels;
        v.view_current = g_views.nav.Current();
        v.view_detail = g_views.nav.Detail();
    }
    v.view_rig_now = GsRigLabel(camRig ? GsRigKind::Camera : GsRigKind::Display);
    if (chromeToast) {
        std::wstring text;
        float alpha = 0.0f;
        if (g_toast.Snapshot(text, alpha)) {
            v.toast = ChromeUtf8(text);
            v.toast_alpha = alpha;
        }
    }
    v.loading = g_loadingAlpha.load();  // a scene is loading: the wait animation in its place
    return v;
}

// Render thread: one press on the chrome. Every request goes through the door the
// matching key uses, so the result is the same (the 2D/3D switch raises the
// Ctrl+Shift+2 / +1 request and the dxr::ModeSwitch glide runs; Reset is Space's
// eased reset; Hands is H).
static void HandleViewerPress(HWND hwnd, const gsbrowser::ViewerPress& p) {
    {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        g_inputState.lastInputTimeSec = McpNowSec();  // user input: the idle clocks restart
        g_inputState.animationActive = false;
        g_openingPoseHeld.store(false, std::memory_order_relaxed);
        switch (p.action) {
        case gsbrowser::ViewerAction::Mode2D: dxr::ApplyModeKey(g_inputState, dxr::ModeKeyAction::To2D); break;
        case gsbrowser::ViewerAction::Mode3D: dxr::ApplyModeKey(g_inputState, dxr::ModeKeyAction::To3D); break;
        case gsbrowser::ViewerAction::AutoRotate: g_inputState.animateToggleRequested = true; break;
        case gsbrowser::ViewerAction::Reset:
            g_inputState.resetViewRequested = true;
            g_resetEaseRequested.store(true);  // glides like Space
            break;
        case gsbrowser::ViewerAction::SeeThrough: g_inputState.transparentBgToggleRequested = true; break;
        case gsbrowser::ViewerAction::DepthDown: AdjustDepth_locked(-0.1f); break;
        case gsbrowser::ViewerAction::DepthUp: AdjustDepth_locked(+0.1f); break;
        case gsbrowser::ViewerAction::Info: g_inputState.hudVisible = !g_inputState.hudVisible; break;
        default: break;
        }
    }
    switch (p.action) {
    case gsbrowser::ViewerAction::Back:
        if (!gsbrowser::request_show()) PostMessage(hwnd, kBrowserOtherFilesMsg, 0, 0);
        break;
    case gsbrowser::ViewerAction::Open:
        // The Library has "Other files..."; Open goes to the system's dialog directly.
        PostMessage(hwnd, kBrowserOtherFilesMsg, 0, 0);
        break;
    case gsbrowser::ViewerAction::Rig: {
        // The framing takes g_inputMutex itself: never call it holding that lock.
        std::lock_guard<std::mutex> sceneLock(g_sceneMutex);
        SwitchRig_locked(p.option == 1);
        break;
    }
    case gsbrowser::ViewerAction::Viewpoint: {
        std::lock_guard<std::mutex> sceneLock(g_sceneMutex);
        GoToView_locked(p.option, "dock");
        break;
    }
    case gsbrowser::ViewerAction::Hands:
        if (g_handOverlay.ready()) {
            const bool on = !g_handsDraw.load();
            g_handsDraw.store(on);
            LOG_INFO("Hands: ghost hands %s (chrome)", on ? "shown" : "hidden");
        }
        break;
    default: break;
    }
}

static void RenderThreadFunc(
    HWND hwnd,
    XrSessionManager* xr,
    VkDevice vkDevice,
    VkQueue graphicsQueue,
    uint32_t queueFamilyIndex,
    VkInstance vkInstance,
    VkPhysicalDevice physDevice,
    std::vector<VkImage>* swapchainVkImages,
    HudRenderer* hud,
    uint32_t hudWidth,
    uint32_t hudHeight,
    VkBuffer hudStagingBuffer,
    void* hudStagingMapped,
    VkCommandPool hudCmdPool,
    std::vector<XrSwapchainImageVulkanKHR>* hudSwapchainImages,
    VkCommandPool loadBtnCmdPool,
    std::vector<XrSwapchainImageVulkanKHR>* loadBtnSwapchainImages,
    uint32_t loadBtnWidth,
    uint32_t loadBtnHeight)
{
    LOG_INFO("[RenderThread] Started");

    // Depth-aware cursor: the runtime draws it in front of the splats where
    // they pop out of the glass; the app supplies the depth (the renderer's
    // splat ray cast). Until the D3D11/D3D12 compositors draw it (runtime
    // #1944) willDraw stays false here and the OS cursor stays: inert.
    dxr::CursorDepth cursor;
    gsdemo::CursorDepthAdoption cursorAdopt;
    cursorAdopt.setup(cursor, g_gsRenderer.rayCaster(), XrCursorDepthSpecVersion());
    if (!cursorAdopt.scripted()) cursor.setWindowWin32(hwnd);

    PerformanceStats perfStats = {};
    perfStats.lastTime = std::chrono::high_resolution_clock::now();
    bool browserHeldCursor = false;  // the Library parked the depth cursor off the canvas

    // Command pool for placeholder rendering
    VkCommandPool renderCmdPool = VK_NULL_HANDLE;
    {
        VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = queueFamilyIndex;
        vkCreateCommandPool(vkDevice, &poolInfo, nullptr, &renderCmdPool);
    }

    while (g_running.load() && !xr->exitRequested) {
        // Stored viewpoints: serve a key's step, then advance the move (a camera-rig
        // move unwinds the scene orbit it started from). Before the input snapshot,
        // so this frame sees it.
        {
            static double s_viewLast = 0.0;
            const double vnow = GsSteadyNowSec();
            float vdt = (s_viewLast > 0.0) ? (float)(vnow - s_viewLast) : 0.0f;
            s_viewLast = vnow;
            std::lock_guard<std::mutex> sceneLock(g_sceneMutex);
            switch (g_viewStepRequest.exchange(0)) {
            case 1: GoToView_locked(g_views.nav.NextIndex(), "key"); break;
            case 2: GoToView_locked(g_views.nav.PrevIndex(), "key"); break;
            case 3: GoToView_locked(g_views.nav.HomeIndex(), "key"); break;
            case 4: PrintViewEntry_locked(); break;
            default: break;
            }
            const bool camRigNow = g_cameraRigActive.load(std::memory_order_relaxed) && g_camRig.valid;
            float oy = 0.0f, op = 0.0f;
            {
                std::lock_guard<std::mutex> lock(g_inputMutex);
                oy = g_inputState.yaw;
                op = g_inputState.pitch;
            }
            g_views.Tick(vdt, camRigNow, oy, op);
            if (g_views.trans.Moving() && camRigNow) {
                std::lock_guard<std::mutex> lock(g_inputMutex);
                g_inputState.yaw = oy;
                g_inputState.pitch = op;
            }
        }
        InputState inputSnapshot;
        bool resetRequested = false;
        bool animateToggle = false;
        bool loadReq = false;
        bool modeKeyHint = false;   // bare V under the chord -> dxr::kModeChordHint toast
        uint32_t windowW, windowH;
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            // Fling coast: advance it on the shared pose, so the input handlers
            // and the copy-back below see the same yaw/pitch.
            if (g_orbitMotion.coasting()) {
                static double s_coastLast = 0.0;
                const double now = GsSteadyNowSec();
                float dt = (s_coastLast > 0.0) ? (float)(now - s_coastLast) : 0.0f;
                if (dt > 0.1f) dt = 0.1f;
                s_coastLast = now;
                if (g_cameraRigActive.load(std::memory_order_relaxed) || g_inputState.resetViewRequested) {
                    g_orbitMotion.stop();
                    s_coastLast = 0.0;
                } else {
                    gsorbit::OrbitPose pose;
                    pose.yaw = g_inputState.yaw;
                    pose.pitch = g_inputState.pitch;
                    g_orbitMotion.step(dt, pose);
                    g_inputState.yaw = pose.yaw;
                    g_inputState.pitch = pose.pitch;
                    // Coasting is still the user's motion: hold the idle turntable off.
                    g_inputState.lastInputTimeSec = McpNowSec();   // the clock the handlers stamp with
                    g_inputState.animationActive = false;
                    if (!g_orbitMotion.coasting()) {
                        s_coastLast = 0.0;
                        LOG_INFO("orbit: coast ended");
                    }
                }
            }
            g_depthMemory.sync(g_inputState.viewParams, !g_inputState.cameraMode);
            inputSnapshot = g_inputState;
        }
        // The pose as the user left it last frame: where an eased reset starts
        // (the shared UpdateCameraMovement below applies its own reset first).
        const InputState preMove = inputSnapshot;
        // No pitch sign flip: since W7 (#396) gs_renderer flips Vulkan-Y at
        // the RASTER stage (preprocess.comp), not by reflecting the view
        // matrix, so the shared input_handler's `-= dy` cube_handle
        // convention drives the camera directly — drag-down → look-down.
        float renderPitch = inputSnapshot.pitch;
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            resetRequested = g_inputState.resetViewRequested;
            animateToggle = g_inputState.animateToggleRequested;
            loadReq = g_inputState.loadRequested;
            g_inputState.resetViewRequested = false;
            g_inputState.teleportRequested = false;
            g_inputState.fullscreenToggleRequested = false;
            // ModeSwitch consumes the mode-key flags (Ctrl+Shift+3/2/1, 2-8) off
            // inputSnapshot (captured above); clear them on the shared state so they
            // fire exactly once.
            g_inputState.cycleRenderingModeRequested = false;
            g_inputState.absoluteRenderingModeRequested = -1;
            // Bare V is retired DisplayXR-wide (the shared handler resolves the
            // chord): for one release it only asks for the hint toast.
            modeKeyHint = g_inputState.modeKeyHintRequested;
            g_inputState.modeKeyHintRequested = false;
            // T (eye-tracking MANAGED/MANUAL) is a cube-test-app key only: this
            // demo stays on the runtime default (MANAGED). Clear the shared flag
            // so it never latches.
            g_inputState.eyeTrackingModeToggleRequested = false;
            if (g_inputState.transparentBgToggleRequested) {
                g_inputState.transparentBgToggleRequested = false;
                bool now = !g_transparentBg.load();
                g_transparentBg.store(now);
                LOG_INFO("Transparent background: %s (Ctrl+T)", now ? "ON" : "OFF");
                // #833: transparent mode = borderless + region punch-through.
                PostMessage(hwnd, kBorderlessMsg, now ? 1 : 0, 0);
            }
            g_inputState.animateToggleRequested = false;
            g_inputState.loadRequested = false;
            if (animateToggle) {
                g_inputState.animateEnabled = !g_inputState.animateEnabled;
                inputSnapshot.animateEnabled = g_inputState.animateEnabled;
            }
            windowW = g_windowWidth;
            windowH = g_windowHeight;
        }

        if (modeKeyHint) g_toast.Show(dxr::kModeChordHint);

        // Ctrl+O: the window thread shows the Library (standalone) or the system dialog.
        if (loadReq) {
            PostMessage(hwnd, WM_USER + 1, 0, 0);
        }

        // Drain a queued scene load (set by OpenLoadDialog on the main
        // thread). We must run loadScene here because it submits Vulkan work
        // on the graphics queue, and that queue is exclusively driven by this
        // (render) thread for per-frame submissions — see g_pendingLoadPath.
        if (g_loadRequested.exchange(false, std::memory_order_acquire)) {
            std::string path;
            {
                std::lock_guard<std::mutex> lock(g_pendingLoadPathMutex);
                path = std::move(g_pendingLoadPath);
                g_pendingLoadPath.clear();
            }
            if (!path.empty()) {
                LOG_INFO("Loading 3DGS scene: %s", path.c_str());
                std::lock_guard<std::mutex> lock(g_sceneMutex);
                const bool fromDownload = g_pendingLoadIsDownload.exchange(false);
                // In the background: a wait animation until this one lands.
                StartSceneLoad(hwnd, path, /*recent=*/!fromDownload, /*backFromLibrary=*/true, /*box=*/true);
            }
        }
        // A scene loading in the background uploads a piece, or is swapped in (and
        // its `done` runs). Here, before this frame's scene is read.
        {
            std::lock_guard<std::mutex> lock(g_sceneMutex);
            g_loads.Pump(g_gsRenderer);
            // See-through draws no HUD, so there the old scene stays until the new one is in.
            g_loadingAlpha.store(g_loads.UpdateWait(g_gsRenderer, gsbrowser::available() && !g_transparentBg.load()));
        }

        // A WM_COPYDATA re-launch that changed only the pose/margin, with no
        // new scene to frame. Same entry point as a load, so there is exactly
        // one place that decides what "framed" means.
        if (g_reframeRequested.exchange(false, std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lock(g_sceneMutex);
            LOG_INFO("Re-framing the loaded scene for a new launch pose/margin");
            ApplyRigForLoadedScene_locked();
        }

        // A load or re-frame above queued its framing as a reset AFTER this frame's
        // reset flag was read (top of the loop): take it now, so the scene's first
        // frame is drawn at its opening view, not at the pose from before the load.
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            if (g_inputState.resetViewRequested) {
                g_inputState.resetViewRequested = false;
                resetRequested = true;
            }
        }

        // The Library: service what the user did on it, and the mode borrow (it
        // shows flat, or in 3D with its grid switch on; the old mode is handed back).
        {
            std::string pick;
            if (gsbrowser::take_pick(pick)) {
                // Never QueueSceneLoad's MessageBox on this thread: a toast instead.
                if (SceneFileReadable(pick)) {
                    QueueSceneLoad(hwnd, pick);
                } else {
                    // A Recent entry (or a folder's file) that cannot be read now: it leaves
                    // Recent, and the Library comes back saying so instead of closing on nothing.
                    LOG_WARN("Library pick cannot be read: %s", pick.c_str());
                    gsbrowser::forget_recent(pick);
                    gsbrowser::show_notice("Could not open " + GetPlyFilename(pick));
                    gsbrowser::request_show();
                }
            }
            if (gsbrowser::take_other_files()) PostMessage(hwnd, kBrowserOtherFilesMsg, 0, 0);
            if (gsbrowser::take_add_folder()) PostMessage(hwnd, kBrowserAddFolderMsg, 0, 0);
            int32_t flat = -1, mode3d = -1;
            for (uint32_t i = 0; i < xr->renderingModeCount && i < 8; i++) {
                if (!xr->renderingModeIsRequestable[i]) continue;
                if (flat < 0 && !xr->renderingModeDisplay3D[i]) flat = (int32_t)i;
                if (mode3d < 0 && xr->renderingModeDisplay3D[i]) mode3d = (int32_t)i;
            }
            gsbrowser::update_mode_borrow(xr->currentModeIndex, flat, mode3d, [&inputSnapshot](uint32_t mode) {
                inputSnapshot.absoluteRenderingModeRequested = (int32_t)mode;
            });
            if (gsbrowser::showing()) {
                cursor.setPointerUV(-1.0f, -1.0f);  // off the canvas: the OS cursor, no depth cursor
                browserHeldCursor = true;
            } else if (browserHeldCursor) {
                browserHeldCursor = false;
                if (!cursorAdopt.scripted()) cursor.clearPointerUV();  // the window's pointer again
            }
        }

        // Rendering mode requests (Ctrl+Shift+3/2/1, 2-8, the chrome's switch) through the
        // shared ModeSwitch sequencer: eases viewParams.ipdFactor around the switch
        // and fires xrRequestDisplayRenderingModeDXR on the right frame. Ramped ipd
        // lands on inputSnapshot.viewParams.ipdFactor (what the render path reads).
        // Runtime owns current mode via xr->currentModeIndex.
        XrSessionUpdateModeSwitch(*xr, inputSnapshot, perfStats.deltaTime);

        UpdatePerformanceStats(perfStats);
        {
            GsRenderQuality q = (GsRenderQuality)g_renderQuality.load();
            std::string line;
            if (g_qualityCycler.tick(std::chrono::duration<double>(
                                         std::chrono::steady_clock::now().time_since_epoch()).count(),
                                     q, line)) {
                g_renderQuality.store((int)q);
                LOG_INFO("%s", line.c_str());
            }
        }
        g_currentFps.store(perfStats.fps, std::memory_order_relaxed);

        // Auto-orbit gate (see AutoOrbitSuppressed). Drop the turntable for this
        // frame without touching the user's 'M' state, and hold the idle clock
        // at "now" so the 10 s countdown restarts when the gate clears — leaving
        // it stale would snap the orbit on the instant the user exits
        // transparent mode.
        const bool orbitEnabledByUser = inputSnapshot.animateEnabled;
        const bool orbitSuppressed = orbitEnabledByUser && AutoOrbitSuppressed(xr);
        if (orbitSuppressed) {
            inputSnapshot.animateEnabled = false;
            inputSnapshot.lastInputTimeSec = McpNowSec();
        }
        UpdateCameraMovement(inputSnapshot, perfStats.deltaTime, xr->displayHeightM);

        // Re-derive the base against the viewport the runtime actually resolved
        // (published from the previous frame's locate) and advance the move.
        // Runs before the reset block so a Space in the same frame wins.
        RefitForViewport(perfStats.deltaTime);
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            inputSnapshot.viewParams.virtualDisplayHeight =
                g_inputState.viewParams.virtualDisplayHeight;
        }

        // On Space-reset: shared UpdateCameraMovement returns to (0,0,0) + default
        // vHeight. For the splat demo, restore the per-scene auto-fit pose instead.
        //
        // The camera rig's rest pose is the capture camera, and there is nothing
        // else to return to: no fit, no zoom, no turntable. Absolute, like the
        // display rig's reset, so repeated presses cannot drift.
        const bool camRigActive =
            g_cameraRigActive.load(std::memory_order_relaxed) && g_camRig.valid;
        // The user reset (Space / double pinch) glides; every other reset (a
        // scene load's framing, MCP reset_camera) stays instant and ends a glide.
        // A user reset (Space, double pinch, the dock's Reset): the "View reset" chip.
        // A scene load's framing and MCP reset_camera are resets too, but not the user's.
        if (resetRequested && g_resetEaseRequested.load()) gsbrowser::chrome_note_reset();
        const bool roaming = camRigActive && g_roamActive.load();
        const bool easeReset = resetRequested && g_resetEaseRequested.exchange(false) && !roaming &&
                               g_resetOmega > 0.0f && (camRigActive || g_fitValid.load());
        if (resetRequested && !easeReset) g_resetGlide.active = false;
        if (g_resetGlideCancel.exchange(false) && g_resetGlide.active) {
            g_resetGlide.active = false;
            LOG_INFO("Reset glide: ended by an MCP camera tool (instant pose)");
        }
        const float camZoomBeforeReset = g_camRigZoomCur.load();
        if (resetRequested && camRigActive) {
            inputSnapshot.cameraPosX = g_camRig.restPosition[0];
            inputSnapshot.cameraPosY = g_camRig.restPosition[1];
            inputSnapshot.cameraPosZ = g_camRig.restPosition[2];
            inputSnapshot.yaw = 0.0f;
            inputSnapshot.pitch = 0.0f;
            inputSnapshot.viewParams.scaleFactor = 1.0f;
            g_camRigZoomTarget.store(1.0f);
            g_camRigZoomCur.store(1.0f);
            g_camRigZoomRelaxing.store(false);
            renderPitch = 0.0f;
        } else if (resetRequested && g_fitValid.load()) {
            inputSnapshot.cameraPosX = g_fitCenter[0];
            inputSnapshot.cameraPosY = g_fitCenter[1];
            inputSnapshot.cameraPosZ = g_fitCenter[2];
            inputSnapshot.yaw = g_fitYaw;
            inputSnapshot.pitch = g_fitPitch;
            inputSnapshot.viewParams.virtualDisplayHeight = g_fitVHeight;
            // The launch --pose's zoom is part of the framed pose too, so
            // Space returns to the pose the window opened at rather than to a
            // 1.0 the launcher never asked for. Without a --pose this is 1.0,
            // which is what the shared reset already produced.
            inputSnapshot.viewParams.scaleFactor = g_fitZoom;
            renderPitch = inputSnapshot.pitch;
            // Land any in-flight refit on the reset target so the animation
            // cannot drag the base back off it over the next frames.
            g_fitTransition.start(g_fitVHeight, g_fitVHeight, 0.0f);
        }

        // Eased reset: the block above wrote the TARGET pose; start the glide from
        // where the user was, then step it (this frame included).
        if (easeReset) {
            GsResetGlide& g = g_resetGlide;
            g.active = true;
            g.camRig = camRigActive;
            g.elapsed = 0.0f;
            g.target[GsResetGlide::kYaw] = inputSnapshot.yaw;
            g.target[GsResetGlide::kPitch] = inputSnapshot.pitch;
            g.target[GsResetGlide::kPosX] = inputSnapshot.cameraPosX;
            g.target[GsResetGlide::kPosY] = inputSnapshot.cameraPosY;
            g.target[GsResetGlide::kPosZ] = inputSnapshot.cameraPosZ;
            g.target[GsResetGlide::kVH] = inputSnapshot.viewParams.virtualDisplayHeight;
            g.target[GsResetGlide::kLogScale] = logf((std::max)(inputSnapshot.viewParams.scaleFactor, 1.0e-3f));
            g.target[GsResetGlide::kLogCamZoom] = 0.0f;   // camera-rig zoom rests at 1
            g.x[GsResetGlide::kYaw] = preMove.yaw;
            g.x[GsResetGlide::kPitch] = preMove.pitch;
            g.x[GsResetGlide::kPosX] = preMove.cameraPosX;
            g.x[GsResetGlide::kPosY] = preMove.cameraPosY;
            g.x[GsResetGlide::kPosZ] = preMove.cameraPosZ;
            g.x[GsResetGlide::kVH] = preMove.viewParams.virtualDisplayHeight > 0.0f
                                         ? preMove.viewParams.virtualDisplayHeight
                                         : g.target[GsResetGlide::kVH];
            g.x[GsResetGlide::kLogScale] = logf((std::max)(preMove.viewParams.scaleFactor, 1.0e-3f));
            g.x[GsResetGlide::kLogCamZoom] = logf((std::max)(camZoomBeforeReset, 1.0e-3f));
            // Shortest way round: the turntable winds yaw up over many turns.
            const float twoPi = 6.28318530718f;
            float dy = fmodf(g.x[GsResetGlide::kYaw] - g.target[GsResetGlide::kYaw], twoPi);
            if (dy > 3.14159265f) dy -= twoPi;
            if (dy < -3.14159265f) dy += twoPi;
            g.x[GsResetGlide::kYaw] = g.target[GsResetGlide::kYaw] + dy;
            for (float& vel : g.v) vel = 0.0f;
            g.lastScale = inputSnapshot.viewParams.scaleFactor;
            g.startWheelSec = g_camRigZoomLastWheelSec.load();
            LOG_INFO("Reset glide: start (%s rig) - d_yaw %.3f d_pitch %.3f rad, omega %.1f rad/s",
                     g.camRig ? "camera" : "display", dy,
                     g.x[GsResetGlide::kPitch] - g.target[GsResetGlide::kPitch], g_resetOmega);
        }
        bool glideWroteView = false;
        if (g_resetGlide.active) {
            GsResetGlide& g = g_resetGlide;
            // Any new input takes over from where the glide is.
            const bool wheel = g.camRig
                ? (g_camRigZoomLastWheelSec.load() > g.startWheelSec)
                : (fabsf(inputSnapshot.viewParams.scaleFactor - g.lastScale) > 1.0e-5f);
            const char* why = nullptr;
            if (inputSnapshot.dragging) why = "mouse drag";
            else if (g_handDragging.load(std::memory_order_relaxed)) why = "pinch";
            else if (wheel) why = "wheel";
            else if (inputSnapshot.keyW || inputSnapshot.keyA || inputSnapshot.keyS ||
                     inputSnapshot.keyD || inputSnapshot.keyE || inputSnapshot.keyQ) why = "move key";
            else if (inputSnapshot.transitioning) why = "focus transition";
            else if (camRigActive != g.camRig) why = "rig change";
            if (why != nullptr) {
                g.active = false;
                LOG_INFO("Reset glide: taken over by %s after %.2f s", why, g.elapsed);
            } else {
                float dt = perfStats.deltaTime;
                if (dt < 0.0f) dt = 0.0f;
                if (dt > 0.1f) dt = 0.1f;
                g.elapsed += dt;
                const float w = g_resetOmega;
                const float ex = expf(-w * dt);
                bool settled = true;
                const float posEps = 1.0e-4f * (std::max)(1.0e-2f, g.target[GsResetGlide::kVH]);
                for (int i = 0; i < GsResetGlide::kN; i++) {
                    // Critically damped spring, exact step: e(t) = (e0 + (v0 + w e0) t) e^-wt.
                    const float e = g.x[i] - g.target[i];
                    const float k = g.v[i] + w * e;
                    g.x[i] = g.target[i] + (e + k * dt) * ex;
                    g.v[i] = (g.v[i] - w * k * dt) * ex;
                    const bool isPos = i == GsResetGlide::kPosX || i == GsResetGlide::kPosY ||
                                       i == GsResetGlide::kPosZ || i == GsResetGlide::kVH;
                    if (fabsf(g.x[i] - g.target[i]) > (isPos ? posEps : 2.0e-4f)) settled = false;
                }
                if (settled || g.elapsed > 3.0f) {
                    for (int i = 0; i < GsResetGlide::kN; i++) g.x[i] = g.target[i];
                    g.active = false;
                    LOG_INFO("Reset glide: landed after %.2f s", g.elapsed);
                }
                inputSnapshot.yaw = g.x[GsResetGlide::kYaw];
                inputSnapshot.pitch = g.x[GsResetGlide::kPitch];
                inputSnapshot.cameraPosX = g.x[GsResetGlide::kPosX];
                inputSnapshot.cameraPosY = g.x[GsResetGlide::kPosY];
                inputSnapshot.cameraPosZ = g.x[GsResetGlide::kPosZ];
                inputSnapshot.viewParams.scaleFactor = expf(g.x[GsResetGlide::kLogScale]);
                if (!g.camRig) {
                    inputSnapshot.viewParams.virtualDisplayHeight = g.x[GsResetGlide::kVH];
                } else {
                    const float z = expf(g.x[GsResetGlide::kLogCamZoom]);
                    g_camRigZoomTarget.store(z);
                    g_camRigZoomCur.store(z);
                    g_camRigZoomRelaxing.store(false);
                }
                g.lastScale = inputSnapshot.viewParams.scaleFactor;
                renderPitch = inputSnapshot.pitch;
                glideWroteView = true;
            }
        }

        // Camera rig: with the button up, the orbit eases back to neutral.
        // Not while a reset glide runs: it is already taking yaw/pitch to 0.
        if (camRigActive && !roaming && !resetRequested && !g_resetGlide.active && !inputSnapshot.dragging &&
            !g_handDragging.load(std::memory_order_relaxed) &&
            (inputSnapshot.yaw != 0.0f || inputSnapshot.pitch != 0.0f)) {
            float dtRelax = perfStats.deltaTime;
            if (dtRelax < 0.0f) dtRelax = 0.0f;
            if (dtRelax > 0.1f) dtRelax = 0.1f;
            const float keep = expf(-dtRelax / kGsCameraRigOrbitTauRestSec);
            inputSnapshot.yaw *= keep;
            inputSnapshot.pitch *= keep;
            if (fabsf(inputSnapshot.yaw) < kGsCameraRigOrbitSnapRad &&
                fabsf(inputSnapshot.pitch) < kGsCameraRigOrbitSnapRad) {
                inputSnapshot.yaw = 0.0f;
                inputSnapshot.pitch = 0.0f;
            }
            renderPitch = inputSnapshot.pitch;
        }

        if (roaming) {
            std::lock_guard<std::mutex> lock(g_sceneMutex);
            if (g_roamActive.load()) RoamStep_locked(inputSnapshot, resetRequested, perfStats.deltaTime);
        }

        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            g_inputState.cameraPosX = inputSnapshot.cameraPosX;
            g_inputState.cameraPosY = inputSnapshot.cameraPosY;
            g_inputState.cameraPosZ = inputSnapshot.cameraPosZ;
            // Pose slerp and auto-orbit mutate yaw/pitch each frame — copy back.
            g_inputState.yaw = inputSnapshot.yaw;
            g_inputState.pitch = inputSnapshot.pitch;
            g_inputState.transitioning = inputSnapshot.transitioning;
            g_inputState.transitionT = inputSnapshot.transitionT;
            g_inputState.animationActive = inputSnapshot.animationActive;
            // Held idle clock (gate above) — persist it, otherwise the shared
            // state keeps the stale timestamp and the countdown never restarts.
            if (orbitSuppressed) g_inputState.lastInputTimeSec = inputSnapshot.lastInputTimeSec;
            if (glideWroteView && !resetRequested) {
                // A glide frame: only the two view fields it drives, so a
                // concurrent UI change to anything else in viewParams survives.
                g_inputState.viewParams.virtualDisplayHeight = inputSnapshot.viewParams.virtualDisplayHeight;
                g_inputState.viewParams.scaleFactor = inputSnapshot.viewParams.scaleFactor;
            }
            if (resetRequested) {
                // The 3D depth is a setting, not part of the view: it survives the reset.
                g_depthMemory.afterReset(inputSnapshot.viewParams, preMove.viewParams);
                g_inputState.viewParams = inputSnapshot.viewParams;
                // Auto-orbit always on; reset only clears the in-flight
                // transition. The shared UpdateCameraMovement may set
                // animateEnabled=false on Space — re-assert true here.
                g_inputState.animateEnabled = true;
                g_inputState.transitioning = false;
            }
        }

        // The walk took the look above; what the render path sees is a camera rig at rest.
        if (roaming) {
            inputSnapshot.yaw = inputSnapshot.pitch = 0.0f;
            renderPitch = 0.0f;
        }

        // Shared event pump. XR_DXR_mcp_tools calls are dispatched to this
        // app's HandleAgentToolCall via xr.mcpToolHandler (installed in
        // RegisterAgentTools; displayxr-common v2.1.0 / #18, #66).
        PollEvents(*xr);

        // #228 Tier 1: drain a spatial-picker result if one arrived this
        // tick. PollEvents wrote the path + result code onto the session
        // manager; we route it through the same QueueSceneLoad path the
        // Win32 GetOpenFileNameA branch uses. The render thread picks the
        // queued path up via g_pendingLoadPath.
        if (xr->filePickerHasResult) {
            xr->filePickerHasResult = false;
            if (xr->filePickerLastResult == XR_FILE_PICKER_RESULT_SUCCESS_DXR &&
                xr->filePickerLastPath[0] != '\0') {
                QueueSceneLoad(hwnd, std::string(xr->filePickerLastPath));
            } else if (xr->filePickerLastResult == XR_FILE_PICKER_RESULT_CANCELLED_DXR) {
                LOG_INFO("[#228] User cancelled spatial picker — no scene load");
            } else {
                // PICKER_FAILED / INVALID_PATH — log and silently drop.
                // Don't auto-fall-back to Win32: the user already cancelled
                // out of the spatial flow, surfacing another dialog would
                // feel like a bug. They can click Load again if needed.
                LOG_WARN("[#228] Spatial picker delivered result=%d (no load)",
                    (int)xr->filePickerLastResult);
            }
        }

        if (xr->sessionRunning) {
            XrFrameState frameState;
            if (BeginFrame(*xr, frameState)) {
                if (frameState.shouldRender && g_handTracking.enabled()) {
                    ApplyHandGestures(*xr, frameState.predictedDisplayTime);
                }
                // Sized to runtime's max possible view count (sim_display Quad mode = 4).
                // Active mode's view count drives how many slots are actually filled and submitted.
                XrCompositionLayerProjectionView projectionViews[8] = {};
                bool rendered = false;
                bool loadBtnSubmitted = false;
                // #100 v2: set inside the LocateViews block below when a scene AABB
                // projects to a content-bounds ROI; declared out here so the "Submit
                // frame" xrEndFrame calls (outside that block) can still see it.
                const void* frameEndNext = nullptr;

                // runtime#1486 — inputs to the xrEndFrame view-count clamp, filled
                // inside the locate block and read by the "Submit frame" block below
                // (which is outside that scope). 0 = "this frame never got there".
                //   locatedViewCount  — what xrLocateViews actually returned.
                //   filledViewCount   — how many projectionViews[] slots were written.
                //   atlasSliceCount   — how many tiles the swapchain can hold for the
                //                       active mode (array layers on a layered
                //                       swapchain, cols x rows on this app's tiled one).
                uint32_t locatedViewCount = 0;
                uint32_t filledViewCount = 0;
                uint32_t atlasSliceCount = 0;
                // ADR-041 (runtime#1612): a copy of what xrLocateViews wrote, kept
                // at this scope so the "Submit frame" block can alias the views the
                // active mode does not render (DxrAliasInactiveViews keeps each
                // aliased view's OWN located pose/fov).
                XrView locatedViews[8] = {};

                // The Library's page and the viewer chrome: one HUD layer over
                // everything (submitted last), at the window's client size and DPI
                // scale (HUD pixels = client pixels: the window thread's chrome_hit).
                // Laid out BEFORE the projection: the Library's 3D grid is drawn there,
                // in place of the splats (gsbrowser::render_grid_3d below). The chrome
                // is 2D at the screen plane (window-space, disparity 0) and draws the
                // toast, except in see-through, where it draws nothing and the legacy
                // toast layer below carries the message.
                {
                    // Settings > Accessibility > Animation effects off: the setting chip
                    // shows and hides without fading (read about once a second).
                    static int s_rmFrames = 0;
                    if (s_rmFrames++ % 60 == 0) {
                        BOOL anim = TRUE;
                        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0))
                            gsbrowser::chrome_reduced_motion(anim == FALSE);
                    }
                }
                XrCompositionLayerWindowSpaceDXR browserLayer = {};
                bool chromeToast = gsbrowser::available() && !gsbrowser::showing() && !g_transparentBg.load();
                bool browserOn = false;
                {
                    const gsbrowser::ViewerState viewer =
                        BuildViewerState(xr, inputSnapshot, orbitEnabledByUser, camRigActive, chromeToast);
                    std::vector<gsbrowser::ViewerPress> presses;
                    const UINT dpi = GetDpiForWindow(hwnd);
                    browserOn = gsbrowser::render(&browserLayer, windowW, windowH,
                                                  dpi > 0 ? (float)dpi / 96.0f : 1.0f, &viewer, &presses);
                    // What was drawn: showing() is only set inside render(), so read
                    // right after it, it names this frame's content (page or chrome).
                    const bool chromeDrawn = browserOn && !gsbrowser::showing();
                    if (!chromeDrawn) chromeToast = false;  // the chrome did not draw it: the toast layer does
                    for (const gsbrowser::ViewerPress& press : presses) HandleViewerPress(hwnd, press);
                }

                // Aspect-preserving HUD layer footprint (fixes demo-gs#8).
                // The HUD swapchain has a fixed pixel aspect (hudWidth × hudHeight,
                // sized once at session create). When the workspace tile is
                // resized to a different aspect, the runtime stretches the
                // swapchain per-axis to fit the layer rect — which distorts
                // glyphs and button shapes. Fix: pick layer-rect fractions
                // (layerFracW × layerFracH, in HWND fractions) that match the
                // swapchain aspect so both axes stretch by the same factor
                // (uniform scaling, no distortion). Same pattern as the runtime
                // test apps (test_apps/cube_handle_d3d11_win/main.cpp ~L800).
                // Prefer layerFracH = 1.0 (full window height, keeps the info
                // panel anchored to the window bottom); on extremely tall tiles
                // where that would push layerFracW past 1.0, clamp width and
                // shrink height instead.
                const float hudAR = (hudHeight > 0)
                    ? (float)hudWidth / (float)hudHeight : 1.0f;
                const float windowAR = (windowW > 0 && windowH > 0)
                    ? (float)windowW / (float)windowH : 1.0f;
                float layerFracH = 1.0f;
                float layerFracW = hudAR / windowAR;
                if (layerFracW > 1.0f) {
                    layerFracW = 1.0f;
                    layerFracH = windowAR / hudAR;
                }

                if (frameState.shouldRender) {
                    if (LocateViews(*xr, frameState.predictedDisplayTime,
                        inputSnapshot.cameraPosX, -inputSnapshot.cameraPosY, inputSnapshot.cameraPosZ,
                        inputSnapshot.yaw, renderPitch,
                        inputSnapshot.viewParams)) {

                        XrViewLocateInfo locateInfo = {XR_TYPE_VIEW_LOCATE_INFO};
                        locateInfo.viewConfigurationType = xr->viewConfigType;
                        locateInfo.displayTime = frameState.predictedDisplayTime;
                        locateInfo.space = xr->localSpace;

                        XrViewState viewState = {XR_TYPE_VIEW_STATE};

                        // Clean +Y-up world camera pose (no Y-mirror — the GsRenderer owns
                        // the Vulkan Y-down flip at the raster stage; see preprocess.comp).
                        // On the CAMERA rig the rig pose is the capture camera's REST pose
                        // and never the orbit: a drag turns the scene (see WindowProc), so
                        // feeding yaw/pitch here as well would double-apply the rotation.
                        const bool camRig = camRigActive;
                        // Does the ACTIVE mode render one view or a pair? Known before the
                        // locate (it is a property of the mode, not of the result), and the
                        // camera rig's pose depends on it: a pair straddles the head centre,
                        // a single view IS the photograph. Same expression the post-locate
                        // monoMode uses.
                        const bool camMonoMode =
                            (xr->renderingModeCount > 0 &&
                             xr->currentModeIndex < xr->renderingModeCount)
                                ? !xr->renderingModeDisplay3D[xr->currentModeIndex]
                                : false;
                        if (g_appWindow != nullptr) {
                            const uint32_t shape = g_camRigAspectPending.exchange(0);
                            if (shape != 0) {
                                PostMessage(g_appWindow, kPhotoAspectMsg, (WPARAM)(shape >> 16),
                                            (LPARAM)(shape & 0xFFFFu));
                            }
                        }
                        // Camera-rig zoom for this frame: eased toward the wheel's target,
                        // relaxing to 1x once the wheel has been idle (see the constants).
                        float camZoom = 1.0f;
                        {
                            static double s_zoomLastSec = GsSteadyNowSec();
                            const double nowSec = GsSteadyNowSec();
                            float dt = (float)(nowSec - s_zoomLastSec);
                            s_zoomLastSec = nowSec;
                            if (dt < 0.0f) dt = 0.0f;
                            if (dt > 0.1f) dt = 0.1f;
                            if (camRig) {
                                float tgt = g_camRigZoomTarget.load();
                                if (tgt != 1.0f &&
                                    nowSec - g_camRigZoomLastWheelSec.load() > kGsCameraRigZoomIdleSec) {
                                    g_camRigZoomTarget.store(1.0f);
                                    g_camRigZoomRelaxing.store(true);
                                    tgt = 1.0f;
                                }
                                float cur = g_camRigZoomCur.load();
                                if (cur < kGsCameraRigZoomMin) cur = kGsCameraRigZoomMin;
                                const float gap = logf(tgt / cur);
                                if (fabsf(gap) < 1.0e-4f) {
                                    cur = tgt;
                                    g_camRigZoomRelaxing.store(false);
                                } else if (g_camRigZoomRelaxing.load()) {
                                    const float ko = 1.0f - expf(-dt / kGsCameraRigZoomTauRestSec);
                                    float step = fabsf(gap) * ko;
                                    if (step < kGsCameraRigZoomRelaxMinRate * dt) step = kGsCameraRigZoomRelaxMinRate * dt;
                                    if (step > fabsf(gap)) step = fabsf(gap);
                                    cur *= expf((gap > 0.0f ? 1.0f : -1.0f) * step);
                                } else {
                                    cur *= expf(gap * (1.0f - expf(-dt / kGsCameraRigZoomTauDragSec)));
                                }
                                g_camRigZoomCur.store(cur);
                                camZoom = cur;
                            }
                        }
                        XrPosef cameraPose;
                        // The opening rig's pose for the Library's picture (gs_thumbnail.h):
                        // no chrome shift, and on the camera rig the pair's head centre with
                        // no rest anchor and no zoom (its viewer is centred).
                        XrPosef thumbPose;
                        if (camRig) {
                            // The HEAD CENTRE, half a baseline right of the block's `rest`
                            // (which is the LEFT capture camera) — so at rest the two
                            // rendered views land on the two capture cameras; in a mono mode
                            // it stays on `rest`. See GsCameraRig::RigPose.
                            float rigPos[3], rigRot[4];
                            // Roaming, the head centre IS the stored pose: no photograph to match.
                            g_camRig.RigPose(roaming, rigPos, rigRot);
                            thumbPose.orientation = {rigRot[0], rigRot[1], rigRot[2], rigRot[3]};
                            thumbPose.position = {rigPos[0], rigPos[1], rigPos[2]};
                            g_camRig.RigPose(camMonoMode || roaming, rigPos, rigRot);
                            cameraPose.orientation = {rigRot[0], rigRot[1], rigRot[2], rigRot[3]};
                            // Zoom: the rig shrinks about the focus, so the camera moves
                            // toward it and stops at pivot / zoom.
                            if (camZoom != 1.0f) {
                                const XrQuaternionf restQ = {g_camRig.restRotation[0], g_camRig.restRotation[1],
                                                             g_camRig.restRotation[2], g_camRig.restRotation[3]};
                                float fx, fy, fz;
                                quat_rotate_vec3(restQ, g_camRig.focusLocal[0], g_camRig.focusLocal[1],
                                                 g_camRig.focusLocal[2], &fx, &fy, &fz);
                                const float pv[3] = {g_camRig.restPosition[0] + fx, g_camRig.restPosition[1] + fy,
                                                     g_camRig.restPosition[2] + fz};
                                for (int i = 0; i < 3; i++) rigPos[i] = pv[i] + (rigPos[i] - pv[i]) / camZoom;
                            }
                            // Move the declared camera by MINUS the rest eye offset, in the
                            // camera's own frame, so the rest eye lands back on the capture
                            // camera. See g_camRigRestEyeXY.
                            if (g_camRigRestOffValid) {
                                float pose[2], tanUnused[2];
                                // The stored pose gain is its 1x value; the zoom divides the
                                // eye gain, so it divides this cancellation too.
                                GsRestCancellation(g_camRigRestOffC[0], g_camRigRestOffC[1], true,
                                                   g_camRigRestPoseGain / camZoom, 0.0f, 0.0f, pose, tanUnused);
                                float ox, oy, oz;
                                quat_rotate_vec3(cameraPose.orientation, pose[0], pose[1], 0.0f,
                                                 &ox, &oy, &oz);
                                rigPos[0] += ox; rigPos[1] += oy; rigPos[2] += oz;
                            }
                            cameraPose.position = {rigPos[0], rigPos[1], rigPos[2]};
                        } else {
                            quat_from_yaw_pitch(inputSnapshot.yaw, inputSnapshot.pitch,
                                                &cameraPose.orientation);
                            cameraPose.position = {inputSnapshot.cameraPosX,
                                                   inputSnapshot.cameraPosY,
                                                   inputSnapshot.cameraPosZ};
                            thumbPose = cameraPose;
                            // Centre the scene in the rect the chrome leaves
                            // (common/splat_safe_area.h): the content moves by (dx, dy) on
                            // the display plane, so the rig moves by minus that along its
                            // own right / up axes. z is untouched, and the orbit still
                            // turns about the scene centre, which stays on the safe centre.
                            // Display rig only: the camera rig's rest view IS the
                            // photograph (its frustum comes from the capture intrinsics).
                            if (windowW > 0 && windowH > 0 && inputSnapshot.viewParams.scaleFactor > 0.0f) {
                                const gsdemo::SafeArea& sa = g_safeGlide.Update(ViewSafeArea(), perfStats.deltaTime);
                                float dx = 0.0f, dy = 0.0f;
                                gsdemo::SafeOffset(sa,
                                                   inputSnapshot.viewParams.virtualDisplayHeight /
                                                       inputSnapshot.viewParams.scaleFactor,
                                                   (float)windowW / (float)windowH, dx, dy);
                                if (dx != 0.0f || dy != 0.0f) {
                                    float ox, oy, oz;
                                    quat_rotate_vec3(cameraPose.orientation, -dx, -dy, 0.0f, &ox, &oy, &oz);
                                    cameraPose.position.x += ox;
                                    cameraPose.position.y += oy;
                                    cameraPose.position.z += oz;
                                }
                            }
                        }
                        const float rigVH = inputSnapshot.viewParams.virtualDisplayHeight /
                                            inputSnapshot.viewParams.scaleFactor;
                        // Canvas aspect the runtime will derive the horizontal FOV from.
                        const float canvasAspect =
                            (windowH > 0) ? ((float)windowW / (float)windowH) : 1.0f;

                        // XR_DXR_view_rig (#396 W7): chain the display rig so the runtime
                        // owns the window resolve + off-axis Kooima and returns render-ready
                        // XrView{pose, fov}. The raw channel carries display-space eyes for
                        // the HUD readout.
                        const bool useRig =
                            XrViewRigExtAvailable() && xr->displayWidthM > 0 && xr->displayHeightM > 0;
                        XrDisplayRigDXR displayRig = {XR_TYPE_DISPLAY_RIG_DXR};
                        XrCameraRigDXR  camRigDesc = {XR_TYPE_CAMERA_RIG_DXR};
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
                            // the baseline by the eye spread the runtime actually reports
                            // (g_camRigMeasuredIpdM) because the runtime scales the TRACKED
                            // spread; metersToVirtual is 1 because a lifted scene is already
                            // metric.
                            camRigDesc.pose = cameraPose;
                            camRigDesc.ipdFactor = g_camRig.IpdScale(g_camRigMeasuredIpdM) *
                                                   inputSnapshot.viewParams.ipdFactor / camZoom;
                            camRigDesc.parallaxFactor = inputSnapshot.viewParams.parallaxFactor *
                                                        (roaming ? g_roamEyeScale : 1.0f) / camZoom;
                            camRigDesc.convergenceDiopters = g_camRig.ConvergenceDiopters() * camZoom;
                            camRigDesc.verticalFov = g_camRig.VerticalFovRad(canvasAspect);
                            camRigDesc.metersToVirtual = 1.0f;
                            locateInfo.next = &camRigDesc;
                            viewState.next = &viewRigRaw;
                        } else if (useRig) {
                            displayRig.pose = cameraPose;
                            displayRig.virtualDisplayHeight = rigVH;
                            displayRig.ipdFactor = inputSnapshot.viewParams.ipdFactor *
                                                   g_displayFileIpd.load(std::memory_order_relaxed);
                            displayRig.parallaxFactor = inputSnapshot.viewParams.parallaxFactor *
                                                        g_displayFileParallax.load(std::memory_order_relaxed);
                            displayRig.perspectiveFactor = inputSnapshot.viewParams.perspectiveFactor;
                            locateInfo.next = &displayRig;
                            viewState.next = &viewRigRaw;
                        }
                        // A move between viewpoints (gs_viewpoints.h): the descriptor
                        // glides from the one submitted last, through the shared
                        // interpolator.
                        // The clip planes of the SUBMITTED descriptor while a move is in
                        // flight (gs_viewpoints.h, "Clip planes in flight").
                        XrPosef vpClipPose = cameraPose;
                        float vpClipVH = rigVH;
                        float vpCamNear = kGsCameraRigNearM;
                        bool vpInFlight = false;
                        float vpBackdrop = g_cameraRigActive.load(std::memory_order_relaxed) ? 0.0f : 1.0f;
                        if (useRig) {
                            const dxr_rig live = camRig ? GsDxrRigFromCamera(camRigDesc)
                                                        : GsDxrRigFromDisplay(displayRig);
                            dxr_rig out;
                            bool changed = false;
                            {
                                std::lock_guard<std::mutex> lock(g_sceneMutex);
                                changed = g_views.Filter(live, &out);
                                vpInFlight = g_views.trans.Active();
                                dxr_pose vp_pose;
                                float vh = 0.0f;
                                if (g_views.DisplayClip(&vp_pose, &vh)) {
                                    vpClipPose = {{vp_pose.orientation.x, vp_pose.orientation.y,
                                                   vp_pose.orientation.z, vp_pose.orientation.w},
                                                  {vp_pose.position.x, vp_pose.position.y, vp_pose.position.z}};
                                    vpClipVH = vh;
                                }
                                vpCamNear = g_views.CameraNear(kGsCameraRigNearM);
                                vpBackdrop = g_views.BackdropWeight(!camRig);
                            }
                            if (changed) {
                                if (out.type == DXR_RIG_CAMERA) GsDxrRigToCamera(out, camRigDesc);
                                else GsDxrRigToDisplay(out, displayRig);
                            }
                        }

                        // XR_DXR_depth_budget (#100): chain the runtime's advisory rear
                        // depth budget onto the SAME viewState.next chain, appended after
                        // view_rig via dxr::ChainRearDepthBudget so both structs survive.
                        // Only chained when the app enabled the extension (older/absent
                        // runtimes never see it, and the app-side fallback below covers
                        // them). depthBudget.type stays XR_TYPE_VIEW_STATE's zero-init
                        // sentinel (0) unless a runtime that recognizes the struct fills
                        // it in, which is how "filled" is told from "not".
                        const bool hasDepthBudgetExt = XrDepthBudgetExtAvailable();
                        // #100 v3: the silhouette content-mask ROI (XrContentMaskDXR) is a
                        // v3-only addition to XR_DXR_depth_budget — gate on the RUNTIME's
                        // reported extensionVersion, never on this app's vendored header,
                        // so a v3-built binary never chains a struct a v2 runtime can't
                        // parse (brief §6.1/6.2).
                        const bool hasContentMaskV3 =
                            hasDepthBudgetExt && XrDepthBudgetExtVersion() >= 3;
                        XrRearDepthBudgetDXR depthBudget{};
                        if (hasDepthBudgetExt) {
                            dxr::ChainRearDepthBudget(viewState, depthBudget);
                        }

                        // Over-allocate to the runtime's max possible view_count (sim_display
                        // reports 4 for Quad mode; LeiaSR reports 2). Hardcoding 2 here used
                        // to fail with XR_ERROR_SIZE_INSUFFICIENT under sim_display.
                        uint32_t viewCount = 8;
                        XrView rawViews[8];
                        for (uint32_t i = 0; i < 8; i++) rawViews[i] = {XR_TYPE_VIEW};
                        cursor.chain(locateInfo, viewState);
                        xrLocateViews(xr->session, &locateInfo, &viewState, 8, &viewCount, rawViews);
                        locatedViewCount = viewCount;  // runtime#1486 clamp input
                        for (uint32_t i = 0; i < viewCount && i < 8; i++) locatedViews[i] = rawViews[i];

                        // Ghost hands for this frame: the joints a second time, in the
                        // RIG frame (the same descriptor these views used, located after
                        // them so the runtime maps through this locate's canvas). That is
                        // the world viewMat/projMat render, on the display AND the camera
                        // rig, so the hands sit where the real hands are. Never through
                        // the scene's yaw/pitch: the hands live in the rig, the splats
                        // turn under them.
                        if (g_handOverlay.ready()) {
                            const void* rigDesc = !useRig ? nullptr
                                : camRig ? static_cast<const void*>(&camRigDesc)
                                         : static_cast<const void*>(&displayRig);
                            const bool rigScoped = g_handTracking.locateRig(
                                xr->localSpace, frameState.predictedDisplayTime, rigDesc,
                                XrViewRigSpecVersion());
                            gshands::HandRenderHand hands[2];
                            for (int h = 0; h < 2; h++) {
                                const gshands::HandJointSet& js = g_handTracking.rigHand(h);
                                hands[h].active = rigScoped && js.active;
                                memcpy(hands[h].color, h == 0 ? kHandColorLeft : kHandColorRight,
                                       sizeof(hands[h].color));
                                for (int j = 0; j < XR_HAND_JOINT_COUNT_EXT; j++) {
                                    const XrHandJointLocationEXT& jl = js.joints[j];
                                    gshands::HandRenderJoint& rj = hands[h].joints[j];
                                    rj.valid = hands[h].active &&
                                               (jl.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
                                    if (!rj.valid) continue;
                                    rj.pos[0] = jl.pose.position.x;
                                    rj.pos[1] = jl.pose.position.y;
                                    rj.pos[2] = jl.pose.position.z;
                                    rj.radius = jl.radius > 0.002f ? jl.radius : 0.008f;
                                    rj.orientValid = (jl.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0;
                                    if (rj.orientValid) {
                                        rj.orient[0] = jl.pose.orientation.x;
                                        rj.orient[1] = jl.pose.orientation.y;
                                        rj.orient[2] = jl.pose.orientation.z;
                                        rj.orient[3] = jl.pose.orientation.w;
                                    }
                                }
                            }
                            g_handOverlay.update(hands, perfStats.deltaTime);
                        }

                        const XrRearDepthBudgetDXR* depthBudgetPtr =
                            (hasDepthBudgetExt && depthBudget.type == XR_TYPE_REAR_DEPTH_BUDGET_DXR)
                                ? &depthBudget : nullptr;

                        // #100: computed once per frame — feeds both the per-eye render
                        // clip below and the double-click pick's visibility window, so
                        // the two can never disagree (see IsStandaloneSession's own doc).
                        const bool standaloneSession = IsStandaloneSession(xr);

                        // HUD eye readout. Under the rig, rawViews[] carries render-ready
                        // WORLD eyes, so the display-space eyes come from the raw channel
                        // (XrViewDisplayRawDXR); without the rig, LocateViews() already
                        // stored them from its own (rig-free) locate.
                        if (useRig && viewRigRaw.eyeCountOutput > 0) {
                            for (uint32_t v = 0; v < viewRigRaw.eyeCountOutput && v < 8; v++) {
                                xr->eyePositions[v][0] = viewRigRaw.rawEyes[v].x;
                                xr->eyePositions[v][1] = viewRigRaw.rawEyes[v].y;
                                xr->eyePositions[v][2] = viewRigRaw.rawEyes[v].z;
                            }
                            // The raw channel is the only place the UNSCALED eye spread
                            // appears, and it is what the camera rig's absolute ipdFactor
                            // is a multiplier on. Measured once per locate (it tracks a
                            // real face), used on the next — one frame of lag on a number
                            // that barely moves, versus a nominal that is simply wrong
                            // (the sim display reports 60 mm, not 63).
                            if (viewRigRaw.eyeCountOutput >= 2) {
                                const float dx = viewRigRaw.rawEyes[1].x - viewRigRaw.rawEyes[0].x;
                                const float dy = viewRigRaw.rawEyes[1].y - viewRigRaw.rawEyes[0].y;
                                const float dz = viewRigRaw.rawEyes[1].z - viewRigRaw.rawEyes[0].z;
                                const float sep = sqrtf(dx * dx + dy * dy + dz * dz);
                                if (sep > 1.0e-4f) g_camRigMeasuredIpdM = sep;
                            }
                        }

                        // The same raw channel carries the canvas the runtime
                        // RESOLVED for this locate — the shell's 3D window tile
                        // under a workspace, this window's client rect
                        // standalone. That, not our own (hidden, creation-size)
                        // window, is the viewport the auto-fit must frame
                        // against; RefitForViewport picks it up next tick.
                        // The Library's picture of a just-opened user scene: the rig of its
                        // first frame, the opening one (gs_thumbnail.h).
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
                            tr.canvasWidthM = viewRigRaw.canvasSizeMeters.width;
                            tr.canvasHeightM = viewRigRaw.canvasSizeMeters.height;
                            if (!(tr.canvasWidthM > 0.0f && tr.canvasHeightM > 0.0f)) {
                                tr.canvasWidthM = xr->displayWidthM;
                                tr.canvasHeightM = xr->displayHeightM;
                            }
                            tr.nominalZ = ViewNominalZ() > 0.0f ? ViewNominalZ() : 0.5f;
                            tr.cameraNearM = kGsCameraRigNearM;
                            tr.cameraFarM = kGsCameraRigFarM;
                            g_thumb.offerRig(tr);
                        }
                        if (useRig) {
                            if (viewRigRaw.canvasSizeMeters.height > 0.0f)
                                g_handCanvasHeightM = viewRigRaw.canvasSizeMeters.height;
                            g_autoFitCanvas.PublishFromRaw(
                                viewRigRaw.canvasSizeMeters.width,
                                viewRigRaw.canvasSizeMeters.height,
                                viewRigRaw.canvasRectPx.extent.width,
                                viewRigRaw.canvasRectPx.extent.height);
                        }

                        bool monoMode = (xr->renderingModeCount > 0 && !xr->renderingModeDisplay3D[xr->currentModeIndex]);

                        // View count for the active rendering mode (1=mono, 2=stereo, 4=quad).
                        // Sized off the runtime's per-mode advertisement so the eye-loop and
                        // per-view buffers (stereoViews / viewMat / projectionViews)
                        // all line up with what xrEndFrame expects.
                        uint32_t activeViewCount = (xr->renderingModeCount > 0)
                            ? xr->renderingModeViewCounts[xr->currentModeIndex] : 2u;
                        if (activeViewCount == 0) activeViewCount = 1u;
                        if (activeViewCount > 8) activeViewCount = 8u;
                        const int eyeCount = monoMode ? 1 : (int)activeViewCount;

                        // Depth-aware cursor: the views just located are what the
                        // NEXT frame's footprint rays are fired through, so describe
                        // this frame's rig, near cull (ez - rigVH, as
                        // dxr::ResolveClipPlanes resolves it) and model transform.
                        cursor.afterLocate(rawViews, (uint32_t)eyeCount);
                        {
                            gsdemo::CursorSceneState& cs = cursorAdopt.state();
                            cs.valid = !g_gsRenderer.sceneHidden();
                            float fx, fy, fz;
                            quat_rotate_vec3(cameraPose.orientation, 0.0f, 0.0f, -1.0f, &fx, &fy, &fz);
                            cs.forward[0] = fx; cs.forward[1] = fy; cs.forward[2] = fz;
                            cs.displayRig = !camRig;
                            cs.displayCenter[0] = cameraPose.position.x;
                            cs.displayCenter[1] = cameraPose.position.y;
                            cs.displayCenter[2] = cameraPose.position.z;
                            cs.vH = rigVH;
                            cs.nearDepth = kGsCameraRigNearM;
                            cs.hasModel = false;
                            if (camRig && (inputSnapshot.yaw != 0.0f || inputSnapshot.pitch != 0.0f)) {
                                float sceneM[16];
                                g_camRig.SceneOrbitMatrix(inputSnapshot.yaw, inputSnapshot.pitch, sceneM);
                                cs.hasModel = gsdemo::InvertAffine(sceneM, cs.cloudFromLocate);
                            }
                        }
                        if (cursorAdopt.endFrame(cursor)) LOG_INFO("%s", cursorAdopt.summary());

                        // Per-view extent driven entirely by the current rendering
                        // mode's view_scale and the live window size. Atlas dims
                        // (cols × renderW, rows × renderH) are what gets written to
                        // the swapchain and snapshotted by the 'I' key. Swapchain
                        // creation sized it for a window that fills the display;
                        // ClampTileToAtlas covers a larger one.
                        // Falls back to the global recommendedViewScale (and 1.0 for
                        // mono) if the runtime didn't advertise per-mode info.
                        float scaleX, scaleY;
                        uint32_t cols, rows;
                        if (xr->renderingModeCount > 0) {
                            uint32_t mode = xr->currentModeIndex;
                            scaleX = xr->renderingModeScaleX[mode];
                            scaleY = xr->renderingModeScaleY[mode];
                            cols   = xr->renderingModeTileColumns[mode] ? xr->renderingModeTileColumns[mode] : 1u;
                            rows   = xr->renderingModeTileRows[mode]    ? xr->renderingModeTileRows[mode]    : 1u;
                        } else if (monoMode) {
                            scaleX = 1.0f; scaleY = 1.0f; cols = 1u; rows = 1u;
                        } else {
                            scaleX = xr->recommendedViewScaleX;
                            scaleY = xr->recommendedViewScaleY;
                            cols = 2u; rows = 1u;  // legacy SBS default
                        }
                        uint32_t renderW = (uint32_t)((double)windowW * scaleX);
                        uint32_t renderH = (uint32_t)((double)windowH * scaleY);
                        if (renderW == 0) renderW = 1;
                        if (renderH == 0) renderH = 1;
                        gsdemo::ClampTileToAtlas(renderW, renderH, cols, rows, xr->swapchain.width, xr->swapchain.height);

                        // runtime#1486 clamp inputs. This app's swapchain is TILED
                        // (CreateSwapchain defaults arraySize=1, every projection view
                        // uses imageArrayIndex 0 and its own imageRect), so its slice
                        // capacity is cols x rows, not the array size. Handle both so
                        // the clamp stays correct if the swapchain ever goes layered.
                        atlasSliceCount = (xr->swapchain.arraySize > 1)
                            ? xr->swapchain.arraySize : (cols * rows);
                        filledViewCount = (uint32_t)eyeCount;

                        // --- Consume the runtime's render-ready XrView{pose, fov} (#396 W7) ---
                        // The runtime owns the off-axis Kooima (window resolve included); the
                        // app keeps only the clip policy (fov is clip-independent). near/far/
                        // clipFar are now resolved by dxr::ResolveClipPlanes (#100) from the
                        // runtime's advisory rear depth budget (or, absent it, the same
                        // near=ez-vH / far=(transparent?ez:ez+1000vH) rule this used to
                        // hand-roll here). The view matrix is the plain clean-frame
                        // mat4_view_from_xr_pose — GsRenderer owns the Vulkan Y-down flip at
                        // the raster stage. stereoViews[] is just a per-view container so the
                        // render loops below stay unchanged.
                        Display3DView stereoViews[8];
                        // Per-eye hard far-cull distance for preprocess.comp (0 = no cull).
                        // Kept OUTSIDE Display3DView (a displayxr-common struct this repo
                        // doesn't own) rather than growing it.
                        float stereoClipFar[8] = {0};
                        // #100 v2: per-eye column-major viewProj (proj * view), fed to
                        // dxr::ProjectAabbToCanvasBounds below. This app already builds
                        // GL-convention column-major matrices with NDC y up
                        // (view_rig_math.h's mat4_from_xr_fov / mat4_view_from_xr_pose —
                        // m[11]=-1, w=-z_view — the exact convention the helper expects),
                        // so no transpose/flip is needed here.
                        float stereoViewProj[8][16];
                        bool useAppProjection = useRig;
                        if (useRig) {
                            // Mono: collapse the active views to their centroid (pose + fov).
                            uint32_t srcCount = activeViewCount;
                            if (srcCount > viewCount) srcCount = viewCount;
                            if (srcCount < 1) srcCount = 1;
                            XrView srcViews[8];
                            if (monoMode) {
                                XrView cv = rawViews[0];
                                XrVector3f c = {0, 0, 0};
                                XrFovf f = {0, 0, 0, 0};
                                for (uint32_t v = 0; v < srcCount; v++) {
                                    c.x += rawViews[v].pose.position.x;
                                    c.y += rawViews[v].pose.position.y;
                                    c.z += rawViews[v].pose.position.z;
                                    f.angleLeft  += rawViews[v].fov.angleLeft;
                                    f.angleRight += rawViews[v].fov.angleRight;
                                    f.angleUp    += rawViews[v].fov.angleUp;
                                    f.angleDown  += rawViews[v].fov.angleDown;
                                }
                                float inv = 1.0f / (float)srcCount;
                                cv.pose.position = {c.x * inv, c.y * inv, c.z * inv};
                                cv.fov = {f.angleLeft * inv, f.angleRight * inv,
                                          f.angleUp * inv, f.angleDown * inv};
                                srcViews[0] = cv;
                            } else {
                                for (int e = 0; e < eyeCount; e++)
                                    srcViews[e] = rawViews[e < (int)viewCount ? e : 0];
                            }

                            // Tangent-space window shift the camera rig owes the returned
                            // fov, plus the rest anchor that turns "wherever this panel's
                            // nominal viewer sits" into "the capture camera".
                            float camShiftU = 0.0f, camShiftV = 0.0f;
                            if (camRig) {
                                g_camRig.PrincipalShiftTan(camShiftU, camShiftV);
                                // The rest anchor, relative to the CANVAS. XrCameraRigDXR measures the eye
                                // from the canvas centre ("the canvas-centre eye (0, 0, N) maps here"), so
                                // what has to be cancelled is the rest eye's offset from the centre of the
                                // window as it sits on the panel NOW: not its display-space position, and
                                // not a value sampled once at launch (#162: with the window in a corner of
                                // a large panel the two differ by tens of centimetres, and the rest view
                                // slid sideways off the photo; a later move or F11 left it stale).
                                //
                                // The rest eye is the untracked centroid (kept across tracked frames), or
                                // the display's nominal viewer until one was seen. The two gains (how far
                                // the rig moves the eye, and how far it shears the frustum, per metre of
                                // that offset) are properties of the rig, not of the window, so they are
                                // measured on untracked frames and reused when the head is tracked.
                                // Roaming there is no photograph to land on.
                                if (!roaming) {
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
                                    const float restEyeX = g_camRigRestEyeKnown ? g_camRigRestEyeXY[0] : xr->nominalViewerX;
                                    const float restEyeY = g_camRigRestEyeKnown ? g_camRigRestEyeXY[1] : xr->nominalViewerY;
                                    const XrRect2Di& cr = viewRigRaw.canvasRectPx;
                                    // Canvas centre in display space (metres, origin at the panel centre,
                                    // +x right, +y up) and the rest eye's offset from it: one shared
                                    // definition for all three platforms, 3dgs_common/gs_rest_anchor.h.
                                    float offX = 0.0f, offY = 0.0f, canvasCx = 0.0f, canvasCy = 0.0f;
                                    if (GsRestOffsetFromCanvas(restEyeX, restEyeY, cr.offset.x, cr.offset.y,
                                                               cr.extent.width, cr.extent.height,
                                                               xr->displayPixelWidth, xr->displayPixelHeight,
                                                               xr->displayWidthM, xr->displayHeightM,
                                                               &offX, &offY, &canvasCx, &canvasCy)) {
                                        // Not during a viewpoint move: the locate answers the interpolated
                                        // descriptor then, not this rig.
                                        if (untracked && eyeCount > 0 && !vpInFlight) {
                                            // Mean frustum centre and mean eye displacement over the views (the
                                            // per-eye stereo terms cancel in the mean), the latter in the
                                            // camera's own frame.
                                            float tu = 0.0f, tv = 0.0f, px = 0.0f, py = 0.0f, pz = 0.0f;
                                            for (int e = 0; e < eyeCount; e++) {
                                                const XrFovf& f = srcViews[e].fov;
                                                tu += 0.5f * (tanf(f.angleRight) + tanf(f.angleLeft));
                                                tv += 0.5f * (tanf(f.angleUp) + tanf(f.angleDown));
                                                px += srcViews[e].pose.position.x - cameraPose.position.x;
                                                py += srcViews[e].pose.position.y - cameraPose.position.y;
                                                pz += srcViews[e].pose.position.z - cameraPose.position.z;
                                            }
                                            const float inv = 1.0f / (float)eyeCount;
                                            tu *= inv; tv *= inv; px *= inv; py *= inv; pz *= inv;
                                            const XrQuaternionf conj = {-cameraPose.orientation.x, -cameraPose.orientation.y,
                                                                        -cameraPose.orientation.z, cameraPose.orientation.w};
                                            float lx, ly, lz;
                                            quat_rotate_vec3(conj, px, py, pz, &lx, &ly, &lz);
                                            (void)lz;
                                            float poseGain = 0.0f, tanGain = 0.0f;
                                            if (GsRestGainsFromLocate(offX, offY, lx, ly, tu, tv,
                                                                      &poseGain, &tanGain)) {
                                                // The eye displacement follows the eye gain, which the zoom
                                                // divides: keep it as its 1x value. The frustum shear is that
                                                // displacement over the convergence distance, which shrinks by
                                                // the same factor, so it does not change with zoom.
                                                poseGain *= camZoom;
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
                                        g_camRigRestOffC[0] = offX;
                                        g_camRigRestOffC[1] = offY;
                                        g_camRigRestOffValid = true;
                                        // Until a gain was measured: the rig shears by the offset over the
                                        // convergence distance (what an off-axis window at that distance does).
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
                                static bool s_camFovLogged = false;
                                if (!s_camFovLogged && eyeCount > 0) {
                                    s_camFovLogged = true;
                                    const XrFovf& f = srcViews[0].fov;
                                    LOG_INFO("Camera rig fov: declared vFOV=%.3fdeg "
                                             "(half-tan %.5f, photo half-tan h=%.5f v=%.5f) "
                                             "-> returned L=%.3f R=%.3f U=%.3f D=%.3f deg "
                                             "(half-tan h=%.5f v=%.5f) canvasAspect=%.4f",
                                             g_camRig.VerticalFovRad(canvasAspect) * 57.2957795f,
                                             tanf(0.5f * g_camRig.VerticalFovRad(canvasAspect)),
                                             g_camRig.TanHalfPhotoW(), g_camRig.TanHalfPhotoH(),
                                             f.angleLeft * 57.2957795f, f.angleRight * 57.2957795f,
                                             f.angleUp * 57.2957795f, f.angleDown * 57.2957795f,
                                             0.5f * (tanf(f.angleRight) - tanf(f.angleLeft)),
                                             0.5f * (tanf(f.angleUp) - tanf(f.angleDown)),
                                             canvasAspect);
                                }
                            }
                            // The drag's scene orbit, folded into the view matrix below.
                            float camSceneOrbit[16];
                            const bool camOrbiting =
                                camRig && (inputSnapshot.yaw != 0.0f || inputSnapshot.pitch != 0.0f);
                            if (camOrbiting)
                                g_camRig.SceneOrbitMatrix(inputSnapshot.yaw, inputSnapshot.pitch,
                                                          camSceneOrbit);

                            for (int eye = 0; eye < eyeCount; eye++) {
                                const XrView& sv = srcViews[eye];
                                float ez = RigLocalEyeZ(vpClipPose, sv.pose.position);
                                XrFovf fov = sv.fov;
                                dxr::ClipPlanes clip;
                                if (camRig) {
                                    // The ONE intrinsic XrCameraRigDXR cannot carry: an
                                    // off-centre principal point (it has verticalFov and
                                    // nothing else about the image plane). The window shift
                                    // is the ASSET's own calibration — the deconvergence a
                                    // stereo lift bakes in — so it is applied on top of the
                                    // render-ready fov rather than re-derived; it is exactly
                                    // zero for the centred principal point assets have today.
                                    // Raising a principalPoint field upstream is the real fix.
                                    if (camShiftU != 0.0f) {
                                        fov.angleLeft  = atanf(tanf(fov.angleLeft)  + camShiftU);
                                        fov.angleRight = atanf(tanf(fov.angleRight) + camShiftU);
                                    }
                                    if (camShiftV != 0.0f) {
                                        fov.angleUp   = atanf(tanf(fov.angleUp)   + camShiftV);
                                        fov.angleDown = atanf(tanf(fov.angleDown) + camShiftV);
                                    }
                                    // Scene-absolute planes, not vHeight-relative: on this rig
                                    // there is no virtual display to anchor them to, so the
                                    // rear depth budget (which is quoted in vH about the ZDP)
                                    // has nothing to act on and is deliberately not consulted.
                                    // FAR is deliberately far past any content (a deconverged
                                    // lift puts the sky at the depth worker's cap); a splat
                                    // rasteriser sorts rather than depth-tests, so the huge
                                    // near:far ratio costs no precision. Transparent mode still
                                    // clips at the ZDP, which here is the pivot.
                                    clip.near_z = vpCamNear;
                                    clip.far_z  = g_transparentBg.load() ? g_camRig.pivotM / camZoom
                                                                         : kGsCameraRigFarM;
                                    if (clip.far_z < clip.near_z + 1.0e-4f)
                                        clip.far_z = clip.near_z + 1.0e-4f;
                                    // This arm's shader cull takes 0 for "no cull" (macOS
                                    // passes far_z itself, which at 5000 m is the same thing).
                                    clip.clipFar = g_transparentBg.load() ? clip.far_z : 0.0f;
                                } else {
                                    // #100: the ONE place that turns the rear depth budget (or
                                    // its absence) into near/far/clipFar — see clip_policy.h.
                                    // budget == nullptr reproduces the pre-#100 rule bit-for-bit.
                                    clip = dxr::ResolveClipPlanes(
                                        ez, vpClipVH, depthBudgetPtr, g_transparentBg.load(),
                                        standaloneSession);
                                }
                                mat4_view_from_xr_pose(stereoViews[eye].view_matrix, sv.pose);
                                if (camOrbiting) {
                                    // view * scene: the drag's rotation is a MODEL transform
                                    // folded into the view matrix (this renderer has no
                                    // separate model stage). It is rigid, so the gaussian
                                    // covariances rotate with it correctly.
                                    float combined[16];
                                    vrm_mat4_multiply(combined, stereoViews[eye].view_matrix,
                                                      camSceneOrbit);
                                    memcpy(stereoViews[eye].view_matrix, combined, sizeof(combined));
                                }
                                mat4_from_xr_fov(stereoViews[eye].projection_matrix, fov, clip.near_z, clip.far_z);
                                stereoViews[eye].fov = fov;
                                stereoViews[eye].eye_world = sv.pose.position;
                                stereoViews[eye].orientation = sv.pose.orientation;
                                // ZDP depth (pick/transparent). On the camera rig the plane
                                // that stays put is the pivot, not a virtual display.
                                stereoViews[eye].eye_display = {0.0f, 0.0f,
                                    camRig ? g_camRig.pivotM / camZoom : ez};
                                stereoViews[eye].near_z = clip.near_z;
                                stereoViews[eye].far_z = clip.far_z;
                                stereoClipFar[eye] = clip.clipFar;
                                vrm_mat4_multiply(stereoViewProj[eye],
                                    stereoViews[eye].projection_matrix, stereoViews[eye].view_matrix);
                            }
                        }

                        // #100 v2: project the cached, outlier-trimmed scene AABB through
                        // every rendered eye's viewProj into a canvas-normalised union rect,
                        // and chain it as XrContentBoundsDXR onto this frame's XrFrameEndInfo
                        // via EndFrame's / EndFrameWithWindowSpaceLayers' `frameEndNext`
                        // parameter (displayxr-common v2.11.1+). No scene loaded ->
                        // frameEndNext stays null -> the runtime falls back to its v1
                        // whole-canvas ROI, per spec.
                        static XrContentBoundsDXR s_contentBoundsChain{};
                        XrRect2Df contentBoundsRect{};
                        bool haveContentBounds = false;
                        // #100 v3: set true below (after the click-through silhouette for
                        // this frame is available) when XrContentMaskDXR was actually
                        // chained — read by the HUD "rear:" line further down.
                        bool haveContentMask = false;
                        if (hasDepthBudgetExt && useRig && eyeCount > 0) {
                            float aabbMin[3], aabbMax[3];
                            bool aabbValid;
                            {
                                std::lock_guard<std::mutex> aabbLock(g_contentAabbMutex);
                                aabbValid = g_contentAabbValid;
                                if (aabbValid) {
                                    for (int i = 0; i < 3; i++) {
                                        aabbMin[i] = g_contentAabbMin[i];
                                        aabbMax[i] = g_contentAabbMax[i];
                                    }
                                }
                            }
                            if (aabbValid) {
                                const float* viewProjPtrs[8];
                                for (int e = 0; e < eyeCount; e++) viewProjPtrs[e] = stereoViewProj[e];
                                dxr::ProjectAabbToCanvasBounds(aabbMin, aabbMax, viewProjPtrs,
                                    (uint32_t)eyeCount, &contentBoundsRect);
                                haveContentBounds = true;
                                // Throwaway XrFrameEndInfo used only to thread the chain
                                // pointer through dxr::ChainContentBounds — there is no other
                                // XrFrameEndInfo::next chain in this app to preserve.
                                XrFrameEndInfo chainProxy{};
                                chainProxy.next = nullptr;
                                dxr::ChainContentBounds(chainProxy, s_contentBoundsChain, contentBoundsRect);
                                frameEndNext = chainProxy.next;
                            }
                        }

                        // Double-click focus: center-eye ray through mouse, pick splat,
                        // smoothly re-pose the virtual display to face back along the ray.
                        // Not on the camera rig: the viewpoint there is the photograph's
                        // and is not the user's to move. The flag is cleared every frame
                        // by the render loop's input drain, so it simply lapses.
                        if (inputSnapshot.teleportRequested && useRig && !camRig) {
                            float ndcX = 2.0f * inputSnapshot.teleportMouseX / (float)windowW - 1.0f;
                            float ndcY = -(2.0f * inputSnapshot.teleportMouseY / (float)windowH - 1.0f);

                            // Center-eye pick view reconstructed from the render-ready rig
                            // views: average the active eye poses + fovs into a symmetric
                            // center frustum in the clean +Y-up world frame the splats live
                            // in (no Y flip — the pick ray must match the world, not the
                            // Vulkan raster). A well-conditioned near/far (the ray is a full
                            // line) — pickFar stays wide-open (ez + 1000vH) regardless of the
                            // depth budget: it only conditions the UNPROJECTION frustum, the
                            // ray it produces is a full line, so clipping it here would just
                            // make off-axis rays wrong. NDC Y was already adjusted above for
                            // Win32's top-left mouse origin.
                            XrVector3f cpos = {0, 0, 0};
                            XrFovf cfov = {0, 0, 0, 0};
                            for (int e = 0; e < eyeCount; e++) {
                                cpos.x += stereoViews[e].eye_world.x;
                                cpos.y += stereoViews[e].eye_world.y;
                                cpos.z += stereoViews[e].eye_world.z;
                                cfov.angleLeft  += stereoViews[e].fov.angleLeft;
                                cfov.angleRight += stereoViews[e].fov.angleRight;
                                cfov.angleUp    += stereoViews[e].fov.angleUp;
                                cfov.angleDown  += stereoViews[e].fov.angleDown;
                            }
                            float invE = 1.0f / (float)eyeCount;
                            XrPosef cpose;
                            cpose.position = {cpos.x * invE, cpos.y * invE, cpos.z * invE};
                            cpose.orientation = cameraPose.orientation;
                            cfov = {cfov.angleLeft * invE, cfov.angleRight * invE,
                                    cfov.angleUp * invE, cfov.angleDown * invE};
                            float ez = RigLocalEyeZ(cameraPose, cpose.position);
                            // #100: pickNear/pickClipFar mirror the SAME dxr::ResolveClipPlanes
                            // call the renderer uses, so a splat clipped from view can never be
                            // recentered onto. pickFar (the unprojection frustum) is deliberately
                            // NOT this call's far_z — see the comment above.
                            const dxr::ClipPlanes pickClip = dxr::ResolveClipPlanes(
                                ez, rigVH, depthBudgetPtr, g_transparentBg.load(), standaloneSession);
                            float pickNear = pickClip.near_z;
                            float pickFar = ez + 1000.0f * rigVH;
                            float pickView[16], pickProj[16];
                            mat4_view_from_xr_pose(pickView, cpose);
                            mat4_from_xr_fov(pickProj, cfov, pickNear, pickFar);

                            XrVector3f rayOriginV, rayDirV;
                            display3d_unproject_ndc_to_ray(ndcX, ndcY,
                                pickView, pickProj, &rayOriginV, &rayDirV);

                            float rayOrigin[3] = {rayOriginV.x, rayOriginV.y, rayOriginV.z};
                            float rayDir[3]    = {rayDirV.x,    rayDirV.y,    rayDirV.z};
                            float hitPos[3];
                            // Only recenter on splats that are actually visible: reject any
                            // in front of the near plane (pickNear), and — in the same
                            // foreground-clip window the renderer applies — behind the resolved
                            // far plane. A full miss returns false -> no recenter, the existing
                            // behavior.
                            float pickClipFar = pickClip.clipFar;
                            std::lock_guard<std::mutex> sceneLock(g_sceneMutex);
                            if (g_gsRenderer.pickGaussian(rayOrigin, rayDir, hitPos, 100.0f,
                                                          pickView,
                                                          pickNear, pickClipFar)) {
                                // Both endpoints stored in the clean +Y-up WORLD frame (the
                                // same frame as inputSnapshot.cameraPosX/Y/Z and the splats)
                                // so the slerp interpolates consistently. cameraPose is that
                                // world orientation — no pitch-sign rebuild needed since the
                                // raster-stage flip removed the render-frame negation.
                                XrPosef fromWorld;
                                fromWorld.orientation = cameraPose.orientation;
                                fromWorld.position = {inputSnapshot.cameraPosX, inputSnapshot.cameraPosY, inputSnapshot.cameraPosZ};
                                XrPosef target;
                                target.position = {hitPos[0], hitPos[1], hitPos[2]};
                                target.orientation = cameraPose.orientation;  // preserve current orientation — translate-only
                                std::lock_guard<std::mutex> inputLock(g_inputMutex);
                                g_inputState.transitionFrom = fromWorld;
                                g_inputState.transitionTo = target;
                                g_inputState.transitionT = 0.0f;
                                g_inputState.transitioning = true;
                                LOG_INFO("Focus on splat (%.3f, %.3f, %.3f)",
                                    hitPos[0], hitPos[1], hitPos[2]);
                            }
                        }

                        rendered = true;
                        // eyeCount already computed above from active mode's view count

                        // Mono center eye
                        XMMATRIX monoViewMatrix, monoProjMatrix;
                        XrPosef monoPose = rawViews[0].pose;
                        if (monoMode) {
                            if (useRig) {
                                // Centroid view already built into stereoViews[0]; submit
                                // its world eye with the camera orientation.
                                monoPose.position = stereoViews[0].eye_world;
                                monoPose.orientation = cameraPose.orientation;
                            } else {
                                monoPose.position.x = (rawViews[0].pose.position.x + rawViews[1].pose.position.x) * 0.5f;
                                monoPose.position.y = (rawViews[0].pose.position.y + rawViews[1].pose.position.y) * 0.5f;
                                monoPose.position.z = (rawViews[0].pose.position.z + rawViews[1].pose.position.z) * 0.5f;
                            }

                            if (!useAppProjection) {
                                monoProjMatrix = xr->projMatrices[0];
                                XMVECTOR centerLocalPos = XMVectorSet(
                                    monoPose.position.x, monoPose.position.y, monoPose.position.z, 0.0f);
                                XMVECTOR localOri = XMVectorSet(
                                    rawViews[0].pose.orientation.x, rawViews[0].pose.orientation.y,
                                    rawViews[0].pose.orientation.z, rawViews[0].pose.orientation.w);
                                float monoM2vView = 1.0f;
                                if (inputSnapshot.viewParams.virtualDisplayHeight > 0.0f && xr->displayHeightM > 0.0f)
                                    monoM2vView = inputSnapshot.viewParams.virtualDisplayHeight / xr->displayHeightM;
                                float eyeScale = inputSnapshot.viewParams.perspectiveFactor * monoM2vView / inputSnapshot.viewParams.scaleFactor;
                                XMVECTOR playerOri = XMQuaternionRotationRollPitchYaw(
                                    renderPitch, inputSnapshot.yaw, 0);
                                XMVECTOR playerPos = XMVectorSet(
                                    inputSnapshot.cameraPosX, -inputSnapshot.cameraPosY,
                                    inputSnapshot.cameraPosZ, 0.0f);
                                XMVECTOR worldPos = XMVector3Rotate(centerLocalPos * eyeScale, playerOri) + playerPos;
                                XMVECTOR worldOri = XMQuaternionMultiply(localOri, playerOri);
                                XMMATRIX rot = XMMatrixTranspose(XMMatrixRotationQuaternion(worldOri));
                                XMFLOAT3 wp;
                                XMStoreFloat3(&wp, worldPos);
                                monoViewMatrix = XMMatrixTranslation(-wp.x, -wp.y, -wp.z) * rot;
                            }
                        }

                        // Soft foreground clip: fade splat opacity over the last
                        // clipFadeFrac of the eye->ZDP distance instead of a hard
                        // discard at the plane, so splat centers crossing the ZDP
                        // roll off rather than pop. 0 reverts to the legacy hard cut.
                        const float clipFadeFrac = 0.15f;

                        // Build per-eye view/projection matrices (column-major float[16]).
                        // Sized to the runtime's max view count so Quad mode (4 views) fits.
                        float viewMat[8][16], projMat[8][16];
                        float clipNear[8] = {0}; // per-eye view-space near cull (0 = off)
                        float clipFar[8] = {0};  // per-eye view-space far cull (0 = off)
                        // Camera rig WITHOUT XR_DXR_view_rig: the fov the app built itself
                        // (see the fallback branch below) and must therefore also submit,
                        // instead of the runtime's rig-free one.
                        XrFovf camSubmitFov[8] = {};
                        bool camSubmitFovValid = false;
                        for (int eye = 0; eye < eyeCount; eye++) {
                            if (useAppProjection) {
                                int srcEye = monoMode ? 0 : eye;
                                memcpy(viewMat[eye], stereoViews[srcEye].view_matrix, sizeof(float) * 16);
                                memcpy(projMat[eye], stereoViews[srcEye].projection_matrix, sizeof(float) * 16);
                                // near_z is the resolved per-eye view-space near plane
                                // (ez - near_offset), in the same units as the shader's
                                // p_view.z — it drives the explicit geometric near cull (the
                                // projection-matrix planes do NOT clip splats). clipFar (#100)
                                // is dxr::ResolveClipPlanes' hard far-cull distance, already 0
                                // whenever the budget/fallback says "unrestricted" (opaque, or
                                // transparent-under-a-workspace), so no separate foreground-
                                // clip gate is needed here any more.
                                clipNear[eye] = stereoViews[srcEye].near_z;
                                clipFar[eye] = stereoClipFar[srcEye];
                            } else if (camRig) {
                                // No XR_DXR_view_rig on this runtime: the rig cannot be
                                // declared, so there is no head-tracked off-axis frustum.
                                // Keep at least the photo's own symmetric frustum (plus its
                                // principal-point shift) so the rest view is still the right
                                // picture, and say so once.
                                static bool s_camNoRigWarned = false;
                                if (!s_camNoRigWarned) {
                                    s_camNoRigWarned = true;
                                    LOG_WARN("Camera rig: runtime does not advertise %s — "
                                             "rendering the photo frustum without head parallax",
                                             XR_DXR_VIEW_RIG_EXTENSION_NAME);
                                }
                                float du = 0.0f, dv = 0.0f;
                                g_camRig.PrincipalShiftTan(du, dv);
                                const float tv = 0.5f * (float)g_camRig.height / g_camRig.fy;
                                const float th = 0.5f * (float)g_camRig.width  / g_camRig.fx;
                                const float aspect = (renderH > 0)
                                    ? ((float)renderW / (float)renderH) : 1.0f;
                                // COVER, not letterbox — the same rule VerticalFovRad applies.
                                const float tvUse = (th > 0.0f && aspect > 1.0e-4f &&
                                                     th / aspect < tv) ? (th / aspect) : tv;
                                const float thUse = tvUse * aspect;
                                XrFovf fov;
                                fov.angleLeft  = atanf(-thUse + du);
                                fov.angleRight = atanf( thUse + du);
                                fov.angleUp    = atanf( tvUse + dv);
                                fov.angleDown  = atanf(-tvUse + dv);
                                const int srcEye = (eye < (int)viewCount) ? eye : 0;
                                mat4_view_from_xr_pose(viewMat[eye], rawViews[srcEye].pose);
                                mat4_from_xr_fov(projMat[eye], fov,
                                                 kGsCameraRigNearM, kGsCameraRigFarM);
                                camSubmitFov[eye] = fov;
                                camSubmitFovValid = true;
                            } else {
                                // Fallback: use DirectXMath mono matrices, store as column-major
                                XMMATRIX v = monoMode ? monoViewMatrix :
                                    XMMatrixLookAtRH(XMLoadFloat3((XMFLOAT3*)&rawViews[eye].pose.position),
                                        XMLoadFloat3((XMFLOAT3*)&rawViews[eye].pose.position) + XMVectorSet(0,0,-1,0),
                                        XMVectorSet(0,1,0,0));
                                XMMATRIX p = monoMode ? monoProjMatrix : xr->projMatrices[0];
                                // XMMatrix is row-major; transpose to get column-major for shader
                                XMMATRIX vT = XMMatrixTranspose(v);
                                XMMATRIX pT = XMMatrixTranspose(p);
                                XMStoreFloat4x4((XMFLOAT4X4*)viewMat[eye], vT);
                                XMStoreFloat4x4((XMFLOAT4X4*)projMat[eye], pT);
                            }
                        }

                        uint32_t imageIndex;
                        if (AcquireSwapchainImage(*xr, imageIndex)) {
                            VkFormat colorFormat = (VkFormat)xr->swapchain.format;

                            bool hasGsScene;
                            {
                                std::lock_guard<std::mutex> lock(g_sceneMutex);
                                hasGsScene = g_gsRenderer.hasScene();
                            }

                            // #112 / XR_DXR_depth_budget v4: arm the preprocess stage's
                            // pre-cull silhouette scatter whenever a content MASK could be
                            // chained this frame. The mask must be the silhouette as it
                            // would render at UNRESTRICTED budget; the rendered alpha is
                            // not that, because clipFar[] below culls splats per-splat in
                            // preprocess, so an alpha-derived mask is a function of the
                            // budget the runtime published last frame -> the rear clip
                            // oscillates (runtime#1470). Armed by the SESSION condition,
                            // never by "is the clip currently engaged" — a source that
                            // changed shape when the clip engaged would jitter on its own.
                            g_gsRenderer.setSilhouetteCoverage(
                                hasContentMaskV3 && g_transparentBg.load() && g_borderless.load());
                            // Render quality (R): a plain field the next renderEye reads.
                            g_gsRenderer.setRenderQuality((GsRenderQuality)g_renderQuality.load());

                            // The Library's 3D grid, when it is on, fills the atlas instead
                            // of the splats (browser_hud.h). The scene's ROI is not the
                            // grid's: no content bounds / mask that frame.
                            const bool gridDrawn = browserOn &&
                                gsbrowser::render_grid_3d((*swapchainVkImages)[imageIndex], colorFormat,
                                                          xr->swapchain.width, xr->swapchain.height,
                                                          renderW, renderH, cols, (uint32_t)eyeCount);
                            if (gridDrawn) {
                                frameEndNext = nullptr;
                                haveContentBounds = false;
                            } else if (hasGsScene) {
                                // INV-4.10: every view into ONE command buffer,
                                // ONE submit, never waited — GsAdrenoRenderer's
                                // per-frame ring when the graphics renderer was
                                // chosen (tile-based GPU, e.g. Windows-on-ARM); a
                                // no-op bracket on the compute renderer.
                                // endFrame() precedes the swapchain release.
                                // The backdrop wall behind an object scene (gs_backdrop.h): the display rig only; a
                                // photo-lifted scene the camera rig frames fills the frame itself. Off in see-through
                                // mode (renderEye's transparentBg).
                                g_gsRenderer.setBackdrop(vpBackdrop > 0.0f);
                                g_gsRenderer.setBackdropStrength(vpBackdrop);  // a viewpoint move crossfades it
                                // A scene that has just landed assembles from its dots (gs_reveal.h): the orbit
                                // pivot on the display rig, the convergence point on the camera rig. The Library
                                // covers the scene: the reveal waits for it to go.
                                {
                                    GsRevealView rv[8] = {};
                                    for (int eye = 0; eye < eyeCount && eye < 8; eye++) rv[eye] = {viewMat[eye], projMat[eye]};
                                    const float convD = camRigDesc.convergenceDiopters > 0.0f ? 1.0f / camRigDesc.convergenceDiopters
                                                                                               : g_camRig.pivotM;
                                    const GsRevealFocus focus = camRig ? GsRevealFocus::Ahead(convD)
                                                                       : GsRevealFocus::At(thumbPose.position.x, thumbPose.position.y,
                                                                                           thumbPose.position.z);
                                    g_loads.UpdateReveal(g_gsRenderer, rv, eyeCount < 8 ? eyeCount : 8, focus,
                                                         !gsbrowser::showing(), gsbrowser::reduced_motion());
                                }
                                g_gsRenderer.beginFrame();
                                for (int eye = 0; eye < eyeCount; eye++) {
                                    // Row-major eye placement in the atlas; for 2×1 SBS
                                    // this is (0, renderW) at row 0; for mono (cols=1)
                                    // it collapses to (0, 0).
                                    uint32_t col = (uint32_t)eye % cols;
                                    uint32_t row = (uint32_t)eye / cols;
                                    uint32_t vpX = col * renderW;
                                    uint32_t vpY = row * renderH;
                                    g_gsRenderer.renderEye(
                                        (*swapchainVkImages)[imageIndex], colorFormat,
                                        xr->swapchain.width, xr->swapchain.height,
                                        vpX, vpY, renderW, renderH,
                                        viewMat[eye], projMat[eye],
                                        g_transparentBg.load(), clipNear[eye], clipFar[eye], clipFadeFrac);
                                }
                                g_gsRenderer.endFrame();

                                // The renderers print their scale to stdout, which a
                                // GUI exe does not keep: mirror a change into the log.
                                {
                                    static float s_loggedScale = -1.0f;
                                    static int s_loggedQuality = -1;
                                    float sc = g_gsRenderer.lastRenderScale();
                                    int qv = (int)g_gsRenderer.renderQuality();
                                    if (qv != s_loggedQuality || std::fabs(sc - s_loggedScale) >= 0.05f) {
                                        LOG_INFO("Render scale: %.2f (quality %s, view %ux%u)", sc,
                                                 gsRenderQualityLabel(g_gsRenderer.renderQuality()),
                                                 renderW, renderH);
                                        s_loggedScale = sc;
                                        s_loggedQuality = qv;
                                    }
                                }

                                // Ghost hands over every view's tile: one graphics pass
                                // on the same queue, after the splats (both renderers
                                // leave the image in COLOR_ATTACHMENT_OPTIMAL).
                                if (g_handsDraw.load(std::memory_order_relaxed) && g_handOverlay.visible()) {
                                    gshands::HandOverlayView hv[8];
                                    int hvCount = 0;
                                    for (int eye = 0; eye < eyeCount && eye < 8; eye++) {
                                        gshands::HandOverlayView& v = hv[hvCount++];
                                        v.x = ((uint32_t)eye % cols) * renderW;
                                        v.y = ((uint32_t)eye / cols) * renderH;
                                        v.w = renderW;
                                        v.h = renderH;
                                        memcpy(v.view, viewMat[eye], sizeof(v.view));
                                        memcpy(v.proj, projMat[eye], sizeof(v.proj));
                                    }
                                    g_handOverlay.draw(imageIndex, hv, hvCount);
                                }
                            } else {
                                RenderPlaceholder(vkDevice, graphicsQueue, renderCmdPool,
                                    (*swapchainVkImages)[imageIndex], colorFormat,
                                    xr->swapchain.width, xr->swapchain.height);
                            }

                            // 'I' key: snapshot the multi-view atlas the runtime
                            // composes for this session via xrCaptureAtlasDXR
                            // (XR_DXR_atlas_capture, W6 of #396). The runtime owns
                            // the readback — no app-side staging texture. Works for
                            // any multi-view layout the runtime advertises; skipped
                            // for mono (1×1). Filename auto-increments. The prefix
                            // has no ".png"; the runtime appends "_atlas.png".
                            if (g_captureAtlasRequested.exchange(false)) {
                                if (!hasGsScene) {
                                    LOG_WARN("Capture skipped: no scene loaded");
                                } else if (cols <= 1 && rows <= 1) {
                                    LOG_WARN("Capture skipped: mono (1×1) layout");
                                } else if (xr->pfnCaptureAtlasEXT &&
                                           xr->session != XR_NULL_HANDLE) {
                                    std::string sceneName;
                                    {
                                        std::lock_guard<std::mutex> lock(g_sceneMutex);
                                        sceneName = g_loadedFileName;
                                    }
                                    // Strip extension from scene filename
                                    // (e.g. "butterfly.spz" → "butterfly").
                                    auto dot = sceneName.find_last_of('.');
                                    std::string stem = (dot == std::string::npos)
                                        ? sceneName : sceneName.substr(0, dot);
                                    if (stem.empty()) stem = "scene";
                                    std::string prefix = dxr_capture::MakeCaptureAtlasPrefix(
                                        stem, cols, rows);
                                    XrAtlasCaptureInfoDXR info = {XR_TYPE_ATLAS_CAPTURE_INFO_DXR};
                                    info.next = nullptr;
                                    info.stage = XR_ATLAS_CAPTURE_STAGE_PROJECTION_ONLY_DXR;
                                    strncpy_s(info.pathPrefix, prefix.c_str(), _TRUNCATE);
                                    XrResult cr = xr->pfnCaptureAtlasEXT(xr->session, &info, nullptr);
                                    if (XR_SUCCEEDED(cr)) {
                                        LOG_INFO("Atlas capture requested -> %s_atlas.png",
                                                 prefix.c_str());
                                        dxr_capture::PostFlashRequest(hwnd);
                                    } else {
                                        LOG_WARN("xrCaptureAtlasDXR failed: 0x%x", (unsigned)cr);
                                    }
                                } else {
                                    LOG_WARN("Capture skipped: XR_DXR_atlas_capture not available");
                                }
                            }

                            for (int eye = 0; eye < eyeCount; eye++) {
                                uint32_t col = (uint32_t)eye % cols;
                                uint32_t row = (uint32_t)eye / cols;
                                projectionViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                                projectionViews[eye].subImage.swapchain = xr->swapchain.swapchain;
                                projectionViews[eye].subImage.imageRect.offset = {
                                    (int32_t)(col * renderW), (int32_t)(row * renderH)};
                                projectionViews[eye].subImage.imageRect.extent = {
                                    (int32_t)renderW, (int32_t)renderH};
                                projectionViews[eye].subImage.imageArrayIndex = 0;
                                if (useRig) {
                                    // Submit the consumed per-view world eye with the camera
                                    // orientation (mirrors the macOS W7 leg).
                                    projectionViews[eye].pose.position =
                                        stereoViews[monoMode ? 0 : eye].eye_world;
                                    projectionViews[eye].pose.orientation = cameraPose.orientation;
                                } else {
                                    projectionViews[eye].pose = monoMode ? monoPose : rawViews[eye].pose;
                                }
                                // A rig-less camera-rig frame rendered the PHOTO's frustum,
                                // so that is the frustum the layer must declare too —
                                // submitting the runtime's rig-free fov would reproject
                                // pixels that were never drawn for it.
                                projectionViews[eye].fov = useAppProjection ?
                                    stereoViews[monoMode ? 0 : eye].fov :
                                    (camSubmitFovValid ? camSubmitFov[eye] :
                                        (monoMode ? rawViews[0].fov : rawViews[eye].fov));
                            }

                            // #833 punch-through: while Ctrl+T transparent AND
                            // borderless, shape the window from view 0's alpha
                            // (fence-pipelined, ~2-frame lag — no waits). Chrome
                            // is hidden in transparent mode (product call), so
                            // no chrome rects are kept.
                            if (g_transparentBg.load() && g_borderless.load()) {
                                static bool s_punchInit = false;
                                if (!s_punchInit) {
                                    s_punchInit = g_punch.init(vkDevice, physDevice, queueFamilyIndex);
                                }
                                if (s_punchInit) {
                                    // The toast is the ONE piece of chrome that must
                                    // survive shaping. Everything else is hidden in
                                    // transparent mode, so a --src download on an
                                    // empty window would otherwise be carved away
                                    // entirely — a blank silhouette reporting nothing.
                                    RECT chrome[1];
                                    uint32_t chromeCount = 0;
                                    if (g_toast.Active() && windowW > 0 && windowH > 0) {
                                        const dxr::ToastLayerRect tr = dxr::ComputeToastLayerRect(
                                            windowW, windowH,
                                            (float)TOAST_TEX_W / (float)TOAST_TEX_H,
                                            TOAST_SIZE_FRACTION, TOAST_Y_FRACTION);
                                        chrome[0].left   = (LONG)(tr.x * (float)windowW);
                                        chrome[0].top    = (LONG)(tr.y * (float)windowH);
                                        chrome[0].right  = (LONG)((tr.x + tr.width) * (float)windowW);
                                        chrome[0].bottom = (LONG)((tr.y + tr.height) * (float)windowH);
                                        chromeCount = 1;
                                    }
                                    // Union the LAST view's tile too — a view-0-only
                                    // region clips the other views' parallax edges
                                    // once content moves off ZDP (butterfly bug).
                                    const uint32_t lastV = (uint32_t)(eyeCount - 1);
                                    g_punch.update(graphicsQueue, (*swapchainVkImages)[imageIndex],
                                                   renderW, renderH, hwnd, windowW, windowH,
                                                   chromeCount ? chrome : nullptr, chromeCount,
                                                   (lastV % cols) * renderW, (lastV / cols) * renderH,
                                                   eyeCount > 1);

                                }
                                // #100 v3 / #112 v4: chain a XR_DXR_depth_budget content-
                                // mask ROI (brief §6). Only when the RUNTIME has advertised
                                // v3 (hasContentMaskV3); a v2 runtime keeps the v2
                                // content-bounds rect as its ROI.
                                //
                                // The mask does NOT come from g_punch. g_punch's coverage is
                                // the post-clip rendered alpha — correct for SetWindowRgn
                                // (the window must not stay clickable where nothing is
                                // drawn) and wrong for the budget, because clipFar culls
                                // splats in the preprocess stage, so that silhouette is a
                                // smooth monotone function of the budget the runtime
                                // published last frame. Measuring it closed the loop that
                                // made the rear clip oscillate every ~0.6-1.1 s (#112,
                                // runtime#1470); spec v4 asks for the silhouette AS IT WOULD
                                // RENDER AT UNRESTRICTED BUDGET instead. That is what
                                // readSilhouetteCoverage() returns — scattered by
                                // preprocess.comp BEFORE its far cull, unioned over this
                                // frame's views, and cleared by the read itself.
                                //
                                // Unavailable (not armed, no scene, no view drawn yet) ->
                                // chain nothing and let the runtime fall back to the v2
                                // bounds, which are clip-independent by construction: a
                                // coarser ROI, never an oscillating one.
                                if (hasContentMaskV3 && !gridDrawn) {
                                    // Static: read once per frame into a buffer that
                                    // outlives this scope (see s_contentMaskCells below).
                                    static std::vector<uint8_t> s_silhouetteCov;
                                    const uint32_t covW = g_gsRenderer.silhouetteCoverageWidth();
                                    const uint32_t covH = g_gsRenderer.silhouetteCoverageHeight();
                                    const bool covOk =
                                        g_gsRenderer.readSilhouetteCoverage(s_silhouetteCov) &&
                                        covW > 0 && covH > 0 &&
                                        s_silhouetteCov.size() >= (size_t)covW * (size_t)covH;
                                    const uint8_t* cov = covOk ? s_silhouetteCov.data() : nullptr;
                                    if (cov != nullptr && windowW > 0 && windowH > 0) {
                                        // 1:1 with the coverage raster, capped at the
                                        // extension's recommended ceiling (content_mask.h).
                                        // Unlike g_punch's 4-px-per-texel alpha raster this
                                        // one is ALREADY coarse (~1 texel per 16 render px,
                                        // <=128 per side), and the runtime's own
                                        // disparity-band dilation erases anything finer, so
                                        // there is nothing left to downsample away.
                                        uint32_t maskW = covW;
                                        uint32_t maskH = covH;
                                        if (maskW < 1) maskW = 1;
                                        if (maskH < 1) maskH = 1;
                                        if (maskW > dxr::kContentMaskRecommendedCells)
                                            maskW = dxr::kContentMaskRecommendedCells;
                                        if (maskH > dxr::kContentMaskRecommendedCells)
                                            maskH = dxr::kContentMaskRecommendedCells;

                                        // Static: ChainContentMask stores a pointer into this
                                        // buffer that must stay valid through xrEndFrame further
                                        // down this same frame; a function-local static (like
                                        // s_contentBoundsChain above) avoids a dangling temporary
                                        // without adding file-scope state.
                                        static std::vector<uint8_t> s_contentMaskCells;
                                        static XrContentMaskDXR s_contentMaskChain{};
                                        // srcRectPx = nullptr: the coverage raster spans one
                                        // whole view tile, which the runtime maps to the whole
                                        // window client rect (no 3D zones in this app) —
                                        // matching ContentMaskFromCoverage's default, and the
                                        // same assumption g_punch's raster was used under.
                                        if (dxr::ContentMaskFromCoverage(cov, covW, covH, covW,
                                                windowW, windowH, /*srcRectPx=*/nullptr,
                                                maskW, maskH, s_contentMaskCells) &&
                                            dxr::ContentMaskCoverageCells(s_contentMaskCells) > 0) {
                                            // Chain the mask FIRST, then let it point at
                                            // whatever frameEndNext already carries (the v2
                                            // content-bounds struct, when present) — bounds
                                            // stays chained regardless (brief §6.4 "keep bounds
                                            // always"); the runtime's own ROI precedence (mask,
                                            // then bounds) doesn't depend on chain order.
                                            XrFrameEndInfo maskChainProxy{};
                                            maskChainProxy.next = frameEndNext;
                                            if (dxr::ChainContentMask(maskChainProxy, s_contentMaskChain,
                                                    s_contentMaskCells, maskW, maskH)) {
                                                frameEndNext = maskChainProxy.next;
                                                haveContentMask = true;
                                            }
                                        }
                                    }
                                }
                            } else if (g_punch.shaped()) {
                                g_punch.disable(hwnd);
                            }
                            ReleaseSwapchainImage(*xr);
                        } else {
                            rendered = false;
                        }

                        // The info panel (Tab): the old HUD readout, now drawn by the
                        // viewer chrome (BuildViewerState hands it g_infoLines). Rebuilt at
                        // 4 Hz while it shows; the chrome reads it from the next frame on.
                        // None in see-through (no chrome).
                        static uint64_t s_infoBucket = ~0ull;
                        const uint64_t infoBucket = GetTickCount64() / 250;
                        if (rendered && inputSnapshot.hudVisible && !g_transparentBg.load() &&
                            infoBucket != s_infoBucket) {
                            s_infoBucket = infoBucket;
                            {
                                std::wstring sessionText(xr->systemName, xr->systemName + strlen(xr->systemName));
                                sessionText += L"\nSession: ";
                                sessionText += FormatSessionState((int)xr->sessionState);
                                std::wstring modeText = xr->hasWin32WindowBindingExt ?
                                    L"XR_DXR_win32_window_binding: ACTIVE (Vulkan + 3DGS)" :
                                    L"XR_DXR_win32_window_binding: NOT AVAILABLE";

                                // Scene info
                                std::wstring sceneText = L"\n--- 3DGS Scene ---";
                                {
                                    std::lock_guard<std::mutex> lock(g_sceneMutex);
                                    if (g_gsRenderer.hasScene()) {
                                        std::wstring fname(g_loadedFileName.begin(), g_loadedFileName.end());
                                        sceneText += L"\nLoaded: " + fname;
                                    } else {
                                        sceneText += L"\nNo scene loaded (Ctrl+O: Library)";
                                    }
                                }
                                modeText += sceneText;

                                // Per-view extent for HUD display — same formula as the
                                // render path (window × view_scale of the current mode).
                                float dispScaleX, dispScaleY;
                                if (xr->renderingModeCount > 0) {
                                    uint32_t mode = xr->currentModeIndex;
                                    dispScaleX = xr->renderingModeScaleX[mode];
                                    dispScaleY = xr->renderingModeScaleY[mode];
                                } else {
                                    dispScaleX = xr->recommendedViewScaleX;
                                    dispScaleY = xr->recommendedViewScaleY;
                                }
                                uint32_t dispRenderW = (uint32_t)((double)windowW * dispScaleX);
                                uint32_t dispRenderH = (uint32_t)((double)windowH * dispScaleY);
                                if (dispRenderW == 0) dispRenderW = 1;
                                if (dispRenderH == 0) dispRenderH = 1;
                                std::wstring perfText = FormatPerformanceInfo(perfStats.fps, perfStats.frameTimeMs,
                                    dispRenderW, dispRenderH, windowW, windowH);
                                {
                                    wchar_t rqBuf[96];
                                    swprintf(rqBuf, 96, L"\nRender quality: %hs, scale %.2f (R)",
                                        gsRenderQualityLabel(g_gsRenderer.renderQuality()),
                                        g_gsRenderer.lastRenderScale());
                                    perfText += rqBuf;
                                }
                                std::wstring dispText = FormatDisplayInfo(xr->displayWidthM, xr->displayHeightM,
                                    xr->nominalViewerX, xr->nominalViewerY, xr->nominalViewerZ);
                                dispText += L"\n" + FormatScaleInfo(xr->recommendedViewScaleX, xr->recommendedViewScaleY);
                                dispText += L"\n" + FormatMode(xr->currentModeIndex, xr->pfnRequestDisplayRenderingModeEXT != nullptr,
                                    (xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount) ? xr->renderingModeNames[xr->currentModeIndex] : nullptr,
                                    xr->renderingModeCount,
                                    xr->renderingModeCount > 0 ? xr->renderingModeDisplay3D[xr->currentModeIndex] : true,
                                    xr->renderingModeCount > 0 ? xr->renderingModeIsRequestable[xr->currentModeIndex] : true);
                                std::wstring eyeText = FormatEyeTrackingInfo(
                                    xr->eyePositions, (uint32_t)eyeCount,
                                    xr->eyeTrackingActive, xr->isEyeTracking,
                                    xr->activeEyeTrackingMode, xr->supportedEyeTrackingModes,
                                    /*showModeToggleHint=*/false); // no T toggle in this demo

                                float fwdX = -sinf(inputSnapshot.yaw) * cosf(renderPitch);
                                float fwdY =  sinf(renderPitch);
                                float fwdZ = -cosf(inputSnapshot.yaw) * cosf(renderPitch);
                                std::wstring cameraText = FormatCameraInfo(
                                    inputSnapshot.cameraPosX, inputSnapshot.cameraPosY, inputSnapshot.cameraPosZ,
                                    fwdX, fwdY, fwdZ);
                                float hudM2v = 1.0f;
                                if (inputSnapshot.viewParams.virtualDisplayHeight > 0.0f && xr->displayHeightM > 0.0f)
                                    hudM2v = inputSnapshot.viewParams.virtualDisplayHeight / xr->displayHeightM;
                                std::wstring stereoText = FormatViewParams(
                                    inputSnapshot.viewParams.ipdFactor, inputSnapshot.viewParams.parallaxFactor,
                                    inputSnapshot.viewParams.perspectiveFactor, inputSnapshot.viewParams.scaleFactor);
                                {
                                    wchar_t vhBuf[128];  // fits the longest "held:" label
                                    int depthPct = (int)(inputSnapshot.viewParams.ipdFactor * 100.0f + 0.5f);
                                    // orbitEnabledByUser, not the snapshot flag —
                                    // the gate clears the latter for the frame, and
                                    // reporting that as "OFF" would blame the M key
                                    // for a hold the display mode asked for.
                                    const wchar_t* orbitLbl =
                                        !orbitEnabledByUser ? L"OFF"
                                        : orbitSuppressed
                                            ? (camRig ? L"ON (held: camera rig)"
                                                      : L"ON (held: transparent)")
                                        : (inputSnapshot.animationActive ? L"ON (running)"
                                                                         : L"ON (idle countdown)");
                                    swprintf(vhBuf, 128, L"\nvHeight: %.3f  m2v: %.3f\nDepth/IPD: %d%%  Auto-Orbit: %s",
                                        inputSnapshot.viewParams.virtualDisplayHeight, hudM2v, depthPct, orbitLbl);
                                    stereoText += vhBuf;
                                }
                                // Which rig is framing the scene, and the numbers that
                                // decided it — the camera rig's whole claim is that those
                                // numbers came from the photo, so show them.
                                {
                                    wchar_t rigBuf[192];
                                    if (camRig) {
                                        swprintf(rigBuf, 192,
                                            L"\nRig: camera  f=%.0fpx  %dx%d  base=%.0fmm  pivot=%.2fm (%hs)",
                                            g_camRig.fy, g_camRig.width, g_camRig.height,
                                            g_camRig.baselineM * 1000.0f, g_camRig.pivotM,
                                            g_camRig.focusSource.c_str());
                                    } else {
                                        swprintf(rigBuf, 192, L"\nRig: display  vH=%.3fm",
                                            inputSnapshot.viewParams.virtualDisplayHeight);
                                    }
                                    stereoText += rigBuf;
                                }
                                // #100: rear depth budget readout — only meaningful when the
                                // extension is enabled; depthBudgetPtr is null on a runtime
                                // that hasn't filled it yet (same locate), which reads as the
                                // conservative CLIPPED_NO_SOURCE/0vH default.
                                if (hasDepthBudgetExt) {
                                    const float rbFarOffsetVH = depthBudgetPtr ? depthBudgetPtr->farOffsetVH : 0.0f;
                                    const XrRearDepthBudgetStateDXR rbState = depthBudgetPtr
                                        ? depthBudgetPtr->state : XR_REAR_DEPTH_BUDGET_STATE_CLIPPED_NO_SOURCE_DXR;
                                    wchar_t rbBuf[192];
                                    // #100 v3: " mask" appended when XrContentMaskDXR was
                                    // actually chained this frame (haveContentMask) — the
                                    // silhouette ROI, not just the v2 bounds rect, reached
                                    // the runtime.
                                    if (haveContentBounds) {
                                        swprintf(rbBuf, 192, L"\nrear: %hs %.2fvH roi %.2f,%.2f-%.2f,%.2f%hs",
                                            dxr::RearDepthBudgetStateName(rbState), rbFarOffsetVH,
                                            contentBoundsRect.offset.x, contentBoundsRect.offset.y,
                                            contentBoundsRect.offset.x + contentBoundsRect.extent.width,
                                            contentBoundsRect.offset.y + contentBoundsRect.extent.height,
                                            haveContentMask ? " mask" : "");
                                    } else {
                                        swprintf(rbBuf, 192, L"\nrear: %hs %.2fvH%hs",
                                            dxr::RearDepthBudgetStateName(rbState), rbFarOffsetVH,
                                            haveContentMask ? " mask" : "");
                                    }
                                    stereoText += rbBuf;
                                }
                                // One panel line per text line, in the old panel's order.
                                g_infoLines.clear();
                                for (const std::wstring* t : {&sessionText, &modeText, &perfText, &dispText,
                                                              &eyeText, &cameraText, &stereoText}) {
                                    size_t start = 0;
                                    while (start <= t->size()) {
                                        size_t nl = t->find(L'\n', start);
                                        if (nl == std::wstring::npos) nl = t->size();
                                        if (nl > start) g_infoLines.push_back(ChromeUtf8(t->substr(start, nl - start)));
                                        start = nl + 1;
                                    }
                                }
                                {
                                    // A photo-lifted scene: what its file says about the camera.
                                    std::lock_guard<std::mutex> lk(g_captureInfoMutex);
                                    for (const std::string& l : g_captureInfoLines) g_infoLines.push_back(l);
                                }
                            }
                        }

                    }
                }

                // ── Toast layer ─────────────────────────────────────────────
                // Built and submitted only on the frames dxr::ToastState says a
                // message is live; once it expires the layer is simply absent
                // (a true toggle, not a transparent layer). Its own swapchain,
                // so it survives the transparent-mode chrome blackout above.
                // Only when the viewer chrome did not draw the toast this frame
                // (see-through, the Library page, or no chrome): one toast, never two.
                XrCompositionLayerWindowSpaceDXR toastLayer = {};
                bool toastLayerReady = false;
                if (rendered && !chromeToast && g_toastReady && g_hasToastSwapchain) {
                    std::wstring toastText;
                    float toastAlpha = 1.0f;
                    if (g_toast.Snapshot(toastText, toastAlpha)) {
                        static dxr::CachedLayerUploader s_toastUp;
                        static bool s_toastUpInit = false;
                        static bool s_toastUploadedOnce = false;
                        if (!s_toastUpInit) {
                            s_toastUpInit = s_toastUp.init(vkDevice, physDevice, queueFamilyIndex,
                                                           TOAST_TEX_W, TOAST_TEX_H);
                        }
                        // Alpha is quantised into the hash so the fade-out
                        // re-rasterizes, but a steady message does not.
                        const uint32_t alphaQ = (uint32_t)(toastAlpha * 32.0f);
                        uint64_t th = dxr::HashBytes(toastText.data(),
                                                     toastText.size() * sizeof(wchar_t));
                        th = dxr::HashBytes(&alphaQ, sizeof(alphaQ), th);
                        if (s_toastUpInit && s_toastUp.needsUpload(th)) {
                            uint32_t pitch = 0;
                            const void* px = RenderToastStandalone(g_toastHud, &pitch,
                                                                   toastText, toastAlpha);
                            uint32_t idx = 0;
                            if (px && AcquireWindowSpaceImage(g_toastSwapchain, idx)) {
                                if (s_toastUp.upload(graphicsQueue, g_toastSwapImages[idx].image,
                                                     px, pitch, TOAST_TEX_W * 4, TOAST_TEX_H, th)) {
                                    s_toastUploadedOnce = true;
                                }
                                ReleaseWindowSpaceImage(g_toastSwapchain);
                            }
                            if (px) UnmapHud(g_toastHud);
                        }
                        if (s_toastUploadedOnce) {
                            const dxr::ToastLayerRect tr = dxr::ComputeToastLayerRect(
                                windowW, windowH, (float)TOAST_TEX_W / (float)TOAST_TEX_H,
                                TOAST_SIZE_FRACTION, TOAST_Y_FRACTION);
                            toastLayer.type = (XrStructureType)XR_TYPE_COMPOSITION_LAYER_WINDOW_SPACE_DXR;
                            toastLayer.next = nullptr;
                            toastLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                            toastLayer.subImage.swapchain = g_toastSwapchain.swapchain;
                            toastLayer.subImage.imageRect.offset = {0, 0};
                            toastLayer.subImage.imageRect.extent = {(int32_t)TOAST_TEX_W,
                                                                    (int32_t)TOAST_TEX_H};
                            toastLayer.subImage.imageArrayIndex = 0;
                            toastLayer.x = tr.x;
                            toastLayer.y = tr.y;
                            toastLayer.width = tr.width;
                            toastLayer.height = tr.height;
                            toastLayer.disparity = 0.0f;
                            toastLayerReady = true;
                            // One-shot (never per-frame): proves the layer
                            // actually reached xrEndFrame, which is otherwise
                            // only checkable by eye on the panel.
                            static bool s_toastLoggedOnce = false;
                            if (!s_toastLoggedOnce) {
                                s_toastLoggedOnce = true;
                                LOG_INFO("Toast layer submitted: rect=(%.3f,%.3f %.3fx%.3f) "
                                         "of a %ux%u window",
                                         tr.x, tr.y, tr.width, tr.height, windowW, windowH);
                            }
                        }
                    }
                }

                // Submit frame
                //
                // submitViewCount below is the number of views RENDERED this frame
                // (the active mode's count, reconciled with what was located /
                // written / fits). The projection layer itself carries EVERY
                // located view — layerViewCount — see the ADR-041 block after it.
                uint32_t submitViewCount = (xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount) ? xr->renderingModeViewCounts[xr->currentModeIndex] : 2;
                if (submitViewCount == 0) submitViewCount = 1;
                if (submitViewCount > 8) submitViewCount = 8;  // matches projectionViews[8] sizing

                // runtime#1486 INV-3.1: never submit more views than were LOCATED,
                // than were actually written into projectionViews[], or than the
                // swapchain has slices. Until now this count came straight off the
                // active rendering mode and was never reconciled with the other
                // three, so any disagreement (a mode switch racing the locate, a
                // runtime reporting fewer views than the mode advertises) reached
                // xrEndFrame as a malformed layer. Clamping keeps the layer valid;
                // dropping to layerCount 0 would blank the display instead, so the
                // floor is 1. Logged ONCE per distinct disagreement — never
                // per-frame — because a silent clamp is how this class of bug hides.
                if (rendered) {
                    uint32_t clamped = submitViewCount;
                    if (locatedViewCount > 0 && clamped > locatedViewCount) clamped = locatedViewCount;
                    if (filledViewCount > 0 && clamped > filledViewCount) clamped = filledViewCount;
                    if (atlasSliceCount > 0 && clamped > atlasSliceCount) clamped = atlasSliceCount;
                    if (clamped < 1) clamped = 1;
                    if (clamped != submitViewCount) {
                        static uint32_t s_lastClampKey = 0;
                        const uint32_t key = (submitViewCount << 24) | (locatedViewCount << 16) |
                                             (filledViewCount << 8) | (atlasSliceCount & 0xFFu);
                        if (key != s_lastClampKey) {
                            s_lastClampKey = key;
                            LOG_WARN("Submitted view count clamped %u -> %u "
                                     "(mode=%u located=%u rendered=%u slices=%u)",
                                     submitViewCount, clamped, submitViewCount,
                                     locatedViewCount, filledViewCount, atlasSliceCount);
                        }
                        submitViewCount = clamped;
                    }
                }

                // ADR-041 (runtime#1612): under PRIMARY_MULTIVIEW_DXR xrEndFrame
                // must carry EVERY located view. A 1-view (2D) frame submitted as a
                // 1-view layer is REJECTED outright, so the panel drops to 2D while
                // still showing the last woven 3D frame — a frozen double image.
                // Render only the active views ([0, submitViewCount) is filled
                // above) and point the unrendered tail at view 0's image; the
                // runtime ignores those pixels. locatedViewCount <= 8 (the locate
                // capacity), so the tail stays inside projectionViews[8].
                uint32_t layerViewCount = submitViewCount;
                if (rendered && locatedViewCount > submitViewCount) {
                    DxrAliasInactiveViews(projectionViews, locatedViews, locatedViewCount, submitViewCount);
                    layerViewCount = locatedViewCount;
                }
                // The Library page / viewer chrome is the LAST layer: over the
                // projection and over the legacy toast layer.
                const XrCompositionLayerBaseHeader* browserLayers[1] = {
                    reinterpret_cast<const XrCompositionLayerBaseHeader*>(&browserLayer)};
                if (rendered && (toastLayerReady || browserOn)) {
                    // SOURCE_ALPHA on the projection layer: displayxr::common's
                    // EndFrame family defaults projectionLayerFlags to 0, so this demo
                    // passes the bit explicitly — required for the Ctrl+T
                    // transparent-background path; a no-op when opaque.
                    //
                    // The legacy HUD layer is never submitted (submitHud=false): the
                    // viewer chrome replaced it. Its footprint arguments are ignored.
                    // #100 v2: frameEndNext carries XrContentBoundsDXR (nullptr whenever
                    // the extension is off, no scene is loaded or the Library grid
                    // filled the atlas).
                    const bool ended = EndFrameWithWindowSpaceLayers(*xr, frameState.predictedDisplayTime, projectionViews,
                        0.0f, 0.0f, layerFracW, layerFracH, 0.0f, layerViewCount,
                        toastLayerReady ? &toastLayer : nullptr, toastLayerReady ? 1u : 0u,
                        0, 0, -1, -1,
                        /*submitHud=*/false,
                        XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
                        /*projectionNext=*/nullptr,
                        /*extraLayers=*/browserOn ? browserLayers : nullptr,
                        /*extraLayerCount=*/browserOn ? 1u : 0u,
                        frameEndNext);
                    // A refused frame with the HUD layer in it turns the Library off
                    // for the session (browser_hud.h): the next frames end without it.
                    if (browserOn) gsbrowser::report_frame(ended);
                } else if (rendered) {
                    EndFrame(*xr, frameState.predictedDisplayTime, projectionViews, layerViewCount,
                        XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT,
                        /*projectionNext=*/nullptr, frameEndNext);
                } else {
                    // Not rendered (no locate, no scene pass): the Library page /
                    // chrome alone, if it drew, so it does not blink out.
                    XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
                    endInfo.next = frameEndNext;  // #100 v2: chain even on a not-rendered frame
                    endInfo.displayTime = frameState.predictedDisplayTime;
                    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                    endInfo.layerCount = browserOn ? 1u : 0u;
                    endInfo.layers = browserOn ? browserLayers : nullptr;
                    const XrResult er = xrEndFrame(xr->session, &endInfo);
                    if (browserOn && er == XR_ERROR_LAYER_INVALID) {
                        gsbrowser::disable();
                        LOG_WARN("Library layer refused (XR_ERROR_LAYER_INVALID): the Library is off for this session");
                        endInfo.layerCount = 0;
                        endInfo.layers = nullptr;
                        xrEndFrame(xr->session, &endInfo);
                    }
                }
            }
            // The Library's picture of a just-opened user scene, once it has settled: two
            // views offscreen, opaque, with the backdrop on the display rig. On this thread,
            // which is also the one that loads, so the scene cannot change under it.
            bool thumbScene;
            {
                std::lock_guard<std::mutex> lock(g_sceneMutex);
                thumbScene = g_gsRenderer.hasScene();
            }
            if (thumbScene) {
                g_thumb.tick([](const GsThumbnailTarget& t) {
                    const GsShowSceneScope<GsActiveRenderer> show(g_gsRenderer);  // another scene may be loading
                    g_gsRenderer.setBackdrop(t.displayRig && g_views.wall);
                    g_gsRenderer.setBackdropStrength(t.displayRig && g_views.wall ? 1.0f : 0.0f);
                    g_gsRenderer.beginFrame();
                    for (uint32_t v = 0; v < 2; v++)
                        g_gsRenderer.renderEye(t.image, t.format, t.width, t.height, v * t.viewSize, 0,
                                               t.viewSize, t.viewSize, t.views[v].view, t.views[v].proj,
                                               /*transparentBg=*/false, t.views[v].clipNear, t.views[v].clipFar,
                                               /*clipFadeFrac=*/0.15f);
                    g_gsRenderer.endFrame();
                });
            }
        } else {
            Sleep(100);
        }
    }

    if (renderCmdPool != VK_NULL_HANDLE)
        vkDestroyCommandPool(vkDevice, renderCmdPool, nullptr);

    if (xr->exitRequested && g_running.load()) {
        PostMessage(hwnd, WM_CLOSE, 0, 0);
    }

    // A load still being read is not waited for (gs_load_queue.h); an upload in
    // flight is dropped here, on the thread that owns the queue.
    {
        std::lock_guard<std::mutex> lock(g_sceneMutex);
        g_loads.Cancel(g_gsRenderer);
    }
    g_loaderEnded.store(g_loads.Shutdown(200));

    LOG_INFO("[RenderThread] Exiting");
}

// Global crash handler
static LONG WINAPI CrashHandler(EXCEPTION_POINTERS* exInfo) {
    const char* excName = "UNKNOWN";
    switch (exInfo->ExceptionRecord->ExceptionCode) {
        case EXCEPTION_ACCESS_VIOLATION:      excName = "ACCESS_VIOLATION"; break;
        case EXCEPTION_STACK_OVERFLOW:        excName = "STACK_OVERFLOW"; break;
        case EXCEPTION_INT_DIVIDE_BY_ZERO:    excName = "INT_DIVIDE_BY_ZERO"; break;
        case EXCEPTION_ILLEGAL_INSTRUCTION:   excName = "ILLEGAL_INSTRUCTION"; break;
        case EXCEPTION_IN_PAGE_ERROR:         excName = "IN_PAGE_ERROR"; break;
        case EXCEPTION_GUARD_PAGE:            excName = "GUARD_PAGE"; break;
    }
    LOG_ERROR("!!! UNHANDLED EXCEPTION: %s (0x%08X) at address 0x%p !!!",
        excName, exInfo->ExceptionRecord->ExceptionCode,
        exInfo->ExceptionRecord->ExceptionAddress);
    return EXCEPTION_CONTINUE_SEARCH;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    (void)hPrevInstance;
    (void)lpCmdLine;

    SetUnhandledExceptionFilter(CrashHandler);

    if (!InitializeLogging(APP_NAME)) {
        MessageBox(nullptr, L"Failed to initialize logging", L"Warning", MB_OK | MB_ICONWARNING);
    }

    LOG_INFO("=== DXR Splat Viewer (Vulkan) ===");

    // ── The undock launch contract ──────────────────────────────────────────
    // GetCommandLineW, not WinMain's ANSI lpCmdLine, so a non-ASCII path
    // survives. One parse, one policy — see displayxr-common/common/launch_args.h.
    g_launch = dxr::ParseLaunchArgsFromCommandLine();
    LOG_INFO("Launch: transparent=%d rect=%d(%d,%d %dx%d) src=%s(%s) positional='%s' "
             "vh=%d(%.3f) pose=%d(%.1f,%.1f,%.3f) margin=%d(%.3f) "
             "dpr=%d(%.2f) type='%s' title='%s' protocol=%d maxBytes=%llu noCache=%d",
             g_launch.transparent ? 1 : 0, g_launch.hasRect ? 1 : 0,
             g_launch.rectX, g_launch.rectY, g_launch.rectW, g_launch.rectH,
             g_launch.src.c_str(),
             g_launch.srcKind == dxr::LaunchSrcKind::Url ? "url"
                 : g_launch.srcKind == dxr::LaunchSrcKind::LocalPath ? "path" : "none",
             g_launch.positionalPath.c_str(),
             g_launch.hasVh ? 1 : 0, g_launch.vh,
             g_launch.hasPose ? 1 : 0, g_launch.poseYawDeg, g_launch.posePitchDeg,
             g_launch.poseZoom,
             g_launch.hasMargin ? 1 : 0, g_launch.margin,
             g_launch.hasDpr ? 1 : 0, g_launch.dpr,
             g_launch.type.c_str(), g_launch.title.c_str(), g_launch.fromProtocol ? 1 : 0,
             (unsigned long long)g_launch.maxBytes, g_launch.noCache ? 1 : 0);
    // The shared parser meets this viewer's own flags and says so; that is not
    // a problem worth a WARN, because they ARE handled — just by the rig pass.
    for (const std::string& w : g_launch.warnings)
        if (!GsIsOwnFlagWarning(w)) LOG_WARN("launch: %s", w.c_str());

    // The rig flags are a SECOND pass over the same command line
    // (GsParseRigFlags leaves tokens it does not own alone, and the launch
    // parser only WARNS about tokens it does not know), so neither parser has
    // to learn the other's vocabulary. GetCommandLineW for the same reason the
    // launch parser uses it — a non-ASCII path must survive — converted back to
    // UTF-8 because the rig parser is the platform-neutral one shared with the
    // other arms. argv[0] is kept: GsParseRigFlags skips it, like every argv
    // consumer.
    {
        int rigArgc = 0;
        LPWSTR* rigArgvW = CommandLineToArgvW(GetCommandLineW(), &rigArgc);
        if (rigArgvW) {
            std::vector<std::string> rigArgStore;
            rigArgStore.reserve((size_t)rigArgc);
            for (int i = 0; i < rigArgc; i++) rigArgStore.push_back(dxr::Utf8FromWide(rigArgvW[i]));
            LocalFree(rigArgvW);
            std::vector<const char*> rigArgv;
            rigArgv.reserve(rigArgStore.size());
            for (const std::string& a : rigArgStore) rigArgv.push_back(a.c_str());
            std::vector<std::string> rigWarn;
            GsParseRigFlags(rigArgc, rigArgv.empty() ? nullptr : rigArgv.data(),
                            g_rigFlags, &rigWarn);
            for (const std::string& w : rigWarn) LOG_WARN("rig: %s", w.c_str());
            if (g_rigFlags.hasRig || g_rigFlags.hasFx || g_rigFlags.hasFy ||
                g_rigFlags.hasSize || g_rigFlags.hasBaseline || g_rigFlags.hasPivot ||
                g_rigFlags.hasMode) {
                LOG_INFO("Rig flags: rig=%d(%s) fx=%d(%.3f) fy=%d(%.3f) cx=%d(%.1f) cy=%d(%.1f) "
                         "size=%d(%dx%d) baseline=%d(%.4f) pivot=%d(%.3f) mode=%d(%d)",
                         g_rigFlags.hasRig ? 1 : 0,
                         g_rigFlags.rig == GsRigKind::Camera ? "camera" : "display",
                         g_rigFlags.hasFx ? 1 : 0, g_rigFlags.fx,
                         g_rigFlags.hasFy ? 1 : 0, g_rigFlags.fy,
                         g_rigFlags.hasCx ? 1 : 0, g_rigFlags.cx,
                         g_rigFlags.hasCy ? 1 : 0, g_rigFlags.cy,
                         g_rigFlags.hasSize ? 1 : 0, g_rigFlags.width, g_rigFlags.height,
                         g_rigFlags.hasBaseline ? 1 : 0, g_rigFlags.baselineM,
                         g_rigFlags.hasPivot ? 1 : 0, g_rigFlags.pivotM,
                         g_rigFlags.hasMode ? 1 : 0, g_rigFlags.mode);
            }
        }
    }
    g_cliRigFlags = g_rigFlags;  // restored on every load (the chrome's rig switch edits g_rigFlags)
    // An undocked viewer must run its OWN in-process compositor. A protocol handler
    // inherits the browser's environment (XRT_FORCE_MODE=ipc), which would make this
    // process an IPC client that is not the panel owner: 2D whenever the browser holds
    // the panel, no drag phase-snap. Must run before xrCreateInstance loads the runtime.
    // Inherited IPC routing cannot be overridden in place (the runtime DLL's dynamic CRT
    // snapshots the environment at process start), so re-launch once with a scrubbed
    // block and let the child run. The in-place override below stays as the fallback.
    if (dxr::ReexecWithCleanRuntimeEnvIfNeeded(g_launch)) {
        LOG_WARN("launch: inherited IPC routing -> re-launched with a clean environment; this instance exits");
        ShutdownLogging();
        return 0;
    }
    if (dxr::ForceInProcessRuntimeForUndock(g_launch))
        LOG_WARN("launch: inherited IPC routing overridden -> XRT_FORCE_MODE=native (undock is standalone)");
    if (!g_launch.ok()) {
        for (const std::string& e : g_launch.errors) LOG_ERROR("launch: %s", e.c_str());
        // A protocol launch has no console to read the error from, and the
        // browser already asked the user to open this app — say why nothing
        // appeared. A CLI launch gets the log and a non-zero exit code.
        if (g_launch.fromProtocol) {
            LaunchMessageBox(dxr::WideFromUtf8(g_launch.errors[0]), MB_ICONERROR);
        }
        ShutdownLogging();
        return 2;
    }

    // Register HKCU\Software\Classes\displayxr-view -> this exe. Done by the
    // VIEWER, not the installer: the NSIS installers run elevated, so their HKCU
    // writes land in the elevating admin's hive. Idempotent; a LIVE sibling that
    // already owns the scheme is left alone (type forwarding covers that).
    {
        const bool reg = dxr::EnsureViewProtocolRegistered(
            dxr::ThisExePath(), L"DXR Splat Viewer");
        LOG_INFO("displayxr-view protocol association: %s", reg ? "usable" : "FAILED");
    }

    if (g_launch.fromProtocol) {
        // (a) Wrong viewer for this asset. One scheme serves every viewer so the
        // browser only asks once; whoever the OS launched forwards by type.
        if (!g_launch.type.empty() && g_launch.type != "splat") {
            const std::wstring sibling =
                dxr::FindSiblingViewer(L"ModelViewer", L"model_viewer_handle_vk_win.exe");
            if (sibling.empty()) {
                LOG_ERROR("type='%s' is not ours and the model viewer is not installed",
                          g_launch.type.c_str());
                LaunchMessageBox(
                    L"This link opens a 3D model, which needs the DisplayXR 3D Model Viewer.\n\n"
                    L"Please install the DisplayXR 3D Model Viewer and try again.",
                    MB_ICONINFORMATION);
                ShutdownLogging();
                return 3;
            }
            const bool launched = dxr::LaunchViewerWithUrl(
                sibling, dxr::WideFromUtf8(g_launch.protocolUrl));
            LOG_INFO("Forwarded type='%s' to %ls: %s", g_launch.type.c_str(), sibling.c_str(),
                     launched ? "ok" : "FAILED");
            ShutdownLogging();
            return launched ? 0 : 3;
        }
        // (b) Already running? Hand the URL to that instance and exit, so a page
        // that undocks twice retargets one window instead of stacking viewers.
        g_singleInstanceMutex = dxr::AcquireSingleInstanceOrForward(
            L"Local\\DisplayXR.GaussianSplat.Undock", WINDOW_CLASS, g_launch.protocolUrl);
        if (g_singleInstanceMutex == nullptr) {
            LOG_INFO("Forwarded the URL to the running instance; exiting");
            ShutdownLogging();
            return 0;
        }
    }

    // Mirror the launch into the render-thread-visible flags before anything
    // that reads them (the bundled auto-load runs during init, below).
    if (g_launch.hasVh) {
        g_vhPinned.store(true, std::memory_order_relaxed);
        g_vhPinnedValue.store(g_launch.vh, std::memory_order_relaxed);
    }
    if (g_launch.hasMargin) {
        g_marginPinned.store(true, std::memory_order_relaxed);
        g_marginValue.store(g_launch.margin, std::memory_order_relaxed);
    }
    if (g_launch.hasPose) {
        g_poseYawDeg.store(g_launch.poseYawDeg, std::memory_order_relaxed);
        g_posePitchDeg.store(g_launch.posePitchDeg, std::memory_order_relaxed);
        g_poseZoom.store(g_launch.poseZoom, std::memory_order_relaxed);
        g_posePinned.store(true, std::memory_order_relaxed);
    }
    if (g_launch.srcKind != dxr::LaunchSrcKind::None || !g_launch.positionalPath.empty()) {
        g_suppressBundledAutoLoad.store(true, std::memory_order_relaxed);
    }
    g_transparentBg.store(g_launch.transparent);
    g_borderless.store(g_launch.transparent);

    // Drift guard: assert the view/unproject/orientation conventions are
    // self-consistent (round-trip + +NDC->+world). A non-zero result means the
    // render-vs-pick frame math has drifted — fail loud rather than ship a
    // silently-inverted picker (the head->feet bug class). Mirrors macOS.
    {
        int stFails = display3d_selftest();
        if (stFails == 0)
            LOG_INFO("display3d self-test passed (view/unproject/orientation consistent)");
        else
            LOG_ERROR("display3d self-test FAILED with %d check(s) — pick ray math has drifted", stFails);
    }

    // Add DisplayXR to DLL search path
    {
        HKEY hKey;
        char installPath[MAX_PATH] = {0};
        DWORD pathSize = sizeof(installPath);
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "Software\\DisplayXR\\Runtime", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            if (RegQueryValueExA(hKey, "InstallPath", nullptr, nullptr, (LPBYTE)installPath, &pathSize) == ERROR_SUCCESS) {
                LOG_INFO("Adding DisplayXR install path to DLL search: %s", installPath);
                SetDllDirectoryA(installPath);
            }
            RegCloseKey(hKey);
        }
    }

    // Initialize OpenXR FIRST — xrGetSystemProperties needs only instance +
    // system id, and returns the 3D panel desktop position the window below
    // is created at (INV-1.3 ordering: instance → system → properties →
    // window → session; runtime#715).
    XrSessionManager xr = {};
    g_xr = &xr;
    if (!InitializeOpenXR(xr)) {
        LOG_ERROR("OpenXR initialization failed");
        g_xr = nullptr;
        ShutdownLogging();
        return 1;
    }

    // Create the app window on the 3D panel
    int32_t panelLeft = 0, panelTop = 0;
    GetDisplayDesktopPosition(panelLeft, panelTop);
    // --rect=X,Y,W,H replaces the default placement. Physical virtual-screen
    // pixels (this exe declares PerMonitorV2, so no DPI virtualisation).
    if (g_launch.hasRect) {
        int32_t rx = g_launch.rectX, ry = g_launch.rectY;
        ClampRectIntoPanel(rx, ry, g_launch.rectW, g_launch.rectH);
        LOG_INFO("Launch rect: requested (%d,%d %dx%d) -> final (%d,%d %dx%d) "
                 "panel=(%d,%d %dx%d) confirmed=%d dpr=%.2f",
                 g_launch.rectX, g_launch.rectY, g_launch.rectW, g_launch.rectH,
                 rx, ry, g_launch.rectW, g_launch.rectH,
                 g_displayDesktopRect.offset.x, g_displayDesktopRect.offset.y,
                 g_displayDesktopRect.extent.width, g_displayDesktopRect.extent.height,
                 g_displayPanelConfirmed ? 1 : 0, g_launch.hasDpr ? g_launch.dpr : 0.0f);
        panelLeft = rx;
        panelTop = ry;
        g_windowWidth = (UINT)g_launch.rectW;
        g_windowHeight = (UINT)g_launch.rectH;
    }
    HWND hwnd = CreateAppWindow(hInstance, (int)g_windowWidth, (int)g_windowHeight,
                                panelLeft, panelTop, g_launch.transparent,
                                dxr::WideFromUtf8(g_launch.title));
    if (!hwnd) {
        LOG_ERROR("Failed to create window");
        CleanupOpenXR(xr);
        g_xr = nullptr;
        ShutdownLogging();
        return 1;
    }
    // Publish for GetAutoFitViewport (the bundled auto-load fits before ShowWindow).
    g_appWindow = hwnd;

    // Try to load sim_display_set_output_mode
    {
        HMODULE rtModule = GetModuleHandleA("openxr_displayxr.dll");
        if (!rtModule) rtModule = GetModuleHandleA("openxr_displayxr");
        if (rtModule) {
            g_pfnSetOutputMode = (PFN_sim_display_set_output_mode)GetProcAddress(rtModule, "sim_display_set_output_mode");
        }
        LOG_INFO("sim_display output mode: %s", g_pfnSetOutputMode ? "available" : "not available");
    }

    // Get Vulkan graphics requirements
    if (!GetVulkanGraphicsRequirements(xr)) {
        LOG_ERROR("Failed to get Vulkan graphics requirements");
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Create Vulkan instance
    VkInstance vkInstance = VK_NULL_HANDLE;
    if (!CreateVulkanInstance(xr, vkInstance)) {
        LOG_ERROR("Vulkan instance creation failed");
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Get physical device
    VkPhysicalDevice physDevice = VK_NULL_HANDLE;
    if (!GetVulkanPhysicalDevice(xr, vkInstance, physDevice)) {
        LOG_ERROR("Failed to get Vulkan physical device");
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Find graphics queue family
    uint32_t queueFamilyIndex = 0;
    if (!FindGraphicsQueueFamily(physDevice, queueFamilyIndex)) {
        LOG_ERROR("No graphics queue family found");
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Create logical device
    VkDevice vkDevice = VK_NULL_HANDLE;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    if (!CreateVulkanDevice(xr, physDevice, queueFamilyIndex, vkDevice, graphicsQueue)) {
        LOG_ERROR("Vulkan device creation failed");
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Create session
    if (!CreateSession(xr, vkInstance, physDevice, vkDevice, queueFamilyIndex, 0, hwnd)) {
        LOG_ERROR("OpenXR session creation failed");
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    if (!CreateSpaces(xr)) {
        LOG_ERROR("Reference space creation failed");
        CleanupOpenXR(xr);
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        ShutdownLogging();
        return 1;
    }

    // Hands: inert unless the runtime has a hand-tracking provider (the
    // DisplayXR Ultraleap provider on Windows, or sim_input).
    {
        gshands::HandGestureConfig hcfg;
        hcfg.applyEnvironment();
        g_handGestures.setConfig(hcfg);
        g_handTracking.init(xr.instance, xr.systemId, xr.session, XrHandTrackingExtEnabled());
    }
    // Fling inertia: the model viewer's defaults, DXR_GS_FLING* overrides.
    {
        gsorbit::OrbitMotionConfig ocfg;
        ocfg.applyEnvironment();
        g_orbitMotion.setConfig(ocfg);
        LOG_INFO("orbit: fling %s (mouse %s, tau %.2f s, friction %.2f rad/s^2, display rig only)",
                 ocfg.flingEnabled ? "on" : "off", ocfg.flingMouse ? "on" : "off", ocfg.tauS,
                 ocfg.frictionRadS2);
    }
    // Eased user reset (Space / double pinch): spring rate, 0 = the old snap.
    if (const char* e = std::getenv("DXR_GS_RESET_OMEGA")) {
        const float w = (float)std::atof(e);
        g_resetOmega = (w > 0.0f) ? (std::min)(w, 100.0f) : 0.0f;
        LOG_INFO("Reset: DXR_GS_RESET_OMEGA -> %.1f rad/s%s", g_resetOmega,
                 g_resetOmega > 0.0f ? "" : " (snap, no glide)");
    }

    if (!CreateSwapchain(xr)) {
        LOG_ERROR("Swapchain creation failed");
        CleanupOpenXR(xr);
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        ShutdownLogging();
        return 1;
    }

    // Enumerate Vulkan swapchain images
    std::vector<XrSwapchainImageVulkanKHR> swapchainImages;
    {
        uint32_t count = xr.swapchain.imageCount;
        swapchainImages.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
        xrEnumerateSwapchainImages(xr.swapchain.swapchain, count, &count,
            (XrSwapchainImageBaseHeader*)swapchainImages.data());
        LOG_INFO("Enumerated %u Vulkan swapchain images", count);

        // Extract VkImage handles for render thread access
    }
    std::vector<VkImage> swapchainVkImages(swapchainImages.size());
    for (uint32_t i = 0; i < (uint32_t)swapchainImages.size(); i++) {
        swapchainVkImages[i] = swapchainImages[i].image;
    }

    // Ghost hands: only with live hand tracking. A render-thread object,
    // created before the thread starts (same as the splat renderer).
    if (g_handTracking.enabled()) {
        if (const char* e = std::getenv("DXR_GS_HANDS_DRAW")) {
            if (std::strcmp(e, "0") == 0) {
                g_handsDraw.store(false);
                LOG_INFO("Hands: DXR_GS_HANDS_DRAW=0 - ghost hands start hidden (H shows them)");
            }
        }
        if (!g_handOverlay.init(vkDevice, physDevice, graphicsQueue, queueFamilyIndex,
                                (VkFormat)xr.swapchain.format, xr.swapchain.width, xr.swapchain.height,
                                swapchainVkImages)) {
            LOG_WARN("Hands: ghost-hand overlay unavailable - gestures only");
        }
    }

    // Initialize 3DGS renderer with the OpenXR Vulkan device
    {
        uint32_t renderW = xr.swapchain.width;   // Full width — mono uses entire swapchain
        uint32_t renderH = xr.swapchain.height;
        {
            std::string qSource;
            const GsRenderQuality q = gsStartupRenderQuality(qSource);
            g_renderQuality.store((int)q);
            g_gsRenderer.setRenderQuality(q);
            LOG_INFO("Render quality: %s (from %s; R cycles it)", gsRenderQualityLabel(q), qSource.c_str());
            if (g_qualityCycler.initFromEnv())
                LOG_INFO("DXR_GS_QUALITY_CYCLE_S=%.1f: stepping the render quality on a timer",
                         g_qualityCycler.periodS);
        }
        const bool gsInitOk = g_gsRenderer.init(vkInstance, physDevice, vkDevice, graphicsQueue,
                                                queueFamilyIndex, renderW, renderH);
        // The Library's picture of a user scene (gs_thumbnail.h): written off the render
        // thread, the cache kept to its limit, and the Library told so it can show it.
        if (gsInitOk) {
            const char* thumbWhy = "";
            g_thumb.setEnabled(GsThumbnailsEnabledFromEnv(&thumbWhy));
            if (g_thumb.enabled() && g_thumb.init(physDevice, vkDevice, graphicsQueue, queueFamilyIndex,
                                                  (VkFormat)xr.swapchain.format, renderW, renderH)) {
                g_thumb.setOnWritten([](bool ok, const std::string& path) {
                    if (!ok) return;
                    const size_t slash = path.find_last_of("/\\");
                    dxr::library::TrimThumbnailCache(slash == std::string::npos ? std::string() : path.substr(0, slash));
                    gsbrowser::thumbnails_changed();
                    LOG_INFO("Thumbnail written: %s", path.c_str());
                });
                LOG_INFO("Thumbnails on (%s)", thumbWhy);
            } else {
                LOG_INFO("Thumbnails off (%s)", thumbWhy);
            }
        }
#if defined(GS_RENDERER_RUNTIME)
        // Which of the two splat renderers this GPU got, and why (run-time
        // selection, gs_auto_renderer.h). One line per session.
        LOG_INFO("%s", g_gsRenderer.selectionSummary().c_str());
#elif defined(GS_RENDERER_GRAPHICS)
        LOG_INFO("Splat renderer: graphics (compile-time pin, GS_RENDERER=GRAPHICS)");
#else
        LOG_INFO("Splat renderer: compute (compile-time pin, GS_RENDERER=COMPUTE)");
#endif
        if (!gsInitOk) {
            LOG_WARN("3DGS renderer init failed - scene rendering will not be available");
        } else {
            // Depth-aware cursor: every load from here on (the startup one
            // below included) also builds the splat ray cast, on a worker.
            // Off when the extension is absent / opted out.
            g_gsRenderer.setCursorRayCast(XrCursorDepthSpecVersion() > 0);
            // Startup scene selection. A local asset named on the command line
            // loads here, synchronously, exactly where the bundled sample would
            // have — the render thread does not exist yet, so this is the one
            // moment loadScene may run off it. A URL cannot: it is kicked after
            // the render thread is up, so the toast can report it.
            if (g_launch.srcKind == dxr::LaunchSrcKind::LocalPath) {
                LoadSceneAtStartup(dxr::NarrowPathForFopen(g_launch.src), "Loading --src");
            } else if (!g_launch.positionalPath.empty()) {
                LoadSceneAtStartup(dxr::NarrowPathForFopen(g_launch.positionalPath),
                                   "Loading command-line scene");
            }
            TryAutoLoadBundledScene();
        }
    }

    // Initialize HUD renderer
    uint32_t hudWidth = (uint32_t)(xr.swapchain.width * HUD_WIDTH_FRACTION);
    uint32_t hudHeight = (uint32_t)(xr.swapchain.height * HUD_HEIGHT_FRACTION);

    HudRenderer hudRenderer = {};
    uint32_t hudFontBaseHeight = (uint32_t)(xr.swapchain.height * HUD_FONT_BASE_FRACTION);
    bool hudOk = InitializeHudRenderer(hudRenderer, hudWidth, hudHeight, hudFontBaseHeight);
    if (!hudOk) {
        LOG_WARN("HUD renderer init failed - HUD will not be displayed");
    }

    // Create HUD swapchain
    std::vector<XrSwapchainImageVulkanKHR> hudSwapImages;
    if (hudOk) {
        if (CreateHudSwapchain(xr, hudWidth, hudHeight)) {
            uint32_t count = xr.hudSwapchain.imageCount;
            hudSwapImages.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
            xrEnumerateSwapchainImages(xr.hudSwapchain.swapchain, count, &count,
                (XrSwapchainImageBaseHeader*)hudSwapImages.data());
            LOG_INFO("HUD swapchain: enumerated %u Vulkan images", count);
        } else {
            LOG_WARN("HUD swapchain creation failed - HUD will not be displayed");
            hudOk = false;
        }
    }

    // Create HUD staging buffer
    VkBuffer hudStagingBuffer = VK_NULL_HANDLE;
    VkDeviceMemory hudStagingMemory = VK_NULL_HANDLE;
    void* hudStagingMapped = nullptr;
    VkCommandPool hudCmdPool = VK_NULL_HANDLE;

    if (hudOk) {
        VkBufferCreateInfo bufInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufInfo.size = (VkDeviceSize)hudWidth * hudHeight * 4;
        bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        if (vkCreateBuffer(vkDevice, &bufInfo, nullptr, &hudStagingBuffer) != VK_SUCCESS) {
            LOG_WARN("Failed to create HUD staging buffer");
            hudOk = false;
        }

        if (hudOk) {
            VkMemoryRequirements memReqs;
            vkGetBufferMemoryRequirements(vkDevice, hudStagingBuffer, &memReqs);

            VkPhysicalDeviceMemoryProperties memProps;
            vkGetPhysicalDeviceMemoryProperties(physDevice, &memProps);

            uint32_t memTypeIndex = UINT32_MAX;
            for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
                if ((memReqs.memoryTypeBits & (1 << i)) &&
                    (memProps.memoryTypes[i].propertyFlags &
                        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                    memTypeIndex = i;
                    break;
                }
            }

            if (memTypeIndex == UINT32_MAX) {
                LOG_WARN("No suitable memory type for HUD staging buffer");
                hudOk = false;
            } else {
                VkMemoryAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                allocInfo.allocationSize = memReqs.size;
                allocInfo.memoryTypeIndex = memTypeIndex;
                vkAllocateMemory(vkDevice, &allocInfo, nullptr, &hudStagingMemory);
                vkBindBufferMemory(vkDevice, hudStagingBuffer, hudStagingMemory, 0);
                vkMapMemory(vkDevice, hudStagingMemory, 0, bufInfo.size, 0, &hudStagingMapped);
            }
        }

        if (hudOk) {
            VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            poolInfo.queueFamilyIndex = queueFamilyIndex;
            if (vkCreateCommandPool(vkDevice, &poolInfo, nullptr, &hudCmdPool) != VK_SUCCESS) {
                LOG_WARN("Failed to create HUD command pool");
                hudOk = false;
            }
        }

        if (hudOk) {
            LOG_INFO("HUD Vulkan resources created (%ux%u)", hudWidth, hudHeight);
        }
    }

    // ── Toast window-space layer ────────────────────────────────────────────
    // Its own small swapchain rather than a corner of the HUD, because the HUD
    // (and every other piece of chrome) is HIDDEN in transparent mode by design
    // — which is precisely when a download most needs to say something. Failure
    // is non-fatal: the log still carries the progress.
    {
        if (InitializeHudRenderer(g_toastHud, TOAST_TEX_W, TOAST_TEX_H, TOAST_FONT_BASE) &&
            CreateWindowSpaceSwapchain(xr, g_toastSwapchain, TOAST_TEX_W, TOAST_TEX_H)) {
            uint32_t c = g_toastSwapchain.imageCount;
            g_toastSwapImages.resize(c, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
            xrEnumerateSwapchainImages(g_toastSwapchain.swapchain, c, &c,
                (XrSwapchainImageBaseHeader*)g_toastSwapImages.data());
            g_hasToastSwapchain = true;
            g_toastReady = true;
            LOG_INFO("Toast swapchain: %ux%u, %u images", TOAST_TEX_W, TOAST_TEX_H, c);
        } else {
            LOG_WARN("Toast layer unavailable - progress will only reach the log");
        }
    }

    // A --transparent launch must not steal focus: it is a floating overlay a
    // page spawned, not a window the user asked to switch to.
    ShowWindow(hwnd, g_launch.transparent ? SW_SHOWNOACTIVATE : nCmdShow);
    UpdateWindow(hwnd);

    LOG_INFO("");
    LOG_INFO("=== Entering main loop ===");
    LOG_INFO("Controls: WASDEQ=Move  LMB-drag=Rotate  Scroll=Zoom  DblClick=Focus");
    LOG_INFO("          -/= Depth  Space=Reset  M=Auto-Orbit  Ctrl+Shift+3=2D/3D  H=Hands");
    LOG_INFO("          Ctrl+O=Library  Ctrl+T=See-through  Tab=Info  F1/?=Shortcuts  F11=Fullscreen  ESC=Quit");
    LOG_INFO("");

    // --vh seeds the fallback: with a URL src there is no scene yet, so this is
    // the value the first frames actually render at.
    g_inputState.viewParams.virtualDisplayHeight =
        g_vhPinned.load(std::memory_order_relaxed) ? g_vhPinnedValue.load(std::memory_order_relaxed)
                                                   : kFallbackVirtualDisplayHeightM;
    g_inputState.renderingModeCount = xr.renderingModeCount;
    // ADOPT the runtime's active rendering mode instead of forcing mode 1.
    //
    // This used to set 1 unconditionally, so the first frame's dispatch fired
    // xrRequestDisplayRenderingModeDXR(1) and OVERRODE whatever the display was
    // already in. Measured on the Windows box: a panel in Quad logged
    // `Rendering mode changed 4 -> 1` a moment after startup, so an unpinned
    // 4-view mode was unreachable from outside the process (only an explicit
    // SIM_DISPLAY_FORCE_MODE=4 got through, because that pin re-asserts itself).
    // The runtime already names the live mode
    // (XrDisplayRenderingModeInfoDXR::isActive, XR_DXR_display_info v13) and
    // CreateSession read it into xr.currentModeIndex — take that.
    //
    // Gated on the active mode being 3D: a display commonly reports its 2D mode
    // active at startup (it stays 2D until something asks for 3D), and adopting
    // that verbatim would open this 3D demo in mono. Only then do we fall back
    // to the old default of mode 1, the first 3D mode. The main loop's dispatch
    // re-asserts whichever index lands here (a no-op re-request when it is
    // already active, and it keeps the mode-switch ramp's from-mode in sync);
    // the runtime event keeps xr.currentModeIndex current from there on.
    const bool activeModeIs3D =
        xr.currentModeIndex < xr.renderingModeCount &&
        xr.renderingModeDisplay3D[xr.currentModeIndex];
    g_inputState.absoluteRenderingModeRequested =
        activeModeIs3D ? (int)xr.currentModeIndex : 1;
    // One-shot, so a log from the box proves which branch ran. There is no
    // SIM_DISPLAY_OUTPUT map on this leg — the env var is read by the runtime's
    // sim_display plug-in, and adoption is how it reaches the app.
    LOG_INFO("Startup rendering mode: %d (%s)",
             g_inputState.absoluteRenderingModeRequested,
             !g_runtimeNamedActiveMode
                 ? "app default; the runtime named no active mode"
                 : (activeModeIs3D ? "adopted from runtime"
                                   : "app default; the runtime's active mode is 2D"));

    // `--mode=` overrides the adoption. An explicit per-launch request is the
    // most definite statement of intent there is — more so than what the panel
    // happened to boot into — and it is what makes a rest view reproducible
    // from a script (mode 0 is the 2D passthrough, so a capture of it is one
    // view rather than a composite the DP has already mixed). An index the
    // runtime does not advertise is dropped by the shared sequencer, not
    // clamped.
    if (g_rigFlags.hasMode && g_rigFlags.mode >= 0) {
        g_inputState.absoluteRenderingModeRequested = (int32_t)g_rigFlags.mode;
        LOG_INFO("Startup rendering mode: %d (--mode; runtime advertises %u)",
                 g_rigFlags.mode, xr.renderingModeCount);
    }
    g_inputState.hudVisible = false;     // hidden by default; toggle with Tab
    g_inputState.animateEnabled = true;  // auto-orbit always on after 10 s idle
    {
        using namespace std::chrono;
        g_inputState.lastInputTimeSec = (double)duration_cast<microseconds>(
            high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
    }

    // The Library (non-fatal: without it Open is the system dialog). Made on its first
    // show, at the window's size, on the render thread; lists on its own thread. While
    // it is hidden the same HUD draws the viewer chrome (BuildViewerState).
    // DXR_GS_BROWSER=0 turns both off; =open shows the Library at start, =scene never.
    {
        char browserEnv[16] = {};
        GetEnvironmentVariableA("DXR_GS_BROWSER", browserEnv, (DWORD)sizeof(browserEnv));
        if (browserEnv[0] == '0') {
            LOG_INFO("Library off (DXR_GS_BROWSER=0)");
        } else {
            char exePath[MAX_PATH] = {0};
            std::string exeDir;
            if (GetModuleFileNameA(nullptr, exePath, MAX_PATH)) {
                char* slash = strrchr(exePath, '\\');
                if (slash) { *slash = '\0'; exeDir = exePath; }
            }
            g_places.Init(exeDir);  // the samples (and thumbs\) sit beside the exe
            g_depthMemory.load(g_places.Dir());
            gsbrowser::HudInit bi;
            bi.session = xr.session;
            bi.instance = vkInstance;
            bi.physical_device = physDevice;
            bi.device = vkDevice;
            bi.queue = graphicsQueue;
            bi.queue_family = queueFamilyIndex;
            bi.io = std::make_shared<gsbrowser::FileSplatIo>();
            bi.catalog = [](std::vector<gsbrowser::SplatEntry>& e, std::vector<dxr::browser::Source>& src) {
                g_places.List(e, src);
            };
            bi.async = true;
            bi.places = &g_places;
            // The Library is the home screen: a standalone launch that named no scene
            // (no path, no --src) opens on it, with the bundled sample loaded behind it
            // so Back shows a scene at once. An undock launch (--rect) never does.
            const bool namedScene = g_launch.srcKind != dxr::LaunchSrcKind::None ||
                                    !g_launch.positionalPath.empty() || g_launch.hasRect;
            const bool home = browserEnv[0] != '\0'
                                  ? strcmp(browserEnv, "open") == 0
                                  : IsStandaloneSession(&xr) && !namedScene;
            if (gsbrowser::hud_init(bi) && home) gsbrowser::request_show();
        }
    }

    std::thread renderThread(RenderThreadFunc, hwnd, &xr, vkDevice, graphicsQueue,
        queueFamilyIndex, vkInstance, physDevice,
        &swapchainVkImages,
        hudOk ? &hudRenderer : nullptr, hudWidth, hudHeight,
        hudStagingBuffer, hudStagingMapped, hudCmdPool,
        hudOk ? &hudSwapImages : nullptr,
        (VkCommandPool)VK_NULL_HANDLE, (std::vector<XrSwapchainImageVulkanKHR>*)nullptr,
        (uint32_t)0, (uint32_t)0);

    // --src=<url>: start the download now that the render thread (and with it
    // the toast) is alive, so progress is visible from the first byte.
    if (g_launch.srcKind == dxr::LaunchSrcKind::Url) {
        StartUrlFetch(hwnd, g_launch.src, g_launch.maxBytes, g_launch.noCache);
    }

    MSG msg = {};
    while (GetMessage(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    g_running.store(false);
    LOG_INFO("Main thread: waiting for render thread...");
    renderThread.join();
    gsbrowser::hud_destroy();  // its swapchain and Vulkan objects, while the session and device live
    g_thumb.shutdown();        // finishes a pending write; its Vulkan objects, while the device lives
    LOG_INFO("Main thread: render thread joined");

    LOG_INFO("");
    LOG_INFO("=== Shutting down ===");

    g_gsRenderer.cleanup();

    if (hudCmdPool != VK_NULL_HANDLE) vkDestroyCommandPool(vkDevice, hudCmdPool, nullptr);
    if (hudStagingBuffer != VK_NULL_HANDLE) {
        vkUnmapMemory(vkDevice, hudStagingMemory);
        vkDestroyBuffer(vkDevice, hudStagingBuffer, nullptr);
    }
    if (hudStagingMemory != VK_NULL_HANDLE) vkFreeMemory(vkDevice, hudStagingMemory, nullptr);
    if (hudOk) CleanupHudRenderer(hudRenderer);

    // Toast layer — destroy the swapchain before CleanupOpenXR tears the
    // session down under it.
    if (g_toastReady) CleanupHudRenderer(g_toastHud);
    if (g_toastSwapchain.swapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(g_toastSwapchain.swapchain);
        g_toastSwapchain.swapchain = XR_NULL_HANDLE;
        g_hasToastSwapchain = false;
    }

    g_handOverlay.destroy();        // GPU objects before the device
    g_handTracking.destroy();       // trackers before the session
    g_xr = nullptr;
    CleanupOpenXR(xr);
    vkDestroyDevice(vkDevice, nullptr);
    vkDestroyInstance(vkInstance, nullptr);

    DestroyWindow(hwnd);
    UnregisterClass(WINDOW_CLASS, hInstance);

    // Released last: while this handle is open we are THE instance, and a
    // second launch forwards to us instead of opening a rival window.
    if (g_singleInstanceMutex) {
        CloseHandle(g_singleInstanceMutex);
        g_singleInstanceMutex = nullptr;
    }

    LOG_INFO("Application shutdown complete");
    ShutdownLogging();

    // A parse still running on the loader's worker: end without static destructors.
    if (!g_loaderEnded.load()) GsQuitWithoutWaiting(0);
    return 0;
}
