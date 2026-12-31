// Copyright 2025, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  macOS Vulkan OpenXR 3D Gaussian Splatting with external window binding
 *
 * Renders 3DGS scenes on tracked 3D displays via OpenXR.
 * Based on cube_handle_vk_macos with the cube/grid renderer replaced by
 * a 3DGS.cpp compute pipeline.  Features a "Load Scene" button overlay.
 *
 * Features:
 * - App creates and owns the NSWindow (XR_DXR_cocoa_window_binding)
 * - Mouse drag camera, WASD/QE movement, scroll zoom
 * - XR_DXR_display_info: Kooima projection, display metrics
 * - Control+Shift+3 toggles 2D/3D (Control+Shift+2 / 1 = 2D / 3D) via
 *   xrRequestDisplayRenderingModeDXR; 0-4 pick a mode directly
 * - 0-3 keys select rendering mode directly
 * - Ctrl+O or button click: NSOpenPanel to load .ply/.spz/.sog scenes
 * - Tab: toggle HUD overlay, Space: reset camera, ESC: quit
 */

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <vulkan/vulkan.h>

#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_DXR_cocoa_window_binding.h>
#include <openxr/XR_DXR_display_info.h>
#include <openxr/XR_DXR_atlas_capture.h>
#include <openxr/XR_DXR_mcp_tools.h>
#include <openxr/XR_DXR_view_rig.h>
#include "dxr_worst_case.h"    // XrDisplayRenderingWorstCaseDXR sizing + v27 table-changed event (ADR-066)
#include "dxr_view_config.h"   // DxrSelectViewConfigType + DxrAliasInactiveViews (displayxr::rules; runtime#1486, ADR-041)

#include <atomic>
#include <cctype>
#include <cstdarg>
#include <memory>
#include <sstream>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <array>
#include <chrono>
#include <utility>
#include <vector>

#include <dlfcn.h>
#include <mach-o/dyld.h>

#include <unistd.h>
#include <libgen.h>
#include <sys/stat.h>

#include "view_params.h"
#include "mode_switch.h" // dxr::ModeSwitch — smooth 2D<->3D disparity ramp (inline on macOS)
#include "display3d_view.h"
#include "camera3d_view.h"
#include "gs_renderer_select.h"   // GsActiveRenderer = graphics on Apple Silicon (default)
#include "gs_scene_loader.h"
#include "gs_load_queue.h"        // GsLoadQueue — scenes load on a worker; the upload is spread over frames
#include "gs_camera_rig.h"       // GsCameraRig / GsRigFlags — the photo-lifted rig
#include <openxr/XR_DXR_view_rig.h>
#include "gs_viewpoints.h"       // extras.displayxr.views: stepping + the move between views
#include "gs_orbit_motion.h"     // OrbitPitchRange: how far the orbit may tilt
#include "gs_rest_anchor.h"      // the rig's rest anchor, relative to the canvas (#162)
#include "gs_scene_fit.h"        // the shared, depth-aware display-rig fit
#include "color_policy.h"        // dxr::DisplayReferredToSceneLinear — the sRGB EOTF the placeholder clear needs
#include "launch_args.h"         // dxr::ParseLaunchArgs — the shared --key=value grammar
#include "atlas_capture.h"
#include "auto_fit.h"             // dxr::AutoFitVHeight / FitTransition (shared width-aware framing)
#include "auto_fit_canvas.h"      // dxr::AutoFitCanvas — the runtime-resolved viewport
#include "gs_cursor_depth.h"      // depth-aware cursor (XR_DXR_cursor_depth): runtime-drawn, splat ray cast
#include "gs_depth_memory.h"     // the 3D depth kept between runs
#include "desktop_places.h"       // gsbrowser::DesktopPlaces / FileSplatIo — samples, recents, folders
#include "library_cache.h"        // dxr::library::TrimThumbnailCache — the thumbnail cache's limit
#include "gs_thumbnail.h"         // GsThumbnailMaker — the Library's picture of a user scene
#include "browser_hud.h"          // gsbrowser:: — the Library + the viewer chrome (displayxr::ui), one HUD layer
#include "sample_splats.h"        // gsbrowser::SampleOpenYawRad — a sample's opening turn
#include "gs_capture_info.h"      // a photo-lifted scene's capture camera, for the Info panel
#include "splat_safe_area.h"      // gsdemo::SafeArea — the display-rig fit runs clear of the chrome
#include "tile_clamp.h"       // gsdemo::ClampTileToAtlas: a window larger than the display
#include "mode_keys.h"            // dxr::ResolveModeKey — Control+Shift+3 / +2 / +1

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
// Input state
// ============================================================================

struct AppInputState {
    float yaw = 0.0f;
    float pitch = 0.0f;
    bool keyW = false, keyA = false, keyS = false, keyD = false;
    bool keyE = false, keyQ = false;
    float cameraPosX = 0.0f, cameraPosY = 0.0f, cameraPosZ = 0.0f;
    bool resetViewRequested = false;
    ViewParams viewParams;
    bool hudVisible = false;  // Hidden by default; toggle with Tab.
    bool cameraMode = false;
    float nominalViewerZ = 0.5f;
    bool loadRequested = false;
    bool teleportRequested = false;
    float teleportMouseX = 0.0f, teleportMouseY = 0.0f; // logical points

    // Smooth display-pose transition (double-click focus)
    bool transitioning = false;
    XrPosef transitionFrom = {{0,0,0,1}, {0,0,0}};
    XrPosef transitionTo   = {{0,0,0,1}, {0,0,0}};
    float transitionT = 0.0f;
    float transitionDuration = 0.45f;

    // Auto-orbit (turntable) mode
    bool animateEnabled = true;  // Always on; auto-orbit kicks in after 10 s idle.
    double lastInputTimeSec = 0.0;
    bool animationActive = false;
    bool animateToggleRequested = false;     // set by UI button

    // Drag-and-drop / pending file load
    std::string pendingLoadPath;

    // 'I' key: capture the rendered atlas region (cols × rows × renderW × renderH)
    // of the swapchain to <scene>_<cols>x<rows>.png in the working directory.
    // Skipped for 1×1 (mono) layouts. Useful for grabbing the SBS image
    // intended for shell launcher icons / 3D thumbnails.
    bool captureAtlasRequested = false;

    // Unified rendering mode (V key cycles, 0-8 keys select directly)
    uint32_t currentRenderingMode = 1;   // Default: mode 1 (first 3D mode)
    uint32_t renderingModeCount = 0;     // Set from xrEnumerateDisplayRenderingModesDXR
    bool renderingModeChangeRequested = false;
};

// Fallback virtual-display height in meters when no scene is loaded
// (or auto-fit fails). On scene load we replace this with a robust
// percentile-based extent — see ApplyAutoFitForLoadedScene().
static constexpr float kDefaultVirtualDisplayHeightM = 1.5f;

// Fill fraction handed to dxr::AutoFitVHeight. The shared rule's default is
// 0.80 (asset spans 80% of the viewport on its binding axis), but
// getMainObjectBounds already bakes a 1.10x comfort margin into all three
// extent axes, so the extents we pass are 1.10x the true object size. Pass
// 0.88 = 0.80 x 1.10 to cancel that and net an 80% cap of the TRUE object.
// (Do not "fix" this by unbaking the comfort in getMainObjectBounds — that
// multiplier differs single-object vs scene and is shared with other legs.)
static constexpr float kAutoFitFill = 0.88f;

// Cached auto-fit result for the currently loaded scene. Reused by Reset
// so 'Space' returns to the framed pose rather than world origin.
static float g_fitCenter[3] = {0.0f, 0.0f, 0.0f};
static float g_fitVHeight   = kDefaultVirtualDisplayHeightM;
static float g_fitYaw       = 0.0f;
static float g_fitPitch     = 0.0f;   //!< a display-rig viewpoint's pitch (0: the opening view)
static bool  g_fitValid     = false;
//! A display rig placed on a stored viewpoint (GsDisplayRigPlacement): its size
//! is the pose's, so a refit (resize, safe-area change) keeps it.
static bool  g_viewPlaced   = false;
//! The scene bounds' centre from the load fit: where a display-rig view with no
//! focus looks (GsDisplayRigPlacement).
static float g_boundsCenter[3] = {0.0f, 0.0f, 0.0f};
static bool  g_boundsCenterValid = false;
static float g_viewPlacedVH = 0.0f;

// Refit state (displayxr-common common/auto_fit_canvas.h). vHeight is a
// function of (content, viewport): the CONTENT half is cached here so a
// viewport change re-derives the base without re-measuring the splats.
static float g_fitExtentW = 0.0f;
static float g_fitExtentH = 0.0f;
static float g_fitAspect  = 0.0f;          //!< viewport the current base was derived for
static dxr::AutoFitCanvas g_autoFitCanvas; //!< runtime-resolved canvas, published post-locate
static dxr::FitTransition g_fitTransition;

// ============================================================================
// Globals
// ============================================================================

static volatile bool g_running = true;
static NSWindow *g_window = nil;
static NSView *g_metalView = nil;
static AppInputState g_input;
// Smooth 2D<->3D disparity ramp, driven inline (macOS app-owned mode model).
// g_msLastMode tracks the runtime-confirmed mode (synced on fire + event) so the
// sequencer knows the ramp direction.
static dxr::ModeSwitch g_modeSwitch;
static bool g_modeSwitchConfigured = false;
static uint32_t g_msLastMode = 1; // matches g_input.currentRenderingMode default
static const float CAMERA_HALF_TAN_VFOV = 0.32491969623f;

// ── The two rigs (see 3dgs_common/gs_camera_rig.h) ──────────────────────────
// Display rig (everything above): auto-fit the AABB to the virtual display and
// orbit the display around the subject. Camera rig: frame a photo-lifted scene
// through the camera it was predicted from. The rig is chosen per SCENE — a
// `camera` block in a SOG meta.json means camera rig, its absence means display
// rig — and `--rig=` overrides. g_cameraRigActive is the single live flag; when
// it is false every path below behaves exactly as it did before.
static dxr::LaunchArgs g_launch;        //!< shared flags (--src/--vh/--pose/...)
static GsRigFlags      g_rigFlags;      //!< rig flags (--rig/--fx/--size/...)
static GsCameraRig     g_camRig;        //!< resolved camera rig, valid while active
static bool            g_cameraRigActive = false;
static bool            g_photoScene = false;  // a photo scene (GsIsPhotoScene): no turntable on either rig
static bool            g_roamActive = false;  //!< ... and it is a walk (gs_roam.h)
//! How far the orbit may tilt, for a leg limit of `limit` radians: a scene that stands on a
//! ground is not seen from below on the display rig (gs_roam.h GsSceneHasGround). The
//! camera rig, a walk's look included, keeps the limit both ways.
static bool g_orbitGround = false;  //!< the framed display-rig scene stands on a ground
static gsorbit::PitchRange OrbitPitch(float limit) {
    if (g_cameraRigActive) return gsorbit::OrbitPitchRange(limit, false, 0.0f);
    return gsorbit::OrbitPitchRange(limit, g_orbitGround, g_fitPitch);
}

// Stored viewpoints (extras.displayxr.views; 3dgs_common/gs_viewpoints.h).
static GsViewpoints g_views;
static void GoToView(int target, const char* why);
static void PrintViewEntry();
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
// panel's axis (10 cm above the centre on a seated panel), and the window need
// not be centred on the panel. The rig faithfully renders that: at rest, with
// nothing tracked, it puts the eye off the declared camera and shears the
// window to match. For a head-tracked scene that is exactly right; for a PHOTO
// it is not — the rest view has to BE the photograph.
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
// while the head is tracked. Math: 3dgs_common/gs_rest_anchor.h, shared with
// windows/main.cpp and linux/main.cpp. Render-thread only.
static bool  g_camRigRestSampled = false;           //!< the two gains below were measured
static float g_camRigRestEyeXY[2] = {0.0f, 0.0f};   //!< display-space x,y of the untracked eye centroid
static bool  g_camRigRestEyeKnown = false;          //!< an untracked centroid was seen (else: nominal viewer)
static float g_camRigRestOffC[2]  = {0.0f, 0.0f};   //!< rest eye minus the CURRENT canvas centre, metres
static float g_roamGrow = 1.0f;                     //!< wheel, consumed by the next frame (RoamStep)
static bool  g_camRigRestOffValid = false;          //!< the canvas rect is known, so the offset is
static float g_camRigRestPoseGain = 1.0f;           //!< rig eye displacement per metre of that offset
static float g_camRigRestTanGain  = 0.0f;           //!< rig frustum-centre tangent per metre of that offset

// ── The focus, and how it moves ─────────────────────────────────────────────
//
// One point does three jobs (orbit centre, pivot plane, convergence), so there
// is one target and one easing. `g_focusRest` is where the waterfall put it —
// what Space returns to — and `g_focusTarget` is where a double-click sent it.
// The live value is g_camRig.focusLocal, eased toward the target so a
// convergence change is a glide rather than a jump; a jump in convergence is
// felt as the whole scene lurching in depth.
//
// 0.18 per frame is the gallery's `EASE`: the same constant the web tier uses
// for exactly this, so a user moving between the two does not meet two
// different feels.
static constexpr float kFocusEase = 0.18f;
// Defined with the rest of this file's quaternion math, further down.
static void quat_rotate_vec3(XrQuaternionf q, float vx, float vy, float vz,
                             float* ox, float* oy, float* oz);
static float g_focusRest[3]   = {0.0f, 0.0f, -kGsFallbackPivotM};
static float g_focusTarget[3] = {0.0f, 0.0f, -kGsFallbackPivotM};
static bool  g_focusEasing    = false;

//! Ease the live focus toward the target, once per frame. Returns true while
//! still moving. Settles hard at 1 mm so it cannot creep forever.
static bool StepFocusEase() {
    if (!g_cameraRigActive || !g_camRig.valid) return false;
    float d[3];
    float mag = 0.0f;
    for (int i = 0; i < 3; i++) {
        d[i] = g_focusTarget[i] - g_camRig.focusLocal[i];
        mag += d[i] * d[i];
    }
    if (mag < 1.0e-6f) {                       // < 1 mm: land on it and stop
        if (g_focusEasing) {
            g_camRig.SetFocusLocal(g_focusTarget[0], g_focusTarget[1], g_focusTarget[2]);
            g_focusEasing = false;
        }
        return false;
    }
    g_camRig.SetFocusLocal(g_camRig.focusLocal[0] + d[0] * kFocusEase,
                           g_camRig.focusLocal[1] + d[1] * kFocusEase,
                           g_camRig.focusLocal[2] + d[2] * kFocusEase);
    g_focusEasing = true;
    return true;
}

//! Aim the focus at a point given in WORLD space (what a pick returns),
//! converting into the rest camera's frame on the way.
static void SetFocusTargetWorld(float wx, float wy, float wz, const char* why) {
    if (!g_cameraRigActive || !g_camRig.valid) return;
    // rest^-1 * world. The rest rotation is identity for every lift shipping
    // today, but a block may carry one and the focus must land in the same
    // frame focusLocal is expressed in.
    const XrQuaternionf inv = {-g_camRig.restRotation[0], -g_camRig.restRotation[1],
                               -g_camRig.restRotation[2],  g_camRig.restRotation[3]};
    float lx, ly, lz;
    quat_rotate_vec3(inv, wx - g_camRig.restPosition[0], wy - g_camRig.restPosition[1],
                     wz - g_camRig.restPosition[2], &lx, &ly, &lz);
    if (!(-lz > kGsPivotMinM)) {
        LOG_WARN("Focus target rejected (%s): %.3f m is not in front of the camera", why, -lz);
        return;
    }
    g_focusTarget[0] = lx; g_focusTarget[1] = ly; g_focusTarget[2] = lz;
    g_focusEasing = true;
    LOG_INFO("Focus -> (%.3f, %.3f, %.3f), pivot %.3f m [%s]", lx, ly, lz, -lz, why);
}

typedef void (*PFN_sim_display_set_output_mode)(int mode);
static PFN_sim_display_set_output_mode g_pfnSetOutputMode = nullptr;

static bool g_fullscreen = false;
static NSRect g_savedWindowFrame = {};
static NSUInteger g_savedWindowStyle = 0;

// Transparent-background toggle (Ctrl+T). Flips the renderer between opaque
// clear (alpha=1) and premultiplied alpha = 1 - T (desktop see-through), and
// in transparent mode clamps the far plane to the ZDP (foreground-only).
// Render-side only: the session-level transparentBackgroundEnabled flag is set
// permanently at session create and cannot be toggled at runtime. A plain bool
// is fine — macOS pumps events and renders on the same main thread.
static bool g_transparentBg = false;
static bool g_viewProbeCapture = false;  // DXR_GS_VIEW_PROBE "cap" (a test aid)
// --opaque / DXR_GS_OPAQUE=1: an opaque window + layer and NO transparent-bg
// session flag, so the scene sits on black instead of compositing the desktop
// through it. For eyeballing framing and for screenshots; default off.
static bool g_forceOpaque = false;

// 3DGS state
static GsActiveRenderer g_gsRenderer;
static std::string g_loadedFileName;
// Render quality (gs_render_quality.h): R cycles it, the render loop hands it
// to the renderer every frame. Remembered per user.
static std::atomic<int> g_renderQuality{(int)GsRenderQuality::Full};
static GsRenderQualityCycler g_qualityCycler;  // DXR_GS_QUALITY_CYCLE_S (A/B aid)

static double g_avgFrameTime = 0.0;
static uint64_t g_frameCount = 0;
static float g_hudUpdateTimer = 0.0f;
static uint32_t g_renderW = 0, g_renderH = 0;
static uint32_t g_windowW = 0, g_windowH = 0;

// Atlas capture helpers (filename / Pictures dir / flash overlay / Vulkan
// readback) live in test_apps/common/atlas_capture* — see dxr_capture::*.

// ============================================================================
// Inline math — column-major float[16] matrices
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
            for (int k = 0; k < 4; k++) {
                sum += a[k * 4 + row] * b[col * 4 + k];
            }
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

// Display-local eye distance for the ZDP-anchored clip (#396 W7 consume path):
// z of (rigPose^-1 * eyeWorld). Equals the old eye_display.z (display-space eye
// Z) that display3d resolved, so near = ez - vH / far = ez + far_offset stays
// identical. Degenerates to pose.position.z at identity rig pose. fov is
// clip-independent, so this is all the app keeps of the old per-eye math.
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
// Forward decls for top-bar UI helpers (defined after CreateMacOSWindow)
// ============================================================================

struct AppXrSession;
static void ApplyAutoFitForLoadedScene();
static void ApplyRigForLoadedScene();
// Defined with the fit, below; RefitForViewport runs the same three modes and
// is declared earlier in the file.
static const GsFitBounds& ActiveFitBounds();
static GsFitFrameResult RunFit(const GsFitBounds& bounds,
                               float viewportW, float viewportH,
                               float yaw, float pitch);
static const char* FitModeName();

// ============================================================================
// Input timestamp helper
// ============================================================================

static double NowSec(void) {
    return (double)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::high_resolution_clock::now().time_since_epoch()).count() * 1e-6;
}

static void MarkUserInput(AppInputState& input) {
    input.lastInputTimeSec = NowSec();
    input.animationActive = false;
}

// Extract yaw/pitch from a quaternion (XYZ order, matches quat_from_yaw_pitch).
// Only used after a smooth pose transition completes so subsequent drag rotation
// feels natural. Ambiguous near the poles — acceptable for this demo.
static void yaw_pitch_from_quat(XrQuaternionf q, float* yaw, float* pitch) {
    // Forward vector in local is (0, 0, -1); rotate it by q to get world forward.
    float fx = 2.0f * (q.x * q.z + q.y * q.w) * -1.0f + 0.0f;
    // Reuse the cross-product form for clarity.
    float vx = 0, vy = 0, vz = -1.0f;
    float tx = 2.0f * (q.y * vz - q.z * vy);
    float ty = 2.0f * (q.z * vx - q.x * vz);
    float tz = 2.0f * (q.x * vy - q.y * vx);
    float fwdX = vx + q.w * tx + (q.y * tz - q.z * ty);
    float fwdY = vy + q.w * ty + (q.z * tx - q.x * tz);
    float fwdZ = vz + q.w * tz + (q.x * ty - q.y * tx);
    (void)fx;
    // quat_from_yaw_pitch(y,p) rotates (0,0,-1) to (-cos(p)sin(y), sin(p), -cos(p)cos(y)).
    // Inverting:  p = asin(fwdY),  y = atan2(-fwdX, -fwdZ).
    *yaw = atan2f(-fwdX, -fwdZ);
    float clampedY = fwdY;
    if (clampedY > 1.0f) clampedY = 1.0f;
    if (clampedY < -1.0f) clampedY = -1.0f;
    *pitch = asinf(clampedY);
}

// ============================================================================
// Camera movement (ported from common/input_handler)
// ============================================================================

static GsDepthMemory g_depthMemory;  // the 3D depth between runs

static void UpdateCameraMovement(AppInputState& input, float dt, float displayHeightM) {
    if (input.resetViewRequested && g_cameraRigActive && g_camRig.valid) {
        // The camera rig's rest pose is the capture camera, and there is
        // nothing else to return to: no fit, no zoom, no turntable. Absolute,
        // like the display rig's reset, so repeated presses cannot drift.
        input.yaw = 0.0f;
        input.pitch = 0.0f;
        input.cameraPosX = g_camRig.restPosition[0];
        input.cameraPosY = g_camRig.restPosition[1];
        input.cameraPosZ = g_camRig.restPosition[2];
        // The focus goes back to whatever the waterfall chose, EASED rather
        // than snapped: convergence is depth, and a jump in it reads as the
        // whole scene lurching toward or away from the viewer.
        for (int i = 0; i < 3; i++) g_focusTarget[i] = g_focusRest[i];
        g_focusEasing = true;
        const ViewParams before = input.viewParams;
        input.viewParams = ViewParams();
        g_depthMemory.afterReset(input.viewParams, before);  // a setting, not part of the view
        input.viewParams.scaleFactor = 1.0f;
        input.resetViewRequested = false;
        input.transitioning = false;
        input.animationActive = false;
        input.lastInputTimeSec = NowSec();
        return;
    }
    if (input.resetViewRequested) {
        input.pitch = g_fitValid ? g_fitPitch : 0.0f;
        const ViewParams before = input.viewParams;
        input.viewParams = ViewParams();
        g_depthMemory.afterReset(input.viewParams, before);  // a setting, not part of the view
        if (g_fitValid) {
            input.cameraPosX = g_fitCenter[0];
            input.cameraPosY = g_fitCenter[1];
            input.cameraPosZ = g_fitCenter[2];
            input.yaw = g_fitYaw;
            input.viewParams.virtualDisplayHeight = g_fitVHeight;
        } else {
            input.cameraPosX = input.cameraPosY = input.cameraPosZ = 0;
            input.yaw = 0;
            input.viewParams.virtualDisplayHeight = kDefaultVirtualDisplayHeightM;
        }
        input.resetViewRequested = false;
        input.transitioning = false;
        // Auto-orbit always on; resetting just resets the idle timer below.
        input.animationActive = false;
        input.lastInputTimeSec = NowSec();
        return;
    }

    // Smooth pose transition (double-click focus). Overrides WASD while active.
    if (input.transitioning) {
        input.transitionT += dt;
        float u = input.transitionT / input.transitionDuration;
        if (u >= 1.0f) u = 1.0f;
        // Ease-out cubic
        float invU = 1.0f - u;
        float eased = 1.0f - invU * invU * invU;
        XrPosef cur;
        display3d_pose_slerp(&input.transitionFrom, &input.transitionTo, eased, &cur);
        input.cameraPosX = cur.position.x;
        input.cameraPosY = cur.position.y;
        input.cameraPosZ = cur.position.z;
        float yaw, pitch;
        yaw_pitch_from_quat(cur.orientation, &yaw, &pitch);
        input.yaw = yaw;
        input.pitch = pitch;
        if (u >= 1.0f) input.transitioning = false;
        return;
    }

    float speed = 0.15f;
    if (displayHeightM > 0.0f) speed *= displayHeightM / 0.1f;

    // Build orientation quaternion and derive basis vectors
    XrQuaternionf ori;
    quat_from_yaw_pitch(input.yaw, input.pitch, &ori);

    float fwdX, fwdY, fwdZ, rtX, rtY, rtZ, upX, upY, upZ;
    quat_rotate_vec3(ori, 0, 0, -1, &fwdX, &fwdY, &fwdZ);
    quat_rotate_vec3(ori, 1, 0, 0, &rtX, &rtY, &rtZ);
    quat_rotate_vec3(ori, 0, 1, 0, &upX, &upY, &upZ);

    float d = speed * dt;
    if (input.keyW) { input.cameraPosX += fwdX*d; input.cameraPosY += fwdY*d; input.cameraPosZ += fwdZ*d; }
    if (input.keyS) { input.cameraPosX -= fwdX*d; input.cameraPosY -= fwdY*d; input.cameraPosZ -= fwdZ*d; }
    if (input.keyD) { input.cameraPosX += rtX*d;  input.cameraPosY += rtY*d;  input.cameraPosZ += rtZ*d; }
    if (input.keyA) { input.cameraPosX -= rtX*d;  input.cameraPosY -= rtY*d;  input.cameraPosZ -= rtZ*d; }
    if (input.keyE) { input.cameraPosX += upX*d;  input.cameraPosY += upY*d;  input.cameraPosZ += upZ*d; }
    if (input.keyQ) { input.cameraPosX -= upX*d;  input.cameraPosY -= upY*d;  input.cameraPosZ -= upZ*d; }

    // Auto-orbit: if enabled and user has been idle > 10s, slowly yaw the display.
    // Held in transparent mode (Ctrl+T): the scene is punched through onto the
    // user's desktop as a floating object, and a floating object that spins by
    // itself reads as a glitch rather than as an idle screensaver. Holding the
    // idle clock at "now" (rather than just skipping the yaw) restarts the 10 s
    // countdown when the user goes back to opaque, so the turntable doesn't snap
    // on the instant they hit Ctrl+T again. There is no workspace shell on
    // macOS, so — unlike the Windows arm — every session is standalone here.
    // DXR_GS_NOORBIT pins the pose for a timing run: the turntable changes every
    // splat's projected screen AREA, which is the dominant cost term, so with it
    // on no two GS_TS samples measure the same workload.
    static const bool kNoOrbit = (getenv("DXR_GS_NOORBIT") != nullptr);
    // Held too while the scene is hidden for a load (gs_load_wait.h).
    if (kNoOrbit || g_transparentBg || g_gsRenderer.sceneHidden()) {
        input.animationActive = false;
        input.lastInputTimeSec = NowSec();
    } else {
        double idleFor = NowSec() - input.lastInputTimeSec;
        // Never on the camera rig: a photo-lifted cloud has no support more
        // than ~15 deg off the capture axis, so a turntable shows floaters.
        input.animationActive =
            (input.animateEnabled && !g_cameraRigActive && !g_photoScene && idleFor > 10.0);
        if (input.animationActive) {
            float rate = 6.2831853f / 20.0f; // one revolution per 20 seconds
            input.yaw += rate * dt;
        }
    }
}

// ============================================================================
// Viewer chrome (displayxr::ui, drawn by 3dgs_common/browser/browser_hud.cpp)
// ============================================================================
// The top bar, the dock, More, the shortcuts sheet, the info panel (Tab) and the
// toast are one ImGui HUD layer submitted with the frame, at the screen plane -- no
// AppKit views over the CAMetalLayer (they made WindowServer composite the Metal
// layer, which can resample the weave). The old centre reticle went with them.
static std::vector<std::string> g_infoLines;  // the info panel (Tab), rebuilt twice a second
static bool g_chromeCapture = false;          // a left press started on the chrome: it owns the drag
static void ShowToast(const char *fmt, ...);   // below: the chrome draws it

// ── The Library (3dgs_common/browser/) ─────────────────────────────────────
// Standalone (no workspace controller), Ctrl+O and the Library button show it:
// Samples, Recent and the user's folders, with "Other files..." for the
// NSOpenPanel below. It is a full-window XR_DXR window-space layer over the scene
// (submitted last in EndFrame); while it shows, the panel is asked for its 2D mode
// and handed back its previous one on close, and the view's mouse and keys go to
// it instead of the orbit.
static gsbrowser::DesktopPlaces g_places;
// The Library's picture of a user scene, made the first time it opens (gs_thumbnail.h).
static GsThumbnailMaker g_thumb;
// Scenes load in the background (gs_load_queue.h): a wait animation takes the
// old scene's place until the new one is ready. Pumped between frames.
static GsLoadQueue g_loads;
static bool DeterministicLoadRequested();  // below
// Load `path` (a user's file, or the bundled sample) without stopping the frame loop.
// Once it is on screen: the title, the framing, Recent (`recent`) and the thumbnail, in
// the order a load always had. A failure keeps the old scene and calls `onFail`.
// Capture and probe runs load at once instead, as before.
static void StartSceneLoad(const std::string &path, bool recent, void (*onFail)(const std::string &)) {
    auto landed = [path, recent, onFail](bool ok, const std::string &why) {
        if (ok) {
            g_loadedFileName = GetPlyFilename(path);
            LOG_INFO("Scene loaded: %s (%s)", g_loadedFileName.c_str(), GetPlyFileSize(path).c_str());
            ApplyRigForLoadedScene();
            if (recent) gsbrowser::note_opened(path);  // the Library's Recent
        } else {
            LOG_ERROR("Failed to load scene: %s (%s)", path.c_str(), why.c_str());
            if (onFail) onFail(path);
        }
    };
    if (DeterministicLoadRequested()) {
        const bool ok = g_loads.LoadNow(g_gsRenderer, path);
        landed(ok, g_gsRenderer.lastLoadError());
        return;
    }
    g_loads.Load(g_gsRenderer, path, [landed](const GsLoadOutcome &o) { landed(o.ok, o.error); });
}
// The failure message of a load the user asked for: the old scene is back, and a file
// that cannot be opened does not stay in Recent.
static void ToastCouldNotOpen(const std::string &path) {
    ShowToast("Could not open %s", GetPlyFilename(path).c_str());
    gsbrowser::forget_recent(path);
    // The load had freed the old scene for room (gs_scene_prepare.h): back to the Library.
    if (!g_gsRenderer.hasScene()) gsbrowser::request_show();
}

// Window point (bottom-up, the view's) -> HUD pixels (top-down).
static bool BrowserPointFromView(NSView *view, NSPoint inWindow, float &x, float &y) {
    if (view == nil || view.window == nil) return false;
    const NSPoint p = [view convertPoint:inWindow fromView:nil];
    const NSSize sz = view.bounds.size;
    const CGFloat bs = view.window.backingScaleFactor > 0 ? view.window.backingScaleFactor : 1.0;
    x = (float)(p.x * bs);
    y = (float)((view.isFlipped ? p.y : sz.height - p.y) * bs);
    return p.x >= 0 && p.y >= 0 && p.x < sz.width && p.y < sz.height;
}

static void BrowserPointerFromEvent(NSView *view, NSEvent *event) {
    float x = 0, y = 0;
    BrowserPointFromView(view, [event locationInWindow], x, y);
    gsbrowser::pointer_move(x, y);
}

// "Add folder..." in the Library: an NSOpenPanel for a directory.
static void ChooseBrowserFolder() {
    @autoreleasepool {
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        [panel setCanChooseFiles:NO];
        [panel setCanChooseDirectories:YES];
        [panel setAllowsMultipleSelection:NO];
        [panel setTitle:@"Add a Folder of Scenes"];
        [panel setPrompt:@"Add Folder"];
        if ([panel runModal] == NSModalResponseOK) {
            NSURL *url = [[panel URLs] firstObject];
            if (url) gsbrowser::add_folder(std::string([[url path] UTF8String]));
        }
    }
}

static void OpenLoadDialog() {
    @autoreleasepool {
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        [panel setCanChooseFiles:YES];
        [panel setCanChooseDirectories:NO];
        [panel setAllowsMultipleSelection:NO];
        [panel setTitle:@"Load Gaussian Splatting Scene"];
        [panel setMessage:@"Select a .ply, .spz or .sog file containing 3D Gaussian splats"];

        if (@available(macOS 11.0, *)) {
            UTType *plyType = [UTType typeWithFilenameExtension:@"ply"];
            UTType *spzType = [UTType typeWithFilenameExtension:@"spz"];
            UTType *sogType = [UTType typeWithFilenameExtension:@"sog"];
            NSMutableArray<UTType *> *types = [NSMutableArray array];
            if (plyType) [types addObject:plyType];
            if (spzType) [types addObject:spzType];
            if (sogType) [types addObject:sogType];
            if (types.count > 0) {
                [panel setAllowedContentTypes:types];
            }
        }

        if ([panel runModal] == NSModalResponseOK) {
            NSURL *url = [[panel URLs] firstObject];
            if (url) {
                const char *path = [[url path] UTF8String];
                std::string pathStr(path);
                if (ValidateSceneFile(pathStr)) {
                    LOG_INFO("Loading 3DGS scene: %s", path);
                    // In the background; a failure says so in the toast (the old scene stays).
                    StartSceneLoad(pathStr, true, ToastCouldNotOpen);
                }
            }
        }
    }
}

// ============================================================================
// macOS Window + Metal Layer
// ============================================================================

@interface AppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end

@implementation AppDelegate
- (void)applicationDidFinishLaunching:(NSNotification *)n { (void)n; }
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)a { (void)a; return YES; }
- (void)windowWillClose:(NSNotification *)n { (void)n; g_running = false; }
@end

// The settings both a key and the chrome change, in one place each.
static void ToggleTransparentBg() {
    g_transparentBg = !g_transparentBg;
    LOG_INFO("Transparent background: %s (Ctrl+T)", g_transparentBg ? "ON" : "OFF");
    // No toast: see-through shows no UI; the chrome's chip says "Transparent off"
    // once back on the opaque side.
}

// 3D depth (- / =): edits steadyIpdFactor (the ModeSwitch ramp target) and seeds
// ipdFactor in lockstep for the idle/non-ramp render path. 10 % .. 100 %.
static void AdjustDepth(float delta) {
    float v = g_input.viewParams.steadyIpdFactor + delta;
    if (v < 0.1f) v = 0.1f;
    if (v > 1.0f) v = 1.0f;
    g_input.viewParams.steadyIpdFactor = v;
    g_input.viewParams.ipdFactor = v;
    g_input.viewParams.parallaxFactor = v;
}

@interface MetalView : NSView
@end

@implementation MetalView
- (CALayer*)makeBackingLayer {
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    // Non-opaque so transparent-bg mode (Ctrl+T) lets the desktop show
    // through alpha < 1 regions. The runtime's Metal compositor also sets
    // this when transparentBackgroundEnabled = XR_TRUE, but the demo owns
    // layer creation, so set it here too. Harmless when opaque (alpha = 1).
    layer.opaque = g_forceOpaque ? YES : NO;
    return layer;
}
- (BOOL)wantsLayer { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
// The Library's tiles and the chrome's buttons answer the click that also brings the
// window forward; the scene keeps AppKit's default (that click only activates).
- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    if (gsbrowser::showing()) return YES;
    float x = 0, y = 0;
    BrowserPointFromView(self, [event locationInWindow], x, y);
    return gsbrowser::chrome_hit(x, y) ? YES : NO;
}

- (void)mouseDown:(NSEvent *)event {
    gsbrowser::chrome_poke();
    if (gsbrowser::showing()) {
        BrowserPointerFromEvent(self, event);
        gsbrowser::pointer_button(0, true);
        return;
    }
    {
        // The viewer chrome: a press on it (or anywhere while a sheet is open) is the
        // chrome's, with its drag and release; never an orbit or a focus pick.
        float x = 0, y = 0;
        BrowserPointFromView(self, [event locationInWindow], x, y);
        if (gsbrowser::chrome_hit(x, y)) {
            g_chromeCapture = true;
            gsbrowser::pointer_move(x, y);
            gsbrowser::pointer_button(0, true);
            return;
        }
    }
    MarkUserInput(g_input);
    if ([event clickCount] >= 2) {
        NSPoint loc = [event locationInWindow];
        g_input.teleportRequested = true;
        g_input.teleportMouseX = (float)loc.x;
        g_input.teleportMouseY = (float)loc.y;
    }
    [super mouseDown:event];
}

- (void)mouseUp:(NSEvent *)event {
    if (gsbrowser::showing() || g_chromeCapture) {
        g_chromeCapture = false;
        BrowserPointerFromEvent(self, event);
        gsbrowser::pointer_button(0, false);
        return;
    }
    [super mouseUp:event];
}

- (void)mouseDragged:(NSEvent *)event {
    gsbrowser::chrome_poke();
    if (gsbrowser::showing() || g_chromeCapture) {
        BrowserPointerFromEvent(self, event);
        return;
    }
    MarkUserInput(g_input);
    if (g_cameraRigActive && g_camRig.valid && !g_roamActive) {
        // Camera rig: a drag turns the SCENE about the pivot, not the camera.
        // The camera and its window stay put — the eyes are the runtime's
        // (head-tracked) and displacing them would fight the tracker, and on a
        // flat panel an off-axis window shift reads as shear rather than
        // rotation. Turntable sign (the scene follows the finger) and the
        // comfort cone are GsOrbitFromDrag's; the gain is per canvas fraction,
        // so a full-width drag reaches the cap and no further.
        NSSize vb = [[g_window contentView] bounds].size;
        const float vw = (vb.width  > 1.0f) ? (float)vb.width  : 1.0f;
        const float vh = (vb.height > 1.0f) ? (float)vb.height : 1.0f;
        const GsOrbit d = GsOrbitFromDrag((float)[event deltaX] / vw,
                                          (float)[event deltaY] / vh);
        g_input.yaw   += d.yaw;
        g_input.pitch += d.pitch;
        g_camRig.ClampOrbit(g_input.yaw, g_input.pitch);
        return;
    }
    g_input.yaw -= (float)[event deltaX] * 0.005f;
    // pitch -= deltaY: since W7 (#396) gs_renderer flips Vulkan-Y at the
    // RASTER stage (ndc2Pix(-ndc.y) + cov2d off-diagonal negation), NOT by
    // reflecting the view matrix. A view-stage reflection would invert
    // rotational handedness (needing += here); the raster flip does not, so
    // we use the same -= convention as the cube_handle apps.
    g_input.pitch -= (float)[event deltaY] * 0.005f;
    g_input.pitch = OrbitPitch(1.5f).clamp(g_input.pitch);
}

- (void)scrollWheel:(NSEvent *)event {
    gsbrowser::chrome_poke();
    float sx = 0, sy = 0;
    BrowserPointFromView(self, [event locationInWindow], sx, sy);
    if (gsbrowser::showing() || gsbrowser::chrome_hit(sx, sy)) {
        // Wheel notches; a trackpad's precise deltas are points (about 90 a notch).
        const CGFloat dy = [event scrollingDeltaY];
        gsbrowser::pointer_wheel((float)([event hasPreciseScrollingDeltas] ? dy / 90.0 : dy));
        return;
    }
    MarkUserInput(g_input);
    float delta = (float)[event scrollingDeltaY] * 0.02f;
    if (g_roamActive) {
        g_roamGrow *= expf(-0.5f * delta);  // walking, the wheel changes how tall the user is
        return;
    }
    g_input.viewParams.scaleFactor += delta * 0.5f;
    if (g_input.viewParams.scaleFactor < 0.1f) g_input.viewParams.scaleFactor = 0.1f;
}

// The DisplayXR 2D/3D keys (displayxr-common mode_keys.h): Control+Shift+3 toggles,
// Control+Shift+2 = 2D, Control+Shift+1 = 3D. Matched on the PHYSICAL key ([event
// keyCode] is a kVK_* code: kVK_ANSI_1 is the top-row 1 on every layout). Control,
// never Command (Cmd+Shift+3 is the screenshot). Bare V no longer switches modes (it
// shows the chord in a toast, in keyDown); 0-4 stay the dev keys that reach each
// sim_display mode. Returns true for a chord.
static bool HandleModeKey(NSEvent *event) {
    const NSEventModifierFlags f = [event modifierFlags];
    dxr::ModeKeyEvent mk;
    mk.ctrl = (f & NSEventModifierFlagControl) != 0;
    mk.shift = (f & NSEventModifierFlagShift) != 0;
    mk.alt = (f & NSEventModifierFlagOption) != 0;
    mk.meta = (f & NSEventModifierFlagCommand) != 0;
    switch ([event keyCode]) {   // kVK_ANSI_1..3 (top row only)
        case 0x12: mk.digit = 1; break;
        case 0x13: mk.digit = 2; break;
        case 0x14: mk.digit = 3; break;
        default: return false;
    }
    if ([event isARepeat]) return mk.ctrl && mk.shift;  // a held chord does nothing, nor falls through
    switch (dxr::ResolveModeKey(mk, /*bareV=*/false)) {
    case dxr::ModeKeyAction::Toggle:
        // 2D <-> 3D: the chord flips between the first 2D and the first 3D mode.
        g_input.currentRenderingMode = (g_input.currentRenderingMode == 0 && g_input.renderingModeCount > 1) ? 1 : 0;
        g_input.renderingModeChangeRequested = true;
        return true;
    case dxr::ModeKeyAction::To2D:
        g_input.currentRenderingMode = 0;
        g_input.renderingModeChangeRequested = true;
        return true;
    case dxr::ModeKeyAction::To3D:
        if (g_input.renderingModeCount > 1) g_input.currentRenderingMode = 1;
        g_input.renderingModeChangeRequested = true;
        return true;
    default:
        return false;
    }
}

// The Library's keys, by virtual key code (kVK_*): Esc, paging, arrows, Return.
static bool BrowserKeyFromCode(unsigned short code, gsbrowser::Key &k) {
    switch (code) {
        case 53: k = gsbrowser::Key::Escape; return true;
        case 116: k = gsbrowser::Key::PageUp; return true;
        case 121: k = gsbrowser::Key::PageDown; return true;
        case 115: k = gsbrowser::Key::Home; return true;
        case 119: k = gsbrowser::Key::End; return true;
        case 126: k = gsbrowser::Key::Up; return true;
        case 125: k = gsbrowser::Key::Down; return true;
        case 123: k = gsbrowser::Key::Left; return true;
        case 124: k = gsbrowser::Key::Right; return true;
        case 36: k = gsbrowser::Key::Enter; return true;
        default: return false;
    }
}

- (void)keyDown:(NSEvent *)event {
    if (gsbrowser::showing()) {
        // The Library has the keyboard: Esc (or Ctrl+O again) goes back, paging keys
        // scroll; everything else (the mode keys, WASD) waits until it closes.
        NSString *bc = [event charactersIgnoringModifiers];
        if ([bc length] > 0 && ([bc characterAtIndex:0] == 'o' || [bc characterAtIndex:0] == 'O') &&
            ([event modifierFlags] & NSEventModifierFlagControl)) {
            gsbrowser::request_back();
            return;
        }
        gsbrowser::Key k;
        if (BrowserKeyFromCode([event keyCode], k)) gsbrowser::key(k, true);
        return;
    }
    MarkUserInput(g_input);
    // No chrome_poke(): a shortcut changes a setting and the kit's setting chip names it;
    // it must not bring the auto-hidden chrome back in 3D (the pointer still does).
    // The 2D/3D chord first, before every bare key (mode_keys.h).
    if (HandleModeKey(event)) return;
    // F1 (kVK_F1) or ? : the shortcuts sheet.
    if ([event keyCode] == 0x7A) {
        gsbrowser::chrome_toggle_help();
        return;
    }
    NSString *chars = [event charactersIgnoringModifiers];
    if ([chars length] == 0) return;
    unichar ch = [chars characterAtIndex:0];
    if (ch == '?' || (ch == '/' && ([event modifierFlags] & NSEventModifierFlagShift))) {
        gsbrowser::chrome_toggle_help();
        return;
    }
    // Esc closes an open sheet first; with none open it quits, as before.
    if (ch == 27 && gsbrowser::chrome_escape()) return;
    // Ctrl+O = open a scene. Literal Ctrl (NOT Cmd) on every platform — uniform
    // with the Win/Linux demos AND the mediaplayer (SDL SDL_KMOD_CTRL). Strict:
    // Ctrl must be held. (Was bare L — retired for the uniform chord.)
    if ((ch == 'o' || ch == 'O') && ([event modifierFlags] & NSEventModifierFlagControl)) {
        g_input.loadRequested = true;
        return;
    }
    // Viewpoints (extras.displayxr.views): PageDown / ] next, PageUp / [ previous,
    // Home the opening view. Bare keys only (no chord). The Library has the keys
    // while it shows (it returned above); the chrome has no text field.
    {
        const NSEventModifierFlags mods = [event modifierFlags] &
            (NSEventModifierFlagControl | NSEventModifierFlagOption | NSEventModifierFlagCommand);
        const unsigned short code = [event keyCode];
        if (!mods) {
            int target = -2;
            if (code == 121 || ch == ']') target = g_views.nav.NextIndex();       // kVK_PageDown
            else if (code == 116 || ch == '[') target = g_views.nav.PrevIndex();  // kVK_PageUp
            else if (code == 115) target = g_views.nav.HomeIndex();               // kVK_Home
            if (target != -2) {
                if (target >= 0) GoToView(target, "key");
                return;
            }
            if (ch == 'p' || ch == 'P') { PrintViewEntry(); return; }
        }
    }
    switch (ch) {
        case 'w': case 'W': g_input.keyW = true; break;
        case 'a': case 'A': g_input.keyA = true; break;
        case 's': case 'S': g_input.keyS = true; break;
        case 'd': case 'D': g_input.keyD = true; break;
        case 'e': case 'E': g_input.keyE = true; break;
        case 'q': case 'Q': g_input.keyQ = true; break;
        case 'v': case 'V':
            // Bare V no longer switches modes: 2D/3D is Control+Shift+3 (mode_keys.h).
            if (!([event modifierFlags] & (NSEventModifierFlagControl | NSEventModifierFlagShift |
                                           NSEventModifierFlagOption | NSEventModifierFlagCommand)))
                ShowToast("2D/3D is now Control+Shift+3");
            break;
        case 'm': case 'M':
            g_input.animateToggleRequested = true;
            break;
        case 'c': case 'C':
            g_input.cameraMode = !g_input.cameraMode;
            break;
        case 'i': case 'I':
            g_input.captureAtlasRequested = true;
            break;
        case 't': case 'T':
            // Ctrl+T: transparent-background toggle (mirrors the Windows
            // demo). Plain T is unbound: eye-tracking MANAGED/MANUAL switching
            // is a cube-test-app key; this demo stays on MANAGED.
            if ([event modifierFlags] & NSEventModifierFlagControl) ToggleTransparentBg();
            break;
        // (scene open moved to Ctrl+O — see the modifier check above the switch)
        case '-': case '_': AdjustDepth(-0.1f); break;
        case '=': case '+': AdjustDepth(+0.1f); break;
        case ' ':
            g_input.resetViewRequested = true;
            break;
        case '0':
            g_input.currentRenderingMode = 0;
            g_input.renderingModeChangeRequested = true;
            break;
        case '1':
            if (g_input.renderingModeCount > 1) g_input.currentRenderingMode = 1;
            g_input.renderingModeChangeRequested = true;
            break;
        case '2':
            if (g_input.renderingModeCount > 2) g_input.currentRenderingMode = 2;
            g_input.renderingModeChangeRequested = true;
            break;
        case '3':
            if (g_input.renderingModeCount > 3) g_input.currentRenderingMode = 3;
            g_input.renderingModeChangeRequested = true;
            break;
        case '4':
            // sim_display mode 4 = Quad (4 views, 2x2 atlas). The keys stopped
            // at 3, so the only N-view mode on the box was reachable only by
            // cycling with V.
            if (g_input.renderingModeCount > 4) g_input.currentRenderingMode = 4;
            g_input.renderingModeChangeRequested = true;
            break;
        case 'r': case 'R': {
            // Render quality: Full -> Balanced -> Performance. Live, remembered.
            const GsRenderQuality q = gsNextRenderQuality((GsRenderQuality)g_renderQuality.load());
            g_renderQuality.store((int)q);
            const std::string path = gsViewerSettingsPath();
            const bool saved = gsSaveRenderQuality(path, q);
            LOG_INFO("Render quality: %s (R)%s%s", gsRenderQualityLabel(q),
                     saved ? ", saved to " : ", NOT saved", saved ? path.c_str() : "");
            break;
        }
        case '\t':
            g_input.hudVisible = !g_input.hudVisible;
            break;
        case 27: // ESC
            g_running = false;
            break;
    }
}

- (void)keyUp:(NSEvent *)event {
    if (gsbrowser::showing()) {
        gsbrowser::Key k;
        if (BrowserKeyFromCode([event keyCode], k)) gsbrowser::key(k, false);
        return;
    }
    MarkUserInput(g_input);
    NSString *chars = [event charactersIgnoringModifiers];
    if ([chars length] == 0) return;
    unichar ch = [chars characterAtIndex:0];
    switch (ch) {
        case 'w': case 'W': g_input.keyW = false; break;
        case 'a': case 'A': g_input.keyA = false; break;
        case 's': case 'S': g_input.keyS = false; break;
        case 'd': case 'D': g_input.keyD = false; break;
        case 'e': case 'E': g_input.keyE = false; break;
        case 'q': case 'Q': g_input.keyQ = false; break;
    }
}

// Drag-and-drop: accept .ply, .spz and .sog files
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    NSPasteboard *pb = [sender draggingPasteboard];
    if ([[pb types] containsObject:NSPasteboardTypeFileURL]) {
        return NSDragOperationCopy;
    }
    return NSDragOperationNone;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    NSPasteboard *pb = [sender draggingPasteboard];
    NSArray<NSURL *> *urls = [pb readObjectsForClasses:@[[NSURL class]] options:nil];
    for (NSURL *url in urls) {
        if (![url isFileURL]) continue;
        NSString *path = [url path];
        NSString *ext = [[path pathExtension] lowercaseString];
        if ([ext isEqualToString:@"ply"] || [ext isEqualToString:@"spz"] ||
            [ext isEqualToString:@"sog"]) {
            g_input.pendingLoadPath = std::string([path UTF8String]);
            return YES;
        }
    }
    return NO;
}

- (void)flagsChanged:(NSEvent *)event {
    // Cmd+Ctrl+F = fullscreen toggle
    NSUInteger flags = [event modifierFlags];
    (void)flags;
}
@end

static void SignalHandler(int sig) {
    (void)sig;
    g_running = false;
}

// ---------------------------------------------------------------------------
// Toast -- a transient confirmation chip above the dock, drawn by the viewer chrome.
// ---------------------------------------------------------------------------
static std::string g_toastText;
static double g_toastUntilSec = 0.0;

static void ShowToast(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_toastText = buf;
    g_toastUntilSec = NowSec() + 1.6;
}

// The toast's opacity now: 1, fading out over its last 0.25 s.
static float ToastAlpha() {
    const double left = g_toastUntilSec - NowSec();
    if (g_toastText.empty() || left <= 0.0) return 0.0f;
    return left >= 0.25 ? 1.0f : (float)(left / 0.25);
}

static bool CreateMacOSWindow(uint32_t width, uint32_t height, int32_t screenLeft, int32_t screenTop) {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

    AppDelegate *delegate = [[AppDelegate alloc] init];
    [NSApp setDelegate:delegate];

    // INV-1.3: open on the 3D panel (runtime#715). (screenLeft, screenTop) is
    // the panel top-left in top-down global coordinates (origin = primary
    // top-left, XrDisplayDesktopPositionDXR); flip into AppKit's bottom-up
    // space. (0,0) = primary/unknown — the titled window is auto-constrained
    // below the menu bar, so it is always a safe create position.
    NSRect frame = NSMakeRect(100, 100, width, height);
    NSScreen *primary = [NSScreen screens].firstObject;
    if (primary != nil) {
        CGFloat topY = primary.frame.size.height - (CGFloat)screenTop;
        frame = NSMakeRect((CGFloat)screenLeft, topY - (CGFloat)height, width, height);
    }
    NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                       NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable;
    g_window = [[NSWindow alloc] initWithContentRect:frame
        styleMask:style backing:NSBackingStoreBuffered defer:NO];
    [g_window setTitle:@"DXR Splat Viewer"];
    [g_window setDelegate:delegate];
    // Non-opaque window + clear background brush are required for the
    // transparent-bg path (Ctrl+T): the runtime's Metal compositor sets the
    // CAMetalLayer non-opaque but does NOT touch the app-owned NSWindow, so
    // the demo must. Harmless when opaque (renderer outputs alpha = 1).
    [g_window setOpaque:g_forceOpaque ? YES : NO];
    [g_window setBackgroundColor:g_forceOpaque ? [NSColor blackColor] : [NSColor clearColor]];
    // Do NOT [g_window center] — that would drag the window back onto the
    // screen containing (0,0) and defeat the INV-1.3 panel placement above.

    g_metalView = [[MetalView alloc] initWithFrame:frame];
    [g_window setContentView:g_metalView];
    [g_window makeKeyAndOrderFront:nil];
    [g_window makeFirstResponder:g_metalView];

    // Re-assert layer transparency AFTER the view is realized in the window.
    // A layer-backed NSView lets AppKit sync the backing layer's `opaque` to
    // the view's state, which can revert the opaque=NO set in makeBackingLayer
    // before the layer is attached. The runtime reads THIS layer's opaque flag
    // when it creates the VkSurface (MoltenVK compositeAlpha=INHERIT defers
    // transparency to it), so it must be NO by then for the desktop to show
    // through transparent (alpha<1) regions.
    if ([g_metalView.layer isKindOfClass:[CAMetalLayer class]]) {
        ((CAMetalLayer *)g_metalView.layer).opaque = g_forceOpaque ? YES : NO;
    }

    // Accept drag-and-drop of .ply / .spz / .sog files
    [g_metalView registerForDraggedTypes:@[NSPasteboardTypeFileURL]];

    [NSApp activateIgnoringOtherApps:YES];
    LOG_INFO("macOS window created (%ux%u)", width, height);
    return true;
}

static void PumpMacOSEvents() {
    @autoreleasepool {
        NSEvent *event;
        while ((event = [NSApp nextEventMatchingMask:NSEventMaskAny
            untilDate:nil inMode:NSDefaultRunLoopMode dequeue:YES])) {
            [NSApp sendEvent:event];
        }
    }
}

static void ToggleBorderlessFullscreen() {
    if (g_fullscreen) {
        [g_window setStyleMask:g_savedWindowStyle];
        [g_window setFrame:g_savedWindowFrame display:YES animate:NO];
        [g_window setLevel:NSNormalWindowLevel];
        g_fullscreen = false;
        LOG_INFO("Exited fullscreen");
    } else {
        g_savedWindowStyle = [g_window styleMask];
        g_savedWindowFrame = [g_window frame];
        NSScreen *screen = [g_window screen] ?: [NSScreen mainScreen];
        [g_window setStyleMask:NSWindowStyleMaskBorderless];
        [g_window setFrame:[screen frame] display:YES animate:NO];
        [g_window setLevel:NSStatusWindowLevel];
        g_fullscreen = true;
        LOG_INFO("Entered fullscreen");
    }
}

// ============================================================================
// OpenXR Session (ported from cube_handle_vk_macos)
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

    // Swapchain
    struct { XrSwapchain swapchain; uint32_t width, height, imageCount; int64_t format; } swapchain = {};

    // Display info from XR_DXR_display_info
    bool hasDisplayInfoExt = false;
    bool hasCocoaWindowBinding = false;
    float displayWidthM = 0, displayHeightM = 0;
    float nominalViewerX = 0, nominalViewerY = 0, nominalViewerZ = 0.5f;
    float recommendedViewScaleX = 0.5f, recommendedViewScaleY = 1.0f;
    uint32_t displayPixelWidth = 0, displayPixelHeight = 0;
    // INV-1.3 / runtime#715: 3D panel top-left in virtual-desktop pixels
    // (top-down, origin = primary top-left) from XrDisplayDesktopPositionDXR
    // (display_info v16). (0,0) = primary/unknown — safe default, incl. on
    // older runtimes that ignore the unknown chain entry.
    int32_t displayScreenLeft = 0, displayScreenTop = 0;

    // Eye tracking
    float eyePositions[8][3] = {};  // [view][x,y,z] — raw per-eye positions in display space
    bool eyeTrackingActive = false;
    bool isEyeTracking = false;
    uint32_t activeEyeTrackingMode = 0;
    uint32_t supportedEyeTrackingModes = 0;

    // Function pointers
    PFN_xrRequestDisplayModeDXR pfnRequestDisplayModeEXT = nullptr;
    PFN_xrRequestDisplayRenderingModeDXR pfnRequestDisplayRenderingModeEXT = nullptr;
    PFN_xrEnumerateDisplayRenderingModesDXR pfnEnumerateDisplayRenderingModesEXT = nullptr;

    // XR_DXR_atlas_capture (W6 of #396): runtime-owned 'I' key capture.
    bool hasAtlasCaptureExt = false;
    PFN_xrCaptureAtlasDXR pfnCaptureAtlasEXT = nullptr;

    // XR_DXR_mcp_tools (#32): viewer controls exposed as agent tools on the
    // per-process MCP server the runtime hosts. Inert when the extension or
    // the MCP capability gate (DISPLAYXR_MCP) is absent — never load-bearing.
    bool hasMcpToolsExt = false;
    PFN_xrSetMCPAppInfoDXR pfnSetMCPAppInfoEXT = nullptr;
    PFN_xrRegisterMCPToolDXR pfnRegisterMCPToolEXT = nullptr;
    PFN_xrGetMCPToolCallArgsDXR pfnGetMCPToolCallArgsEXT = nullptr;
    PFN_xrSubmitMCPToolResultDXR pfnSubmitMCPToolResultEXT = nullptr;

    // XR_DXR_view_rig (W7 of #396): the runtime owns the off-axis Kooima math
    // and returns render-ready XrView{pose, fov}; the app deletes its own.
    bool hasViewRigExt = false;

    // XR_DXR_cursor_depth (runtime ADR-046): the runtime draws a depth cursor
    // in front of content that pops out under the pointer. 0 = not enabled.
    uint32_t cursorDepthSpecVersion = 0;

    // Enumerated rendering mode info
    uint32_t renderingModeCount = 0;
    char renderingModeNames[8][XR_MAX_SYSTEM_NAME_SIZE] = {};
    uint32_t renderingModeViewCounts[8] = {};
    float renderingModeScaleX[8] = {};
    float renderingModeScaleY[8] = {};
    bool renderingModeDisplay3D[8] = {};
    bool renderingModeIsRequestable[8] = {};    // false = a workspace controller owns the mode
    uint32_t renderingModeTileColumns[8] = {};  // atlas tile layout (v12)
    uint32_t renderingModeTileRows[8] = {};
    // Index of the 3D mode the runtime reports ACTIVE at session create, or -1.
    // Only a 3D mode is a candidate: the display commonly reports its 2D mode
    // active at startup (it stays 2D until something asks for 3D), and adopting
    // that would open this 3D demo in mono.
    int32_t activeRenderingMode = -1;

    // Max views the runtime may return from xrLocateViews, taken from
    // xrEnumerateViewConfigurationViews at session init under viewConfigType.
    // runtime#1486: this is the DEVICE MAX across rendering modes (4 on
    // sim_display, 2 on a stereo-only panel) because the session opts into
    // PRIMARY_MULTIVIEW_DXR; under the conformant PRIMARY_STEREO fallback it is
    // exactly 2.
    uint32_t maxViewCount = 2;

    void* windowHandle = nullptr;  // unused on macOS, kept for compatibility
};

// ============================================================================
// Agent tools (XR_DXR_mcp_tools, #32)
// ============================================================================
//
// The viewer's controls are registered as MCP tools on the per-process MCP
// server the runtime hosts; agents reach them via the displayxr-mcp adapter
// (`--target pid:N`, or namespaced as `gaussiansplat__<tool>` through
// `--target workspace`). Dispatch is event-based: a call arrives as
// XrEventDataMCPToolCallDXR through PollEvents() — on the main loop, where
// viewer state is consistent — and EVERY call is answered (the runtime fails
// unanswered calls to the agent after ~5 s). The whole path is inert when the
// extension or the MCP capability gate (DISPLAYXR_MCP) is absent.
//
// Tool arguments are flat JSON objects, scanned with the minimal helpers
// below (mirrors the reference adopter cube_handle_metal_macos — no JSON
// library; the schemas keep every argument top-level).

static const char* kMcpAppId = "gaussiansplat"; // == manifest `id` (INV-10.1)

static constexpr float kMcpRad2Deg = 57.2957795f;
static constexpr float kMcpDeg2Rad = 0.0174532925f;
static constexpr float kMcpMaxPitchRad = 1.5f;  // same clamp as mouse drag

// Find the value position of `"key" :` in a flat JSON object. Returns NULL if
// absent. Does not handle keys nested inside sub-objects or string values —
// the registered schemas keep all arguments top-level.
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

// Extract + unescape a JSON string value. Handles the standard escapes and
// BMP \uXXXX (encoded back to UTF-8; surrogate halves degrade to '?').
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

// Camera sub-object shared by get_status and set_camera responses.
static std::string McpCameraJson() {
    char buf[192];
    snprintf(buf, sizeof(buf),
        "{\"position\":[%.4f,%.4f,%.4f],\"yaw_deg\":%.2f,\"pitch_deg\":%.2f,\"zoom\":%.3f}",
        g_input.cameraPosX, g_input.cameraPosY, g_input.cameraPosZ,
        g_input.yaw * kMcpRad2Deg, g_input.pitch * kMcpRad2Deg,
        g_input.viewParams.scaleFactor);
    return buf;
}

// Declare app identity + register the viewer's tools. Called once after
// session create. Descriptions are agent-facing API docs — state what the
// tool does, the units, and the preconditions.
static void RegisterAgentTools(AppXrSession& xr) {
    if (!xr.hasMcpToolsExt || !xr.pfnSetMCPAppInfoEXT || !xr.pfnRegisterMCPToolEXT ||
        !xr.pfnGetMCPToolCallArgsEXT || !xr.pfnSubmitMCPToolResultEXT)
        return; // no agent surface — viewer runs identically

    XrMCPAppInfoDXR appInfo = {XR_TYPE_MCP_APP_INFO_DXR};
    strncpy(appInfo.appId, kMcpAppId, sizeof(appInfo.appId) - 1);
    XrResult ar = xr.pfnSetMCPAppInfoEXT(xr.session, &appInfo);
    if (XR_FAILED(ar)) {
        // XR_ERROR_FEATURE_UNSUPPORTED = MCP capability gate off — expected.
        LOG_INFO("xrSetMCPAppInfoDXR('%s'): %d — no agent surface", kMcpAppId, (int)ar);
        return;
    }

    auto reg = [&](const char* name, const char* desc, const char* schema) {
        XrMCPToolInfoDXR tool = {XR_TYPE_MCP_TOOL_INFO_DXR};
        tool.name = name;
        tool.description = desc;
        tool.inputSchemaJson = schema;
        XrResult tr = xr.pfnRegisterMCPToolEXT(xr.session, &tool);
        if (XR_FAILED(tr)) LOG_WARN("xrRegisterMCPToolDXR('%s') failed: %d", name, (int)tr);
    };

    reg("load_splat",
        "Load a Gaussian-splat scene from a file path (.ply, .spz or .sog), replacing the "
        "currently loaded scene and auto-framing the camera on the main object. "
        "Returns the loaded file and its splat count; an error result if the file "
        "cannot be read or parsed.",
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\","
        "\"description\":\"Path to the .ply, .spz or .sog scene file (absolute recommended).\"}},"
        "\"required\":[\"path\"]}");

    reg("get_status",
        "Read the viewer's live state: loaded scene file and splat count, frames per "
        "second, camera pose (world position in meters, yaw/pitch in degrees, zoom), "
        "virtual display height in meters, active rendering mode, transparent-background "
        "and auto-orbit flags, and whether the XR session is running. Requires no "
        "arguments.",
        "{\"type\":\"object\"}");

    reg("set_camera",
        "Set camera pose components absolutely; give any subset of the arguments and "
        "the rest stay unchanged. position_x/y/z move the camera rig in world meters; "
        "yaw_deg/pitch_deg aim it (pitch clamps to about +/-86 deg, and to 0 at most in a scene that "
        "stands on a ground: no view from below); zoom scales the "
        "scene (1 = default, larger zooms in, minimum 0.1). Takes effect on the next "
        "frame and is visually verifiable via capture_frame. Returns the applied "
        "camera state.",
        "{\"type\":\"object\",\"properties\":{"
        "\"position_x\":{\"type\":\"number\"},"
        "\"position_y\":{\"type\":\"number\"},"
        "\"position_z\":{\"type\":\"number\"},"
        "\"yaw_deg\":{\"type\":\"number\"},"
        "\"pitch_deg\":{\"type\":\"number\"},"
        "\"zoom\":{\"type\":\"number\",\"minimum\":0.1}}}");

    reg("orbit",
        "Rotate the camera by a relative amount: azimuth_deg yaws around the vertical "
        "axis (positive matches the idle auto-orbit direction); elevation_deg tilts the "
        "view up (positive) or down, clamped to about +/-86 deg, and to level at most in "
        "a scene that stands on a ground. At least one argument "
        "is required. Returns the new absolute yaw/pitch in degrees.",
        "{\"type\":\"object\",\"properties\":{"
        "\"azimuth_deg\":{\"type\":\"number\",\"description\":\"Relative yaw in degrees.\"},"
        "\"elevation_deg\":{\"type\":\"number\",\"description\":\"Relative pitch in degrees.\"}}}");

    reg("reset_camera",
        "Reset the camera to the auto-framed pose of the loaded scene (or the world "
        "origin if none is loaded): recenters position, levels pitch, restores default "
        "zoom and depth. Applied on the next frame. Returns the pose being restored.",
        "{\"type\":\"object\"}");

    reg("set_auto_orbit",
        "Enable or disable the idle auto-orbit turntable (when enabled, the view slowly "
        "yaws after 10 seconds without input). Disable it before scripted camera moves "
        "or captures that must hold still. Returns the new state.",
        "{\"type\":\"object\",\"properties\":{\"enabled\":{\"type\":\"boolean\"}},"
        "\"required\":[\"enabled\"]}");

    LOG_INFO("Agent tools registered (appId=%s)", kMcpAppId);
}

// Execute one agent tool call and answer it. Runs on the main loop (from
// PollEvents), so handlers touch viewer state directly with no locking.
static void HandleMcpToolCall(AppXrSession& xr, const XrEventDataMCPToolCallDXR* call) {
    if (!xr.pfnSubmitMCPToolResultEXT) return;

    // Two-call idiom: the event's argsSize is the exact capacity needed
    // (incl. NUL). A no-arg tool reports argsSize 0 — treat as "{}".
    std::string args = "{}";
    if (xr.pfnGetMCPToolCallArgsEXT && call->argsSize > 0) {
        std::vector<char> buf(call->argsSize, '\0');
        uint32_t needed = 0;
        if (XR_SUCCEEDED(xr.pfnGetMCPToolCallArgsEXT(xr.session, call->callId,
                (uint32_t)buf.size(), &needed, buf.data())))
            args.assign(buf.data());
    }
    const char* a = args.c_str();

    XrBool32 ok = XR_TRUE;
    std::string result;
    char buf[768];

    if (strcmp(call->toolName, "load_splat") == 0) {
        std::string path;
        if (!JsonGetString(a, "path", &path) || path.empty()) {
            ok = XR_FALSE;
            result = "{\"error\":\"missing required string arg 'path'\"}";
        } else if (!ValidateSceneFile(path)) {
            ok = XR_FALSE;
            result = "{\"error\":\"not a readable .ply/.spz/.sog scene: '" + JsonEscape(path) + "'\"}";
        } else if (!g_loads.LoadNow(g_gsRenderer, path)) {  // the agent waits for it
            ok = XR_FALSE;
            result = "{\"error\":\"failed to load '" + JsonEscape(path) + "' (corrupt or unsupported)\"}";
        } else {
            g_loadedFileName = GetPlyFilename(path);
            ApplyRigForLoadedScene();
            snprintf(buf, sizeof(buf), "\",\"splat_count\":%u}", g_gsRenderer.gaussianCount());
            result = "{\"file\":\"" + JsonEscape(path) + buf;
            LOG_INFO("Agent loaded scene: %s (%u splats)",
                     g_loadedFileName.c_str(), g_gsRenderer.gaussianCount());
        }
    } else if (strcmp(call->toolName, "get_status") == 0) {
        const char* modeName = (xr.renderingModeCount > 0 &&
            g_input.currentRenderingMode < xr.renderingModeCount &&
            xr.renderingModeNames[g_input.currentRenderingMode][0] != '\0')
            ? xr.renderingModeNames[g_input.currentRenderingMode] : "unknown";
        double fps = (g_avgFrameTime > 0) ? 1.0 / g_avgFrameTime : 0.0;
        snprintf(buf, sizeof(buf),
            "\",\"has_scene\":%s,\"splat_count\":%u,\"fps\":%.1f,\"camera\":%s,"
            "\"virtual_display_height_m\":%.4f,"
            "\"rendering_mode\":{\"index\":%u,\"name\":\"%s\"},"
            "\"transparent_background\":%s,\"auto_orbit\":%s,\"orbiting_now\":%s,"
            "\"session_running\":%s}",
            g_gsRenderer.hasScene() ? "true" : "false",
            g_gsRenderer.gaussianCount(), fps, McpCameraJson().c_str(),
            g_input.viewParams.virtualDisplayHeight,
            g_input.currentRenderingMode, modeName,
            g_transparentBg ? "true" : "false",
            g_input.animateEnabled ? "true" : "false",
            g_input.animationActive ? "true" : "false",
            xr.sessionRunning ? "true" : "false");
        result = "{\"file\":\"" + JsonEscape(g_loadedFileName) + buf;
    } else if (strcmp(call->toolName, "set_camera") == 0) {
        double v;
        bool any = false;
        if (JsonGetNumber(a, "position_x", &v)) { g_input.cameraPosX = (float)v; any = true; }
        if (JsonGetNumber(a, "position_y", &v)) { g_input.cameraPosY = (float)v; any = true; }
        if (JsonGetNumber(a, "position_z", &v)) { g_input.cameraPosZ = (float)v; any = true; }
        if (JsonGetNumber(a, "yaw_deg", &v))    { g_input.yaw = (float)(v * kMcpDeg2Rad); any = true; }
        if (JsonGetNumber(a, "pitch_deg", &v)) {
            g_input.pitch = OrbitPitch(kMcpMaxPitchRad).clamp((float)(v * kMcpDeg2Rad));
            any = true;
        }
        if (JsonGetNumber(a, "zoom", &v)) {
            float z = (float)v;
            if (z < 0.1f) z = 0.1f;
            g_input.viewParams.scaleFactor = z;
            any = true;
        }
        if (!any) {
            ok = XR_FALSE;
            result = "{\"error\":\"no recognized args (position_x/y/z, yaw_deg, pitch_deg, zoom)\"}";
        } else {
            g_input.transitioning = false;  // agent pose wins over a running focus transition
            MarkUserInput(g_input);         // restart the auto-orbit idle countdown
            result = "{\"camera\":" + McpCameraJson() + "}";
        }
    } else if (strcmp(call->toolName, "orbit") == 0) {
        double az = 0.0, el = 0.0;
        bool hasAz = JsonGetNumber(a, "azimuth_deg", &az);
        bool hasEl = JsonGetNumber(a, "elevation_deg", &el);
        if (!hasAz && !hasEl) {
            ok = XR_FALSE;
            result = "{\"error\":\"need azimuth_deg and/or elevation_deg\"}";
        } else {
            g_input.yaw += (float)(az * kMcpDeg2Rad);
            g_input.pitch = OrbitPitch(kMcpMaxPitchRad).clamp(g_input.pitch + (float)(el * kMcpDeg2Rad));
            g_input.transitioning = false;
            MarkUserInput(g_input);
            snprintf(buf, sizeof(buf), "{\"yaw_deg\":%.2f,\"pitch_deg\":%.2f}",
                     g_input.yaw * kMcpRad2Deg, g_input.pitch * kMcpRad2Deg);
            result = buf;
        }
    } else if (strcmp(call->toolName, "reset_camera") == 0) {
        g_input.resetViewRequested = true;  // applied by UpdateCameraMovement next frame
        snprintf(buf, sizeof(buf),
            "{\"framed\":%s,\"position\":[%.4f,%.4f,%.4f],\"yaw_deg\":%.2f,"
            "\"virtual_display_height_m\":%.4f}",
            g_fitValid ? "true" : "false",
            g_fitValid ? g_fitCenter[0] : 0.0f,
            g_fitValid ? g_fitCenter[1] : 0.0f,
            g_fitValid ? g_fitCenter[2] : 0.0f,
            (g_fitValid ? g_fitYaw : 0.0f) * kMcpRad2Deg,
            g_fitValid ? g_fitVHeight : kDefaultVirtualDisplayHeightM);
        result = buf;
    } else if (strcmp(call->toolName, "set_auto_orbit") == 0) {
        bool enabled = false;
        if (!JsonGetBool(a, "enabled", &enabled)) {
            ok = XR_FALSE;
            result = "{\"error\":\"missing required boolean arg 'enabled'\"}";
        } else {
            g_input.animateEnabled = enabled;
            g_input.animationActive = false;
            g_input.lastInputTimeSec = NowSec(); // don't snap-start on enable
            result = enabled ? "{\"auto_orbit\":true}" : "{\"auto_orbit\":false}";
        }
    } else {
        ok = XR_FALSE;
        result = std::string("{\"error\":\"unhandled tool '") + call->toolName + "'\"}";
    }

    xr.pfnSubmitMCPToolResultEXT(xr.session, call->callId, ok, result.c_str());
}

// Forward declarations for OpenXR functions (same as cube_handle_vk_macos)
static bool InitializeOpenXR(AppXrSession& xr);
static bool GetVulkanGraphicsRequirements(AppXrSession& xr);
static bool CreateVulkanInstance(AppXrSession& xr, VkInstance& vkInstance);
static bool GetVulkanPhysicalDevice(AppXrSession& xr, VkInstance vkInstance, VkPhysicalDevice& physDevice);
static bool GetVulkanDeviceExtensions(AppXrSession& xr, std::vector<const char*>& exts,
    std::vector<std::string>& storage, VkPhysicalDevice physDevice);
static bool FindGraphicsQueueFamily(VkPhysicalDevice physDevice, uint32_t& queueFamilyIndex);
static bool CreateVulkanDevice(VkPhysicalDevice physDevice, uint32_t queueFamilyIndex,
    const std::vector<const char*>& exts, VkDevice& device, VkQueue& queue);
static bool CreateSession(AppXrSession& xr, VkInstance vkInstance, VkPhysicalDevice physDevice,
    VkDevice device, uint32_t queueFamilyIndex);
static bool CreateSpaces(AppXrSession& xr);
static bool CreateSwapchains(AppXrSession& xr);
static void PollEvents(AppXrSession& xr);
static bool BeginFrame(AppXrSession& xr, XrFrameState& frameState);
static bool AcquireSwapchainImage(AppXrSession& xr, uint32_t& imageIndex);
static void ReleaseSwapchainImage(AppXrSession& xr);
static XrResult EndFrame(AppXrSession& xr, XrTime displayTime,
    XrCompositionLayerProjectionView* projViews, uint32_t viewCount,
    const XrCompositionLayerBaseHeader* extraLayer = nullptr);
static void CleanupOpenXR(AppXrSession& xr);

// ============================================================================
// OpenXR implementation (abbreviated — same logic as cube_handle_vk_macos)
// ============================================================================

static bool InitializeOpenXR(AppXrSession& xr) {
    uint32_t extCount = 0;
    xrEnumerateInstanceExtensionProperties(nullptr, 0, &extCount, nullptr);
    std::vector<XrExtensionProperties> exts(extCount, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, extCount, &extCount, exts.data());

    bool hasVulkan = false;
    for (const auto& ext : exts) {
        if (strcmp(ext.extensionName, XR_KHR_VULKAN_ENABLE_EXTENSION_NAME) == 0) hasVulkan = true;
        if (strcmp(ext.extensionName, XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME) == 0) xr.hasCocoaWindowBinding = true;
        if (strcmp(ext.extensionName, XR_DXR_DISPLAY_INFO_EXTENSION_NAME) == 0) xr.hasDisplayInfoExt = true;
        if (strcmp(ext.extensionName, XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME) == 0) xr.hasAtlasCaptureExt = true;
        if (strcmp(ext.extensionName, XR_DXR_MCP_TOOLS_EXTENSION_NAME) == 0) xr.hasMcpToolsExt = true;
        if (strcmp(ext.extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0) xr.hasViewRigExt = true;
        if (strcmp(ext.extensionName, XR_DXR_CURSOR_DEPTH_EXTENSION_NAME) == 0 &&
            gsdemo::CursorDepthWanted())
            xr.cursorDepthSpecVersion = ext.extensionVersion;
    }

    if (!hasVulkan) { LOG_ERROR("XR_KHR_vulkan_enable not available"); return false; }

    std::vector<const char*> enabled;
    enabled.push_back(XR_KHR_VULKAN_ENABLE_EXTENSION_NAME);
    if (xr.hasCocoaWindowBinding) enabled.push_back(XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME);
    if (xr.hasDisplayInfoExt) enabled.push_back(XR_DXR_DISPLAY_INFO_EXTENSION_NAME);
    if (xr.hasAtlasCaptureExt) enabled.push_back(XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME);
    if (xr.hasMcpToolsExt) enabled.push_back(XR_DXR_MCP_TOOLS_EXTENSION_NAME);
    if (xr.hasViewRigExt) enabled.push_back(XR_DXR_VIEW_RIG_EXTENSION_NAME);
    LOG_INFO("XR_DXR_view_rig: %s", xr.hasViewRigExt ? "AVAILABLE" : "NOT FOUND");
    if (xr.cursorDepthSpecVersion > 0) enabled.push_back(XR_DXR_CURSOR_DEPTH_EXTENSION_NAME);
    LOG_INFO("XR_DXR_cursor_depth: %s (spec v%u)", xr.cursorDepthSpecVersion ? "ENABLED" : "off",
             xr.cursorDepthSpecVersion);

    XrInstanceCreateInfo ci = {XR_TYPE_INSTANCE_CREATE_INFO};
    strncpy(ci.applicationInfo.applicationName, "DXR Splat Viewer", sizeof(ci.applicationInfo.applicationName));
    ci.applicationInfo.applicationVersion = 1;
    strncpy(ci.applicationInfo.engineName, "None", sizeof(ci.applicationInfo.engineName));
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
    // PRIMARY_STEREO (exactly 2) it could not reach sim_display's 4-view Quad
    // mode at all. Degrades to PRIMARY_STEREO on any runtime that does not
    // advertise the new type, so it is safe to call unconditionally.
    xr.viewConfigType = DxrSelectViewConfigType(xr.instance, xr.systemId);
    LOG_INFO("View configuration: %s", DxrViewConfigTypeName(xr.viewConfigType));

    { XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
      xrGetSystemProperties(xr.instance, xr.systemId, &sp);
      memcpy(xr.systemName, sp.systemName, sizeof(xr.systemName)); }

    if (xr.hasDisplayInfoExt) {
        XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
        XrDisplayInfoDXR di = {(XrStructureType)XR_TYPE_DISPLAY_INFO_DXR};
        XrEyeTrackingModeCapabilitiesDXR ec = {(XrStructureType)XR_TYPE_EYE_TRACKING_MODE_CAPABILITIES_DXR};
        // INV-1.3: panel desktop position (display_info v16, runtime#715),
        // consumed by CreateMacOSWindow so the window opens on the 3D panel.
        XrDisplayDesktopPositionDXR dp = {};
        dp.type = XR_TYPE_DISPLAY_DESKTOP_POSITION_DXR;
        ec.next = &dp;
        di.next = &ec; sp.next = &di;
        if (XR_SUCCEEDED(xrGetSystemProperties(xr.instance, xr.systemId, &sp))) {
            xr.recommendedViewScaleX = di.recommendedViewScaleX;
            xr.recommendedViewScaleY = di.recommendedViewScaleY;
            xr.displayWidthM = di.displaySizeMeters.width;
            xr.displayHeightM = di.displaySizeMeters.height;
            xr.nominalViewerX = di.nominalViewerPositionInDisplaySpace.x;
            xr.nominalViewerY = di.nominalViewerPositionInDisplaySpace.y;
            xr.nominalViewerZ = di.nominalViewerPositionInDisplaySpace.z;
            xr.displayPixelWidth = di.displayPixelWidth;
            xr.displayPixelHeight = di.displayPixelHeight;
            xr.supportedEyeTrackingModes = (uint32_t)ec.supportedModes;
            xr.displayScreenLeft = dp.left;
            xr.displayScreenTop = dp.top;
            LOG_INFO("Display desktop position: (%d, %d)", xr.displayScreenLeft, xr.displayScreenTop);
        }
        xrGetInstanceProcAddr(xr.instance, "xrRequestDisplayModeDXR", (PFN_xrVoidFunction*)&xr.pfnRequestDisplayModeEXT);

        // Load unified rendering mode function pointers (v7)
        xrGetInstanceProcAddr(xr.instance, "xrRequestDisplayRenderingModeDXR", (PFN_xrVoidFunction*)&xr.pfnRequestDisplayRenderingModeEXT);
        xrGetInstanceProcAddr(xr.instance, "xrEnumerateDisplayRenderingModesDXR", (PFN_xrVoidFunction*)&xr.pfnEnumerateDisplayRenderingModesEXT);
    }

    // XR_DXR_atlas_capture (W6 of #396): resolve the runtime-owned capture entry.
    if (xr.hasAtlasCaptureExt) {
        xrGetInstanceProcAddr(xr.instance, "xrCaptureAtlasDXR", (PFN_xrVoidFunction*)&xr.pfnCaptureAtlasEXT);
        LOG_INFO("xrCaptureAtlasDXR: %s", xr.pfnCaptureAtlasEXT ? "resolved" : "NULL");
    }

    // XR_DXR_mcp_tools (#32): resolve the agent-tool entry points.
    if (xr.hasMcpToolsExt) {
        xrGetInstanceProcAddr(xr.instance, "xrSetMCPAppInfoDXR", (PFN_xrVoidFunction*)&xr.pfnSetMCPAppInfoEXT);
        xrGetInstanceProcAddr(xr.instance, "xrRegisterMCPToolDXR", (PFN_xrVoidFunction*)&xr.pfnRegisterMCPToolEXT);
        xrGetInstanceProcAddr(xr.instance, "xrGetMCPToolCallArgsDXR", (PFN_xrVoidFunction*)&xr.pfnGetMCPToolCallArgsEXT);
        xrGetInstanceProcAddr(xr.instance, "xrSubmitMCPToolResultDXR", (PFN_xrVoidFunction*)&xr.pfnSubmitMCPToolResultEXT);
        LOG_INFO("XR_DXR_mcp_tools entry points: %s",
            (xr.pfnSetMCPAppInfoEXT && xr.pfnRegisterMCPToolEXT &&
             xr.pfnGetMCPToolCallArgsEXT && xr.pfnSubmitMCPToolResultEXT) ? "resolved" : "NULL");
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

static bool CreateVulkanInstance(AppXrSession& xr, VkInstance& vkInstance) {
    PFN_xrGetVulkanInstanceExtensionsKHR fn = nullptr;
    xrGetInstanceProcAddr(xr.instance, "xrGetVulkanInstanceExtensionsKHR", (PFN_xrVoidFunction*)&fn);
    if (!fn) return false;
    uint32_t bufSize = 0;
    fn(xr.instance, xr.systemId, 0, &bufSize, nullptr);
    std::string extStr(bufSize, '\0');
    fn(xr.instance, xr.systemId, bufSize, &bufSize, extStr.data());
    std::vector<std::string> extNames;
    std::vector<const char*> extPtrs;
    { size_t s = 0; while (s < extStr.size()) {
        size_t e = extStr.find(' ', s); if (e == std::string::npos) e = extStr.size();
        std::string n = extStr.substr(s, e - s);
        if (!n.empty() && n[0] != '\0') extNames.push_back(n);
        s = e + 1;
    }}
    // Add portability enumeration for MoltenVK
    extNames.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    for (auto& n : extNames) extPtrs.push_back(n.c_str());

    VkApplicationInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "DXR Splat Viewer";
    ai.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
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
    std::vector<std::string>& storage, VkPhysicalDevice physDevice) {
    PFN_xrGetVulkanDeviceExtensionsKHR fn = nullptr;
    xrGetInstanceProcAddr(xr.instance, "xrGetVulkanDeviceExtensionsKHR", (PFN_xrVoidFunction*)&fn);
    if (!fn) return false;
    uint32_t bufSize = 0;
    fn(xr.instance, xr.systemId, 0, &bufSize, nullptr);
    std::string extStr(bufSize, '\0');
    fn(xr.instance, xr.systemId, bufSize, &bufSize, extStr.data());
    { size_t s = 0; while (s < extStr.size()) {
        size_t e = extStr.find(' ', s); if (e == std::string::npos) e = extStr.size();
        std::string n = extStr.substr(s, e - s);
        if (!n.empty() && n[0] != '\0') storage.push_back(n);
        s = e + 1;
    }}
    // Add portability subset for MoltenVK
    storage.push_back("VK_KHR_portability_subset");
    for (auto& n : storage) exts.push_back(n.c_str());
    return true;
}

static bool FindGraphicsQueueFamily(VkPhysicalDevice pd, uint32_t& idx) {
    uint32_t count = 0; vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, nullptr);
    std::vector<VkQueueFamilyProperties> fams(count);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, fams.data());
    for (uint32_t i = 0; i < count; i++) {
        if (fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { idx = i; return true; }
    }
    return false;
}

static bool CreateVulkanDevice(VkPhysicalDevice pd, uint32_t qfi,
    const std::vector<const char*>& exts, VkDevice& dev, VkQueue& queue) {
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {};
    qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qi.queueFamilyIndex = qfi; qi.queueCount = 1; qi.pQueuePriorities = &prio;

    VkPhysicalDeviceFeatures features = {};
    // shaderInt64 no longer needed — the 3dgs sort uses 32-bit packed keys.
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
    XrResult enumRes = xr.pfnEnumerateDisplayRenderingModesEXT(xr.session, 0, &modeCount, nullptr);
    if (XR_FAILED(enumRes) || modeCount == 0) return;
    std::vector<XrDisplayRenderingModeInfoDXR> modes(modeCount);
    for (uint32_t i = 0; i < modeCount; i++) {
        modes[i].type = XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR;
        modes[i].next = nullptr;
    }
    enumRes = xr.pfnEnumerateDisplayRenderingModesEXT(xr.session, modeCount, &modeCount, modes.data());
    if (XR_FAILED(enumRes)) return;
    xr.renderingModeCount = modeCount > 8 ? 8 : modeCount;
    xr.activeRenderingMode = -1;
    LOG_INFO("Display rendering modes (%u):", modeCount);
    for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
        strncpy(xr.renderingModeNames[i], modes[i].modeName, XR_MAX_SYSTEM_NAME_SIZE - 1);
        xr.renderingModeNames[i][XR_MAX_SYSTEM_NAME_SIZE - 1] = '\0';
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

    XrCocoaWindowBindingCreateInfoDXR macBinding = {(XrStructureType)XR_TYPE_COCOA_WINDOW_BINDING_CREATE_INFO_DXR};
    macBinding.viewHandle = (__bridge void*)g_metalView;
    // Always-on transparent-window support (mirrors windows/xr_session.cpp).
    // macOS is alpha-native — no chroma key. The runtime configures the
    // CAMetalLayer non-opaque + clears the atlas to (0,0,0,0) based on this
    // flag at session create; it cannot be flipped at runtime. The Ctrl+T
    // toggle only changes the renderer's output alpha (opaque mode emits
    // alpha = 1 throughout, so it composites fully opaque despite this flag).
    // The runtime's Metal compositor re-asserts a non-opaque layer whenever this
    // is XR_TRUE, which would override --opaque.
    macBinding.transparentBackgroundEnabled = g_forceOpaque ? XR_FALSE : XR_TRUE;
    if (xr.hasCocoaWindowBinding && g_metalView) {
        vkBinding.next = &macBinding;
        LOG_INFO("Using XR_DXR_cocoa_window_binding (transparent-bg %s)", g_forceOpaque ? "DISABLED (--opaque)" : "ENABLED");
    }

    XrSessionCreateInfo si = {XR_TYPE_SESSION_CREATE_INFO};
    si.next = &vkBinding; si.systemId = xr.systemId;
    XR_CHECK(xrCreateSession(xr.instance, &si, &xr.session));

    // Enumerate available rendering modes and store names
    EnumerateRenderingModes(xr);

    // XR_DXR_mcp_tools (#32): declare identity + register the agent tools.
    // Inert (logs and returns) when the extension or MCP gate is absent.
    RegisterAgentTools(xr);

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

    // Size the swapchain at init from the largest atlas any rendering mode
    // could produce when the app is running full-screen — atlas dims per
    // mode are (cols × scaleX × displayPixelW) × (rows × scaleY × displayPixelH).
    // For sim_display and Leia SR this collapses to the panel resolution
    // (max(cols × scaleX) ≤ 1 across all their advertised modes). The atlas
    // the app actually writes per frame is smaller — driven by the live
    // window size — but the swapchain has to accommodate full-screen so the
    // app can resize / fullscreen at any time without reallocating. Falls
    // back to recommended × (2,1) if display info is unavailable.
    uint32_t w = views[0].recommendedImageRectWidth * 2;
    uint32_t h = views[0].recommendedImageRectHeight;
    if (xr.displayPixelWidth > 0 && xr.displayPixelHeight > 0) {
        w = xr.displayPixelWidth;
        h = xr.displayPixelHeight;
        if (xr.renderingModeCount > 0) {
            uint32_t maxAtlasW = 0, maxAtlasH = 0;
            for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
                uint32_t aw = (uint32_t)((double)xr.renderingModeTileColumns[i] *
                                          xr.renderingModeScaleX[i] *
                                          (double)xr.displayPixelWidth);
                uint32_t ah = (uint32_t)((double)xr.renderingModeTileRows[i] *
                                          xr.renderingModeScaleY[i] *
                                          (double)xr.displayPixelHeight);
                if (aw > maxAtlasW) maxAtlasW = aw;
                if (ah > maxAtlasH) maxAtlasH = ah;
            }
            if (maxAtlasW > w) w = maxAtlasW;
            if (maxAtlasH > h) h = maxAtlasH;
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
    // MUTABLE_FORMAT: lets the graphics renderer write the _SRGB image through
    // an UNORM view (its present pass, #143) rather than a scratch + copy.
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

    LOG_INFO("Swapchain: %ux%u, %u images, format=%lld", w, h, imgCount, selectedFmt);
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
            } else if (ssc->state == XR_SESSION_STATE_EXITING) {
                xr.exitRequested = true;
            }
        } else if (event.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR) {
            // Runtime (or another client / shell) switched rendering mode on us.
            // Re-read the table first (an entry can change with the mode); the
            // event's index stays authoritative.
            auto* rmc = (XrEventDataRenderingModeChangedDXR*)&event;
            EnumerateRenderingModes(xr);
            g_input.renderingModeCount = xr.renderingModeCount;
            if (rmc->currentModeIndex < xr.renderingModeCount) {
                g_input.currentRenderingMode = rmc->currentModeIndex;
                g_msLastMode = rmc->currentModeIndex; // keep the ramp's from-mode in sync
                LOG_INFO("Rendering mode changed: %u -> %u (%s)",
                    rmc->previousModeIndex, rmc->currentModeIndex,
                    xr.renderingModeNames[rmc->currentModeIndex]);
            }
        } else if (event.type == XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR) {
            // display_info v27 (ADR-066): the table changed under the active
            // index. Re-read it and retile; never recreate the swapchain
            // (INV-4.9), it was sized at the stated worst case. The flags'
            // RECREATE_SWAPCHAINS bit is reserved: logged, never acted on.
            auto* te = (XrEventDataRenderingModeTableChangedDXR*)&event;
            EnumerateRenderingModes(xr);
            g_input.renderingModeCount = xr.renderingModeCount;
            if (te->activeModeIndex < xr.renderingModeCount) {
                g_input.currentRenderingMode = te->activeModeIndex;
                g_msLastMode = te->activeModeIndex; // keep the ramp's from-mode in sync
            }
            LOG_INFO("Rendering mode table changed (active %u, flags 0x%llx) — table re-read, retiled into the "
                     "same swapchain", te->activeModeIndex, (unsigned long long)te->flags);
        } else if (event.type == (XrStructureType)XR_TYPE_EVENT_DATA_MCP_TOOL_CALL_DXR) {
            // Agent invoked one of our registered tools (XR_DXR_mcp_tools).
            // Execute + answer here on the main loop where viewer state is
            // consistent; every call is answered (~5 s runtime timeout).
            HandleMcpToolCall(xr, (const XrEventDataMCPToolCallDXR*)&event);
        }
        event.type = XR_TYPE_EVENT_DATA_BUFFER;
    }
}

static bool BeginFrame(AppXrSession& xr, XrFrameState& fs) {
    fs = {XR_TYPE_FRAME_STATE};
    XrResult r = xrWaitFrame(xr.session, nullptr, &fs);
    if (XR_FAILED(r)) return false;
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

// `extraLayer` (the Library / viewer chrome HUD) goes last, over the scene.
static XrResult EndFrame(AppXrSession& xr, XrTime displayTime,
    XrCompositionLayerProjectionView* projViews, uint32_t viewCount,
    const XrCompositionLayerBaseHeader* extraLayer) {
    XrCompositionLayerProjection layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    layer.space = xr.localSpace;
    layer.viewCount = viewCount;
    layer.views = projViews;
    // Blend with source alpha so transparent-bg regions (alpha < 1) composite
    // over the desktop. Mirrors the Windows demo; a no-op on the macOS Metal
    // compositor (which keys off the binding flag, not layerFlags) and
    // harmless when opaque (alpha = 1), but correct per the OpenXR contract.
    layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    const XrCompositionLayerBaseHeader* layers[] = {(const XrCompositionLayerBaseHeader*)&layer, extraLayer};
    XrFrameEndInfo ei = {XR_TYPE_FRAME_END_INFO};
    ei.displayTime = displayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = extraLayer ? 2 : 1; ei.layers = layers;
    return xrEndFrame(xr.session, &ei);
}

static void CleanupOpenXR(AppXrSession& xr) {
    if (xr.swapchain.swapchain) xrDestroySwapchain(xr.swapchain.swapchain);
    if (xr.localSpace) xrDestroySpace(xr.localSpace);
    if (xr.session) xrDestroySession(xr.session);
    if (xr.instance) xrDestroyInstance(xr.instance);
}

// ============================================================================
// Placeholder rendering (clear to dark gray when no scene loaded)
// ============================================================================

// See the note on windows/main.cpp::RenderPlaceholder: `vkCmdClearColorImage`
// converts through the image's FORMAT, so an authored display-referred colour
// handed to the `_SRGB` swapchain this leg prefers is ENCODED on the way in and
// comes out too bright ({0.125, 0.14, 0.15} stored (99, 105, 108) instead of
// the authored (32, 36, 38)). Linearise first on an `_SRGB` target; leave alpha
// alone, which an `_SRGB` format does not encode.
static void RenderPlaceholder(VkDevice dev, VkQueue queue, VkCommandPool pool,
                               VkImage image, VkFormat format, uint32_t w, uint32_t h,
                               float yaw, float pitch) {
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    vkAllocateCommandBuffers(dev, &ai, &cmd);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = 0; barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image; barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &barrier);

    // Tint color based on camera direction so drag-rotation gives visual
    // feedback. Authored display-referred (sRGB-encoded), like every colour
    // picked by eye.
    float ny = (yaw / 3.14159f) * 0.5f + 0.5f;   // 0..1 over ±π
    float np = (pitch / 1.5f) * 0.5f + 0.5f;       // 0..1 over ±1.5 rad
    const float tintRgb[3] = {0.05f + ny * 0.15f, 0.08f + np * 0.12f, 0.15f};
    const bool srgbTarget = gsIsSrgbFormat(format);
    auto ch = [&](int i) {
        return srgbTarget ? dxr::DisplayReferredToSceneLinear(tintRgb[i]) : tintRgb[i];
    };
    VkClearColorValue cc = {{ch(0), ch(1), ch(2), 1.0f}};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &range);

    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

    vkEndCommandBuffer(cmd);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);  // dxr-lint: allow-blocking-submit no-scene placeholder only
    vkQueueWaitIdle(queue);
    vkFreeCommandBuffers(dev, pool, 1, &cmd);
}

// ============================================================================
// Bundled-scene auto-load
// ============================================================================

static std::string ExeDir() {
    char buf[PATH_MAX]; uint32_t sz = sizeof(buf);
    if (_NSGetExecutablePath(buf, &sz) != 0) return "";
    char resolved[PATH_MAX];
    if (!realpath(buf, resolved)) return std::string(buf);
    return std::string(dirname(resolved));
}

static bool FileExists(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

// Viewport the auto-fit width rule frames against. Only the aspect ratio
// matters to dxr::AutoFitVHeight, so the backing scale factor is irrelevant
// (it cancels) and metres mix freely with points.
//
// Prefer the canvas the runtime RESOLVED for the locate (XR_DXR_view_rig's raw
// channel), falling back to the live content-view bounds (g_windowW/H are the
// drawable size sampled once at startup and never refreshed on resize). The
// two agree for an in-process app owning its window, which is every macOS case
// today — there is no spatial shell here. The canvas still earns its place: it
// is the one source that stays correct if that ever changes, and it is what
// RefitForViewport gates on so a window resize re-derives the base instead of
// leaving the load-time framing stale.
//
// Returns true when the dims came from the runtime canvas (metres) rather than
// the view bounds (points) — the two are not comparable numbers, only their
// aspects are, so anything logging them must say which it got.
static bool GetAutoFitViewport(float& outW, float& outH) {
    float fallbackW = (float)g_windowW;
    float fallbackH = (float)g_windowH;
    if (g_window) {
        NSSize cs = [[g_window contentView] bounds].size;
        if (cs.width > 0.0 && cs.height > 0.0) {
            fallbackW = (float)cs.width;
            fallbackH = (float)cs.height;
        }
    }
    return g_autoFitCanvas.Viewport(fallbackW, fallbackH, outW, outH);
}

// ...minus the chrome (common/splat_safe_area.h). The display-rig fit frames against
// the rect under the top bar and left of the rail (landscape) / above the dock
// (portrait), and the scene is centred in it by a display-plane XY offset on the rig
// pose (render loop); depth is untouched. The rect is the chrome as LAID OUT, so it
// does not move when the chrome auto-hides in 3D. See-through has no chrome: the whole
// window. The camera (photo) rig never uses it: see the render loop.
static gsdemo::SafeArea g_fitSafe;
static gsdemo::SafeAreaGlide g_safeGlide;

static void UpdateFitSafeArea() {
    float winW = (float)g_windowW, winH = (float)g_windowH;
    if (g_window) {
        NSSize ws = [[g_window contentView] bounds].size;
        if (ws.width > 0.0 && ws.height > 0.0) { winW = (float)ws.width; winH = (float)ws.height; }
    }
    float frac[4];
    gsbrowser::chrome_content_area(winW, winH, 1.0f, nullptr, false, !g_transparentBg, frac);
    g_fitSafe = gsdemo::SafeAreaFrom(frac);  // the chrome's dp are this view's points
}

static bool GetSafeFitViewport(float& outW, float& outH) {
    const bool fromCanvas = GetAutoFitViewport(outW, outH);
    UpdateFitSafeArea();
    gsdemo::SafeViewport(g_fitSafe, outW, outH);
    return fromCanvas;
}

// Re-derive the base vHeight when the viewport's ASPECT changes, and animate
// the move. Only the BASE moves: the render path computes rigVH =
// virtualDisplayHeight / scaleFactor, so the user's zoom stays relative and
// orbit/pivot are untouched. A viewport change is not a request to undo
// deliberate user state — recentring belongs on Space.
static void RefitForViewport(float dtSeconds) {
    if (!g_fitValid || !(g_fitExtentH > 0.0f)) {
        return;
    }
    float vpW = 0.0f, vpH = 0.0f;
    const bool fromCanvas = GetSafeFitViewport(vpW, vpH);
    const float aspect = (vpH > 0.0f) ? (vpW / vpH) : 0.0f;
    if (dxr::AutoFitAspectChanged(g_fitAspect, aspect)) {
        // Re-run the WHOLE fit against the cached bounds, not a width/height
        // rule against cached extents: the depth term reads all three axes and
        // the pose, so re-deriving flat here would drop it on every resize.
        const GsFitFrameResult fr = RunFit(ActiveFitBounds(), vpW, vpH, g_input.yaw, g_input.pitch);
        const float vh =
            g_viewPlaced ? g_viewPlacedVH
                         : (fr.valid ? fr.vHeight * gsdemo::SafeVHeightScale(g_fitSafe) : 0.0f);
        if (vh > 1e-3f) {
            // Retarget rather than restart: a resize that settles in two steps
            // must not snap back to where it started.
            g_fitTransition.start(g_fitTransition.value(), vh);
            const float prev = g_fitVHeight;
            g_fitAspect = aspect;
            g_fitVHeight = vh;  // Space-reset target follows the live viewport
            g_fitExtentW = fr.screenW;
            g_fitExtentH = fr.screenH;
            LOG_INFO("Fit refit: mode=%s viewport=%.3fx%.3f (%s) aspect=%.3f bound=%s "
                     "base %.3f -> %.3f (flat %.3f, depth asks %.3f, budgetOK=%s; "
                     "zoom preserved)",
                     FitModeName(), vpW, vpH,
                     fromCanvas ? "runtime canvas, m" : "view bounds, pt", aspect,
                     fr.boundBy, prev, vh, fr.vHeightFlat, fr.vHeightDepth,
                     fr.depthBudgetSatisfied ? "yes" : "NO");
        }
    }
    float animated = 0.0f;
    if (g_fitTransition.update(dtSeconds, &animated)) {
        g_input.viewParams.virtualDisplayHeight = animated;
    }
}

// Compute robust scene bounds (5th–95th percentile per axis) and set the
// display rig pose + vHeight to frame the scene. Display orientation is
// kept identity (forward = world −Z): splats have no canonical front, and
// any heuristic (PCA, etc.) can pick the wrong side; the user can rotate
// with mouse drag from a predictable starting pose.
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
//!
//! `legacy` and `flood` differ only in WHICH bounds they frame — both use the
//! old flat x/y rule, which is `dxr::AutoFitVHeight` and is reproduced here by
//! taking GsFitFrameEx's own flat term (the module guarantees the two agree to
//! the bit at yaw = pitch = 0, and away from rest the flat term is the
//! pose-projected one, which is strictly better and is what a refit-on-orbit
//! would want anyway). `depth` additionally lets the disparity budget bound it.
static GsFitFrameResult RunFit(const GsFitBounds& bounds,
                               float viewportW, float viewportH,
                               float yaw, float pitch) {
    GsFitFrameResult r = GsFitFrameEx(bounds, viewportW, viewportH, kAutoFitFill,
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

static void ApplyAutoFitForLoadedScene() {
    // The bounds were measured at LOAD, by the shared module, on the same
    // post-cull point set on every platform — see the note in the renderers.
    // This is the change that makes butterfly.spz frame identically on a Mac,
    // a tablet and a Windows box; they used to disagree by 47%.
    const GsFitBounds& bounds = ActiveFitBounds();
    if (bounds.valid) {
        g_fitCenter[0] = bounds.center[0];
        g_fitCenter[1] = bounds.center[1];
        g_fitCenter[2] = bounds.center[2];
        for (int k = 0; k < 3; k++) g_boundsCenter[k] = bounds.center[k];
        g_boundsCenterValid = true;

        float viewportW = 0.0f, viewportH = 0.0f;
        const bool fromCanvas = GetSafeFitViewport(viewportW, viewportH);
        // Fit at the pose the viewer will actually be at: yaw 0, or a bundled
        // sample's opening turn (sample_splats.h), pitch 0.
        g_fitYaw = gsbrowser::SampleOpenYawRad(g_loadedFileName.c_str());
        g_fitPitch = 0.0f;
        g_viewPlaced = false;
        const GsFitFrameResult fr = RunFit(bounds, viewportW, viewportH, g_fitYaw, 0.0f);

        float vh = fr.valid ? fr.vHeight * gsdemo::SafeVHeightScale(g_fitSafe) : 0.0f;  // safe vH -> window vH
        if (!(vh > 1e-3f)) vh = kDefaultVirtualDisplayHeightM; // degenerate scene
        g_fitVHeight = vh;
        // The BOUNDS are what the refit re-derives from, not a pair of
        // extents: the depth term needs all three axes and the pose, so
        // caching only width/height would silently drop it on every resize.
        g_fitExtentW = fr.screenW;
        g_fitExtentH = fr.screenH;
        g_fitAspect = (viewportH > 0.0f) ? (viewportW / viewportH) : 0.0f;
        g_fitTransition.start(vh, vh, 0.0f);
        g_fitValid = true;

        LOG_INFO("Fit: mode=%s bounds=%s center=(%.3f, %.3f, %.3f) "
                 "screen=(%.3f, %.3f) depth=%.3f viewport=%.3fx%.3f (%s) "
                 "bound=%s vHeight=%.3f (flat %.3f, depth asks %.3f) "
                 "shift=%.3f budgetOK=%s safe=x%.3f..%.3f y%.3f..%.3f",
                 FitModeName(), FitSourceName(bounds.source),
                 bounds.center[0], bounds.center[1], bounds.center[2],
                 fr.screenW, fr.screenH, fr.screenD,
                 viewportW, viewportH, fromCanvas ? "runtime canvas, m" : "view bounds, pt",
                 fr.boundBy, vh, fr.vHeightFlat, fr.vHeightDepth,
                 fr.pivotDepthShift, fr.depthBudgetSatisfied ? "yes" : "NO",
                 g_fitSafe.x0, g_fitSafe.x1, g_fitSafe.y0, g_fitSafe.y1);
    } else {
        g_fitValid = false;
        LOG_WARN("Fit: mode=%s found no bounds to frame — falling back to vHeight %.3f",
                 FitModeName(), kDefaultVirtualDisplayHeightM);
    }

    g_input.cameraPosX = g_fitValid ? g_fitCenter[0] : 0.0f;
    g_input.cameraPosY = g_fitValid ? g_fitCenter[1] : 0.0f;
    g_input.cameraPosZ = g_fitValid ? g_fitCenter[2] : 0.0f;
    g_input.yaw = g_fitValid ? g_fitYaw : 0.0f;
    g_input.pitch = 0.0f;
    g_input.viewParams.virtualDisplayHeight = g_fitValid ? g_fitVHeight : kDefaultVirtualDisplayHeightM;
    g_input.viewParams.scaleFactor = 1.0f;
    // Treat scene load as a fresh user interaction so the auto-orbit idle
    // timer restarts. Without this, an asset loaded after the 10s idle
    // threshold starts rotating immediately on first display.
    MarkUserInput(g_input);

    // Per-format orientation correction is now done at load time (PLY loader
    // converts RDF+X-mirror → canonical RUB; SPZ loader uses RUB natively).
    // GsRenderer::updateUniforms negates the Y row of proj_mat to match the
    // +Y-up convention. No runtime view-stage flips needed.
}

// Frame the freshly-loaded scene with whichever rig it asked for.
//
// This is the ONE place the choice is made, so every load path (startup, the
// Open dialog, drag-and-drop, the MCP tool) agrees. Camera rig when the scene
// declared a capture camera (or --rig=camera supplied one), display rig
// otherwise — and a camera rig that cannot be resolved falls back to the
// display rig with a WARN rather than inventing intrinsics.
// The display's height and nominal viewing distance, metres (XR_DXR_display_info):
// a display-rig viewpoint's distance <-> size mapping (gs_viewpoints.h).
static float g_displayHeightM = 0.0f;
static float g_nominalViewerZ = 0.0f;
static GsPhotoLiftSignature g_lastPhotoSig;  // the loaded scene's, for the views' rig labels
//! The framing block's dxr.ipd_factor as the display rig takes it (GsDisplayRigFileIpd):
//! multiplied onto the user's depth setting in the display-rig descriptor.
static float g_displayFileIpd = 1.0f;
//! The same for dxr.parallax_factor (GsDisplayRigFileParallax).
static float g_displayFileParallax = 1.0f;

// `cam` is the block that frames the view: the file's `camera` for the opening
// (default) view, or a viewpoint's (gs_viewpoints.h GsViewCamera).
static void ApplyRigForCamera(const GsSceneCamera& cam, bool isDefaultView) {
    g_roamActive = false;  // any framing ends a walk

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
    std::string rigSource;
    const GsRigKind kind = GsSelectRigKind(cam, g_rigFlags, &rigSource, &sig);

    // Only the main object's forward depth is wanted here, as a coarse focus
    // fallback for a --rig=camera override on a scene that declares none.
    float boundsDepth = 0.0f;
    {
        const GsFitBounds& fb = g_gsRenderer.fitBounds();
        if (fb.valid && -fb.center[2] > 0.0f) boundsDepth = -fb.center[2];
    }

    if (kind == GsRigKind::Camera) {
        GsRigResolveInput in;
        in.measurements = &g_gsRenderer.sceneMeasurements();
        in.boundsForwardDepthM = boundsDepth;

        std::string why;
        if (GsResolveCameraRig(cam, g_rigFlags, in, g_camRig, &why)) {
            g_camRig.rigSource = rigSource;
            g_cameraRigActive = true;
            // Re-anchor: the gains are a property of (panel, rig), and a new
            // camera rig must re-measure them rather than inherit the last
            // scene's. (The rest eye is the panel's, and is kept.)
            g_camRigRestSampled = false;
            g_camRigRestOffValid = false;
            g_camRigRestPoseGain = 1.0f;
            g_camRigRestTanGain = 0.0f;
            g_fitValid = false;               // nothing to return to but the rest pose
            g_input.yaw = 0.0f;               // the orbit is the SCENE's, and rest is 0
            g_input.pitch = 0.0f;
            g_input.cameraPosX = g_camRig.restPosition[0];
            g_input.cameraPosY = g_camRig.restPosition[1];
            g_input.cameraPosZ = g_camRig.restPosition[2];
            g_input.viewParams.scaleFactor = 1.0f;
            // The idle turntable is a display-rig gesture: a photo-lifted scene
            // has no support more than ~15 deg off the capture axis, so spinning
            // it shows floaters, not the subject.
            g_input.animateEnabled = false;
            g_input.animationActive = false;
            MarkUserInput(g_input);
            // The focus starts where the waterfall put it, and the eased
            // target starts there too, so the first frame is already at rest.
            for (int i = 0; i < 3; i++) {
                g_focusRest[i] = g_camRig.focusLocal[i];
                g_focusTarget[i] = g_camRig.focusLocal[i];
            }
            g_focusEasing = false;
            float du = 0.0f, dv = 0.0f;
            g_camRig.PrincipalShiftTan(du, dv);
            LOG_INFO("Camera rig [%s]: intrinsics[%s] fx=%.3f fy=%.3f cx=%.1f cy=%.1f %dx%d "
                     "baseline=%.4fm dxr(ipd=%.2f par=%.2f) vFOV=%.1fdeg "
                     "principal-shift=(%.5f, %.5f)",
                     g_camRig.rigSource.c_str(), g_camRig.intrinsicsSource.c_str(),
                     g_camRig.fx, g_camRig.fy, g_camRig.cx, g_camRig.cy,
                     g_camRig.width, g_camRig.height, g_camRig.baselineM,
                     g_camRig.dxrIpdFactor, g_camRig.dxrParallaxFactor,
                     g_camRig.VerticalFovRad((float)g_camRig.width / (float)g_camRig.height) *
                         57.2957795f, du, dv);
            LOG_INFO("Camera rig focus[%s]: point=(%.3f, %.3f, %.3f) pivot=%.3fm",
                     g_camRig.focusSource.c_str(), g_camRig.focusLocal[0],
                     g_camRig.focusLocal[1], g_camRig.focusLocal[2], g_camRig.pivotM);
            // When BOTH the block and the cloud have an opinion about the
            // frustum, say whether they agree. A silent disagreement is
            // exactly a wrong zoom, which is the failure this rig exists to
            // prevent — so it gets its own line whether or not it is bad news.
            if (g_camRig.estimate.valid) {
                const float estHalf = 0.5f * (g_camRig.estimate.tanRight - g_camRig.estimate.tanLeft);
                const float useHalf = g_camRig.TanHalfPhotoW();
                LOG_INFO("Camera rig focal check: using h-tan %.5f (%.1fmm-eq), cloud says "
                         "%.5f (%s) — %+.1f%%",
                         useHalf, (useHalf > 1e-6f) ? 18.0f / useHalf : 0.0f,
                         estHalf, g_camRig.estimate.note.c_str(),
                         (useHalf > 1e-6f) ? 100.0f * (estHalf - useHalf) / useHalf : 0.0f);
            }
            return;
        }
        LOG_WARN("Camera rig requested but %s — framing with the display rig instead",
                 why.c_str());
    }

    g_cameraRigActive = false;
    g_displayFileIpd = GsDisplayRigFileIpd(cam);
    g_displayFileParallax = GsDisplayRigFileParallax(cam);
    if (g_displayFileIpd < 1.0f)
        LOG_INFO("Display rig: depth scaled by the block's dxr.ipd_factor %.2f", g_displayFileIpd);
    ApplyAutoFitForLoadedScene();

    // The display rig gets the block's focus too, when there is one: the orbit
    // centre is the same concept on both rigs, and a producer that named the
    // subject knows better than a centroid-after-outliers does. Applied after
    // the auto-fit so the vHeight it computed still stands — only WHERE the
    // display orbits is overridden, never how big it is.
    if (cam.present && cam.hasFocus) {
        // The point is in rest-CAMERA space: turn it with the rest camera, then
        // place it (shared: gs_viewpoints.h).
        float w[3];
        GsBlockFocusWorldRub(cam, w);
        const float wx = w[0], wy = w[1], wz = w[2];
        g_fitCenter[0] = wx; g_fitCenter[1] = wy; g_fitCenter[2] = wz;
        g_fitValid = true;
        g_input.cameraPosX = wx; g_input.cameraPosY = wy; g_input.cameraPosZ = wz;
        LOG_INFO("Display rig [%s]: orbit centre from camera.focus.point (%.3f, %.3f, %.3f)",
                 rigSource.c_str(), wx, wy, wz);
    }

    // A view that names its viewpoint (a viewpoint entry, or a `camera` with
    // rig "display" and a rest pose) lands exactly on it: the shared rule in
    // gs_viewpoints.h, the same on every leg.
    GsDisplayViewPose dv;
    if (GsDisplayRigPlacement(cam, isDefaultView, g_displayHeightM, g_nominalViewerZ, dv,
                              g_boundsCenterValid ? g_boundsCenter : nullptr)) {
        for (int i = 0; i < 3; i++) g_fitCenter[i] = dv.center[i];
        g_fitValid = true;
        g_fitYaw = dv.yaw;
        g_fitPitch = dv.pitch;
        if (dv.vHeight > 1e-4f) {
            g_viewPlaced = true;
            g_viewPlacedVH = dv.vHeight;
            g_fitVHeight = dv.vHeight;
        }
        g_fitTransition.start(g_fitVHeight, g_fitVHeight, 0.0f);
        g_input.cameraPosX = dv.center[0];
        g_input.cameraPosY = dv.center[1];
        g_input.cameraPosZ = dv.center[2];
        g_input.yaw = dv.yaw;
        g_input.pitch = dv.pitch;
        g_input.viewParams.virtualDisplayHeight = g_fitVHeight;
        g_input.viewParams.scaleFactor = 1.0f;
        LOG_INFO("Display rig [%s]: placed on the %s: centre (%.3f, %.3f, %.3f) yaw %.1fdeg "
                 "pitch %.1fdeg vHeight %.3f", rigSource.c_str(),
                 isDefaultView ? "opening viewpoint" : "viewpoint", dv.center[0], dv.center[1],
                 dv.center[2], dv.yaw * 57.2957795f, dv.pitch * 57.2957795f, g_fitVHeight);
    }
    // Calm it when its visible background lies far behind the display (gs_comfort.h).
    const GsComfortResult calm = GsCalmDisplayRig(
        g_gsRenderer.sceneMeasurements().depthSamples, g_fitCenter, g_fitYaw, g_fitPitch,
        g_fitVHeight, g_displayHeightM, g_nominalViewerZ, g_displayFileIpd, g_displayFileParallax);
    LOG_INFO("Display rig: visible background %.3f behind the display (%.2f deg at full depth), "
             "ipd %.2f parallax %.2f", calm.backgroundM, calm.separationDeg, g_displayFileIpd, g_displayFileParallax);
    g_orbitGround = GsSceneHasGround(g_gsRenderer.sceneCamera(), g_gsRenderer.sceneMeasurements());
    const gsorbit::PitchRange range = OrbitPitch(kMcpMaxPitchRad);
    LOG_INFO("Orbit: %s, pitch %.0f..%.0f deg", g_orbitGround ? "stands on a ground" : "no ground",
             range.min * 57.2957795f, range.max * 57.2957795f);
}

// The chrome's "View" menu (Object / Scene): a scene the waterfall framed with the
// CAMERA rig (a photo-lifted scene, or one that declared its capture camera) can be
// switched to the DISPLAY rig and back. Only offered when the camera rig won on its
// own: forcing a camera rig onto an object scan would invent intrinsics for it.
// The command line's --rig still decides the first framing of every load.
static GsRigFlags g_cliRigFlags;          // as parsed; restored on every new load
static bool g_sceneRigAvailable = false;  // the loaded scene can take either rig

// Roaming (gs_roam.h): the Scene choice of a scene no camera stands in. It drives
// g_camRig, one pose per frame, so everything the camera rig does applies; g_input.yaw and
// g_input.pitch are
// where the user LOOKS, not an orbit of the scene.
static GsRoamer g_roamer;
static std::shared_ptr<const GsWalkScene> g_roamScene;
static float g_roamEyeScale = 1.0f;

static bool SceneRigAvailable() {
    // Not for a photo that names its camera: it has one right framing (GsHasCaptureCamera).
    return (g_cameraRigActive && !g_roamActive && !GsHasCaptureCamera(g_gsRenderer.sceneCamera())) ||
           g_gsRenderer.sceneMeasurements().walk != nullptr;
}

//! The camera rig's scene orbit: none while roaming, where yaw and pitch are the look.
static float SceneOrbitYaw() { return g_roamActive ? 0.0f : g_input.yaw; }
static float SceneOrbitPitch() { return g_roamActive ? 0.0f : g_input.pitch; }

static void RoamPlace() {
    const GsRoamRig r = g_roamer.Rig(g_displayHeightM > 0.0f ? g_displayHeightM : 0.2f,
                                     g_nominalViewerZ > 0.0f ? g_nominalViewerZ : 0.5f);
    GsRoamToCameraRig(r, g_camRig);
    g_roamEyeScale = r.eyeScale;
}

static void RoamStart() {
    g_roamer.Enter(g_roamScene->grid, g_roamScene->spot);
    g_roamGrow = 1.0f;
    g_input.yaw = g_roamScene->spot.yaw;
    g_input.pitch = 0.0f;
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
    g_fitValid = false;
    g_viewPlaced = false;
    g_input.viewParams.scaleFactor = 1.0f;
    g_input.transitioning = false;
    g_input.animationActive = false;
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
    if (gsbrowser::showing() || ![NSApp isActive]) {  // their key-up goes elsewhere
        g_input.keyW = g_input.keyA = g_input.keyS = g_input.keyD = g_input.keyE = g_input.keyQ = false;
    }
    m.forward = (g_input.keyW ? 1.0f : 0.0f) - (g_input.keyS ? 1.0f : 0.0f);
    m.right = (g_input.keyD ? 1.0f : 0.0f) - (g_input.keyA ? 1.0f : 0.0f);
    m.up = (g_input.keyE ? 1.0f : 0.0f) - (g_input.keyQ ? 1.0f : 0.0f);
    m.fast = ([NSEvent modifierFlags] & NSEventModifierFlagShift) != 0;
    m.yaw = g_input.yaw;
    m.pitch = g_input.pitch;
    g_roamer.Step(g_roamScene->grid, m, dt);
    RoamPlace();
    // The plane follows the walk: no focus easing, no double-click focus.
    for (int i = 0; i < 3; i++) g_focusRest[i] = g_focusTarget[i] = g_camRig.focusLocal[i];
    g_focusEasing = false;
    g_input.teleportRequested = false;
}

// ── Stored viewpoints (extras.displayxr.views; 3dgs_common/gs_viewpoints.h) ──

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

// A new scene: the list, and what its entries inherit from the opening view.
static void ResetViewpoints() {
    GsRigResolveInput in;
    in.measurements = &g_gsRenderer.sceneMeasurements();
    g_views.OnLoad(g_gsRenderer.sceneCamera(), g_cliRigFlags, g_lastPhotoSig, g_cameraRigActive,
                   g_camRig, g_fitVHeight, g_displayHeightM, g_nominalViewerZ, in);
}

// Step to view `target` with the move the two views call for (gs_viewpoints.h).
static void GoToView(int target, const char* why) {
    float curQ[4];
    if (g_cameraRigActive) for (int k = 0; k < 4; k++) curQ[k] = g_camRig.restRotation[k];
    else GsQuatFromYawPitch(g_input.yaw, g_input.pitch, curQ);
    if (g_views.Begin(target, g_gsRenderer.sceneCamera(), g_cliRigFlags, g_cameraRigActive, curQ,
                      ViewRigInfo(), SceneOrbitYaw(), SceneOrbitPitch(), why))
        ApplyView(target);
    if (target >= 0) MarkUserInput(g_input);
}

// The authoring aid (P): the current pose as a ready-to-paste `views` entry.
static void PrintViewEntry() {
    const std::string id = "view-" + std::to_string(g_views.nav.Count() + 1);
    std::string json;
    if (g_cameraRigActive && g_camRig.valid) {
        json = GsCameraRigViewEntry(g_camRig, SceneOrbitYaw(), SceneOrbitPitch(), id);
    } else {
        const float centre[3] = {g_input.cameraPosX, g_input.cameraPosY, g_input.cameraPosZ};
        const float vh = g_input.viewParams.virtualDisplayHeight /
                         (g_input.viewParams.scaleFactor > 0.0f ? g_input.viewParams.scaleFactor : 1.0f);
        json = GsDisplayRigViewEntry(centre, g_input.yaw, g_input.pitch, vh, g_displayHeightM,
                                     g_nominalViewerZ, id);
    }
    printf("--- views entry (paste into extras.displayxr.views) ---\n%s\n---\n", json.c_str());
    fflush(stdout);
    ShowToast("View printed to the log");
}

static void ApplyRigForLoadedScene() {
    g_rigFlags = g_cliRigFlags;
    ApplyRigForCamera(g_gsRenderer.sceneCamera(), true);
    g_sceneRigAvailable = SceneRigAvailable();
    ResetViewpoints();
    if (g_cliRigFlags.roam) RoamEnter();
    // A user scene opened for the first time: the Library's picture of it, once it settles
    // (gs_thumbnail.h). A bundled sample has its own; any other load replaces a pending one.
    {
        const std::string& p = g_gsRenderer.scenePath();
        g_thumb.arm(p.empty() || g_places.IsSample(p) ? std::string() : g_places.ThumbnailCachePath(p));
    }
    // A photo-lifted scene opens with a chip naming its capture camera (the
    // Info panel keeps it); nothing for a scene that carries no camera block.
    const std::string chip = GsCaptureChip(g_gsRenderer.sceneCamera());
    if (!chip.empty()) {
        ShowToast("%s", chip.c_str());
        g_toastUntilSec = NowSec() + 4.0;  // long enough to read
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

// Optional scene path from the command line (a positional argument or --src=);
// overrides the bundled butterfly auto-load. Lets us launch straight into a
// specific asset:
//   gaussian_splatting_handle_vk_macos "/path/to/KAWS FAMILY.spz"
static std::string g_cliScenePath;

static void TryAutoLoadBundledScene() {
    std::string path;
    if (!g_cliScenePath.empty()) {
        path = g_cliScenePath;
        if (!FileExists(path)) {
            LOG_WARN("CLI scene not found: %s — falling back to bundled scene", path.c_str());
            path.clear();
        }
    }
    if (path.empty()) {
        std::string dir = ExeDir();
        if (dir.empty()) return;
        path = dir + "/butterfly.spz";
    }
    if (!FileExists(path)) {
        LOG_INFO("No scene at %s (skipping auto-load)", path.c_str());
        return;
    }
    if (!ValidateSceneFile(path)) return;
    LOG_INFO("Auto-loading scene: %s", path.c_str());
    StartSceneLoad(path, false, [](const std::string &p) { LOG_WARN("Auto-load failed for %s", p.c_str()); });
}

// Capture and probe runs (DXR_GS_CAPTURE_FRAME, DXR_GS_VIEW_PROBE, ...) count frames, so
// their loads finish before the next frame, as before. DXR_GS_BACKGROUND_LOAD=1 loads in
// the background anyway (a test aid: interaction during a load, on a script).
static bool DeterministicLoadRequested() {
    static const int v = [] {
        if (const char* e = getenv("DXR_GS_BACKGROUND_LOAD"); e && e[0]) return e[0] == '0' ? 1 : 0;
        for (const char* n : {"DXR_GS_CAPTURE_FRAME", "DXR_GS_VIEW_PROBE", "DXR_GS_FOCUS_PROBE", "DXR_GS_CHIP_PROBE",
                              "DXR_GS_DUMP"})
            if (const char* e = getenv(n); e && e[0]) return 1;
        return 0;
    }();
    return v != 0;
}

// ============================================================================
// The viewer chrome's state and presses (3dgs_common/browser/browser_hud.h)
// ============================================================================

/*
 * Not under a workspace controller: every enumerated mode is requestable (a
 * controller that owns the mode marks them not), or there is no mode table.
 */
static bool IsStandaloneSession(const AppXrSession& xr) {
    return (xr.renderingModeCount == 0) ||
           (g_input.currentRenderingMode < xr.renderingModeCount &&
            xr.renderingModeIsRequestable[g_input.currentRenderingMode]);
}

static gsbrowser::ViewerState BuildViewerState(const AppXrSession& xr) {
    gsbrowser::ViewerState v;
    v.title = g_gsRenderer.hasScene() ? g_loadedFileName : std::string();  // none while a load replaces it
    v.library = IsStandaloneSession(xr) && gsbrowser::available();
    v.mac_keys = true;
    bool any3D = false, requestable3D = false;
    for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
        if (!xr.renderingModeDisplay3D[i]) continue;
        any3D = true;
        if (xr.renderingModeIsRequestable[i]) requestable3D = true;
    }
    v.have3D = any3D;
    v.mode_locked = !requestable3D;  // a workspace controller owns the mode
    v.is3D = xr.renderingModeCount > 0 && g_input.currentRenderingMode < xr.renderingModeCount &&
             xr.renderingModeDisplay3D[g_input.currentRenderingMode];
    v.mode_busy = g_modeSwitch.active();
    const bool camRig = g_cameraRigActive && g_camRig.valid;
    v.auto_rotate_available = !camRig && !g_photoScene;  // no turntable on a photo scene, on either rig
    v.auto_rotate = g_input.animateEnabled && v.auto_rotate_available;
    v.rig_available = g_sceneRigAvailable && g_gsRenderer.hasScene();
    v.scene_rig = camRig;
    v.roam_rig = v.rig_available && g_gsRenderer.sceneMeasurements().walk != nullptr;
    v.see_through_available = !g_forceOpaque;
    v.see_through = g_transparentBg;
    char depth[16];
    snprintf(depth, sizeof(depth), "%d%%", (int)(g_input.viewParams.steadyIpdFactor * 100.0f + 0.5f));
    v.depth = depth;
    v.depth_down = g_input.viewParams.steadyIpdFactor > 0.105f;  // AdjustDepth's range
    v.depth_up = g_input.viewParams.steadyIpdFactor < 0.995f;
    v.info = g_input.hudVisible;
    v.info_lines = g_infoLines;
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
    MarkUserInput(g_input);
    switch (p.action) {
    case gsbrowser::ViewerAction::Back:
        if (!gsbrowser::request_show()) OpenLoadDialog();
        break;
    case gsbrowser::ViewerAction::Open:
        // Standalone the Library has "Other files..."; Open goes to the files directly.
        OpenLoadDialog();
        break;
    case gsbrowser::ViewerAction::Mode2D:
    case gsbrowser::ViewerAction::Mode3D: {
        // The same request Control+Shift+2 / +1 raise, so the dxr::ModeSwitch glide runs.
        const bool want3D = p.action == gsbrowser::ViewerAction::Mode3D;
        for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
            if (xr.renderingModeIsRequestable[i] && xr.renderingModeDisplay3D[i] == want3D) {
                g_input.currentRenderingMode = i;
                g_input.renderingModeChangeRequested = true;
                break;
            }
        }
        break;
    }
    case gsbrowser::ViewerAction::AutoRotate: g_input.animateToggleRequested = true; break;
    case gsbrowser::ViewerAction::Reset: g_input.resetViewRequested = true; break;
    case gsbrowser::ViewerAction::Rig: SwitchRig(p.option == 1); break;
    case gsbrowser::ViewerAction::Viewpoint: GoToView(p.option, "dock"); break;
    case gsbrowser::ViewerAction::SeeThrough: ToggleTransparentBg(); break;
    case gsbrowser::ViewerAction::DepthDown: AdjustDepth(-0.1f); break;
    case gsbrowser::ViewerAction::DepthUp: AdjustDepth(+0.1f); break;
    case gsbrowser::ViewerAction::Hands: break;  // no hand tracking on this leg
    case gsbrowser::ViewerAction::Info:
        g_input.hudVisible = !g_input.hudVisible;
        g_hudUpdateTimer = 1.0f;  // rebuild the lines this frame
        break;
    }
}

// ============================================================================
// Main
// ============================================================================

int main(int argc, char** argv) {
    // --opaque must be known before InitializeOpenXR (it decides the session's
    // transparent-bg flag) and before the window/layer are created.
    g_forceOpaque = (getenv("DXR_GS_OPAQUE") != nullptr);
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--opaque") == 0) g_forceOpaque = true;
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    // Command line. The shared grammar is displayxr-common's launch-args parser
    // — the same one the Windows arm uses, so `--vh=`, `--src=`, a positional
    // path and the `displayxr-view:` protocol mean exactly what they mean there
    // rather than growing a second macOS-only implementation. The rig flags are
    // a second pass over the same argv (GsParseRigFlags leaves tokens it does
    // not own alone, and the launch parser only WARNS about tokens it does not
    // know), so neither parser has to learn the other's vocabulary.
    {
        std::vector<std::string> args;
        for (int i = 1; i < argc; i++)
            if (argv[i]) args.emplace_back(argv[i]);
        g_launch = dxr::ParseLaunchArgs(args);
        // The shared parser meets this viewer's own flags and says so; that is
        // not a problem worth a WARN, because they ARE handled — just by the
        // second pass below. See GsIsOwnFlagWarning.
        for (const std::string& w : g_launch.warnings)
            if (!GsIsOwnFlagWarning(w)) LOG_WARN("launch: %s", w.c_str());
        for (const std::string& e : g_launch.errors)   LOG_ERROR("launch: %s", e.c_str());
        // A local `--src=` and the legacy positional both name a scene; the
        // explicit flag wins. A URL src is a Windows-only capability here (no
        // download cache on this arm) — name it rather than silently ignoring it.
        if (g_launch.srcKind == dxr::LaunchSrcKind::LocalPath && !g_launch.src.empty())
            g_cliScenePath = g_launch.src;
        else if (!g_launch.positionalPath.empty())
            g_cliScenePath = g_launch.positionalPath;
        if (g_launch.srcKind == dxr::LaunchSrcKind::Url)
            LOG_WARN("launch: --src URL is not fetched on macOS; pass a local path");

        std::vector<std::string> rigWarn;
        GsParseRigFlags(argc, argv, g_rigFlags, &rigWarn);
        g_cliRigFlags = g_rigFlags;
        for (const std::string& w : rigWarn) LOG_WARN("rig: %s", w.c_str());
    }

    signal(SIGINT, SignalHandler);
    signal(SIGTERM, SignalHandler);

    LOG_INFO("=== DXR Splat Viewer (Vulkan) + External macOS Window ===");

    // Drift guard: assert the view/unproject/orientation conventions are
    // self-consistent (round-trip + +NDC→+world). A non-zero result means the
    // render-vs-pick frame math has drifted — fail loud rather than ship a
    // silently-inverted picker (the head→feet bug class).
    {
        int stFails = display3d_selftest();
        if (stFails == 0)
            LOG_INFO("display3d self-test passed (view/unproject/orientation consistent)");
        else
            LOG_ERROR("display3d self-test FAILED with %d check(s) — pick ray math has drifted", stFails);
    }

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
    {
        const char *mode_str = getenv("SIM_DISPLAY_OUTPUT");
        if (mode_str) {
            if (strcmp(mode_str, "2d") == 0 ||
                strcmp(mode_str, "mono") == 0 ||
                strcmp(mode_str, "passthrough") == 0) envPinnedMode = 0;
            else if (strcmp(mode_str, "anaglyph") == 0) envPinnedMode = 1;
            else if (strcmp(mode_str, "sbs") == 0) envPinnedMode = 2;
            else if (strcmp(mode_str, "squeezed") == 0 ||
                     strcmp(mode_str, "squeezed_sbs") == 0) envPinnedMode = 3;
            else if (strcmp(mode_str, "quad") == 0) envPinnedMode = 4;
            // "blend" is a sim_display DP pipeline, not an enumerated rendering
            // mode — with it set, the runtime reports mode 0 (2D) active. Left
            // on 3 (a 2-view mode, which the blend shader needs) as it has
            // always been; there is no index that names it.
            else if (strcmp(mode_str, "blend") == 0) envPinnedMode = 3;
            else envPinnedMode = 1; // unrecognised -> the first 3D mode
            g_input.currentRenderingMode = (uint32_t)envPinnedMode;
        }
    }

    // `--mode=` wins over the env var, and — like it — over ADOPTION: it is the
    // most explicit statement of intent there is, and it is what makes a rest
    // view reproducible from a script (mode 0 is the 2D passthrough, so a
    // capture of it is one view rather than a composite the DP has mixed).
    //
    // It therefore has to set `envPinnedMode`, not just currentRenderingMode:
    // that variable is what gates the adoption after session create, so writing
    // only the mode would let the runtime's active mode quietly overwrite the
    // flag a few hundred lines later.
    if (g_rigFlags.hasMode) {
        envPinnedMode = g_rigFlags.mode;
        g_input.currentRenderingMode = (uint32_t)g_rigFlags.mode;
        LOG_INFO("Initial rendering mode from --mode=%d", g_rigFlags.mode);
    }

    // Step 1: Initialize OpenXR FIRST — xrGetSystemProperties needs only
    // instance + system id, and returns the 3D panel desktop position the
    // window below is created at (INV-1.3 ordering: instance → system →
    // properties → window → session; runtime#715).
    AppXrSession xr = {};
    if (!InitializeOpenXR(xr)) { LOG_ERROR("OpenXR init failed"); return 1; }

    // Step 2: Create the macOS window (app-owned) on the 3D panel.
    // --window=WxH picks the size in POINTS, which is how a portrait window
    // gets tested: the runtime derives the camera rig's horizontal FOV from
    // the canvas aspect, so the aspect is a real input to the framing and not
    // just a cosmetic. The auto-fit and its refit path read the resulting
    // viewport as they always did.
    g_windowW = 1280; g_windowH = 720;
    if (g_rigFlags.hasWindow) {
        g_windowW = (uint32_t)g_rigFlags.windowW;
        g_windowH = (uint32_t)g_rigFlags.windowH;
        LOG_INFO("Window size from --window=%ux%u points", g_windowW, g_windowH);
    } else if (const char *we = getenv("DXR_GS_WINDOW")) {
        // Same knob for a benchmark sweep, from the environment. `--window`
        // outranks it for the same reason `--mode` outranks SIM_DISPLAY_OUTPUT:
        // the flag is the more explicit statement of intent.
        unsigned w = 0, h = 0;
        if (sscanf(we, "%ux%u", &w, &h) == 2 && w >= 320 && h >= 240) {
            g_windowW = w; g_windowH = h;
            LOG_INFO("Window size from DXR_GS_WINDOW=%ux%u points", g_windowW, g_windowH);
        }
    }
    if (!CreateMacOSWindow(g_windowW, g_windowH, xr.displayScreenLeft, xr.displayScreenTop)) {
        LOG_ERROR("Failed to create macOS window");
        CleanupOpenXR(xr);
        return 1;
    }

    { NSSize cs = [[g_window contentView] bounds].size;
      CGFloat bs = [g_window backingScaleFactor];
      g_windowW = (uint32_t)(cs.width * bs);
      g_windowH = (uint32_t)(cs.height * bs);
      LOG_INFO("Window drawable: %ux%u", g_windowW, g_windowH); }

    // Try to find sim_display_set_output_mode
    { void *rtHandle = NULL;
      uint32_t ic = _dyld_image_count();
      for (uint32_t i = 0; i < ic; i++) {
          const char *name = _dyld_get_image_name(i);
          if (name && strstr(name, "openxr_displayxr")) {
              rtHandle = dlopen(name, RTLD_NOLOAD); break;
          }
      }
      if (rtHandle) g_pfnSetOutputMode = (PFN_sim_display_set_output_mode)dlsym(rtHandle, "sim_display_set_output_mode");
      LOG_INFO("sim_display hot-reload: %s", g_pfnSetOutputMode ? "available" : "not available"); }

    if (!GetVulkanGraphicsRequirements(xr)) { CleanupOpenXR(xr); return 1; }

    VkInstance vkInstance = VK_NULL_HANDLE;
    if (!CreateVulkanInstance(xr, vkInstance)) { CleanupOpenXR(xr); return 1; }

    VkPhysicalDevice physDevice = VK_NULL_HANDLE;
    if (!GetVulkanPhysicalDevice(xr, vkInstance, physDevice)) {
        vkDestroyInstance(vkInstance, nullptr); CleanupOpenXR(xr); return 1; }

    std::vector<const char*> devExts;
    std::vector<std::string> extStorage;
    if (!GetVulkanDeviceExtensions(xr, devExts, extStorage, physDevice)) {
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

    if (!CreateSpaces(xr) || !CreateSwapchains(xr)) {
        CleanupOpenXR(xr); vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr); return 1; }

    // Enumerate swapchain images
    std::vector<XrSwapchainImageVulkanKHR> swapchainImages;
    { uint32_t count = xr.swapchain.imageCount;
      swapchainImages.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
      xrEnumerateSwapchainImages(xr.swapchain.swapchain, count, &count,
          (XrSwapchainImageBaseHeader*)swapchainImages.data()); }

    // Initialize 3DGS renderer
    { uint32_t rw = xr.swapchain.width;   // Full width — mono uses entire swapchain
      uint32_t rh = xr.swapchain.height;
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
      if (!g_gsRenderer.init(vkInstance, physDevice, vkDevice, graphicsQueue, queueFamilyIndex, rw, rh))
          LOG_WARN("3DGS renderer init failed");
      // Depth-aware cursor: every load from here on also builds the splat ray
      // cast (on a worker). Off when the extension is absent / opted out.
      g_gsRenderer.setCursorRayCast(xr.cursorDepthSpecVersion > 0);
      // The swapchain was created with XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT (#143).
      g_gsRenderer.setSwapchainMutableFormat(true);
      // The Library's picture of a user scene (gs_thumbnail.h): written off this thread,
      // the cache kept to its limit, and the Library told so it can show it.
      const char* thumbWhy = "";
      g_thumb.setEnabled(GsThumbnailsEnabledFromEnv(&thumbWhy));
      if (g_thumb.enabled() &&
          g_thumb.init(physDevice, vkDevice, graphicsQueue, queueFamilyIndex, (VkFormat)xr.swapchain.format, rw, rh)) {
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

    // Command pool for placeholder rendering
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    { VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
      ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
      ci.queueFamilyIndex = queueFamilyIndex;
      vkCreateCommandPool(vkDevice, &ci, nullptr, &cmdPool); }

    g_input.viewParams.virtualDisplayHeight = kDefaultVirtualDisplayHeightM;
    g_input.nominalViewerZ = xr.nominalViewerZ;
    g_displayHeightM = xr.displayHeightM;
    g_nominalViewerZ = xr.nominalViewerZ;
    g_input.renderingModeCount = xr.renderingModeCount;
    // ADOPT the display's ACTIVE rendering mode rather than assuming one, so a
    // display that boots in 4-view Quad renders a 4-tile atlas instead of being
    // forced down to 2 — which is what hardcoding mode 1 here did: the log read
    // "Rendering mode changed 4 -> 1" on every launch and neither Quad nor 2D
    // was reachable from the environment at all.
    //
    // Precedence: an explicit SIM_DISPLAY_OUTPUT pin wins — it is the agent's
    // only way to select a mode, so adoption must not silently override it.
    // Otherwise take the runtime's active 3D mode (gated on 3D; see
    // AppXrSession::activeRenderingMode). When nothing 3D is active and nothing
    // is pinned, the old default (mode 1, the first 3D mode) stands. Later
    // changes still arrive via XrEventDataRenderingModeChangedDXR.
    if (envPinnedMode >= 0) {
        if (xr.renderingModeCount > 0 && (uint32_t)envPinnedMode >= xr.renderingModeCount) {
            LOG_WARN("%s selects mode %d but the display has only %u mode(s) "
                     "— falling back to mode 0",
                     g_rigFlags.hasMode ? "--mode" : "SIM_DISPLAY_OUTPUT",
                     envPinnedMode, xr.renderingModeCount);
            g_input.currentRenderingMode = 0;
        } else {
            g_input.currentRenderingMode = (uint32_t)envPinnedMode;
        }
    } else if (xr.activeRenderingMode >= 0) {
        g_input.currentRenderingMode = (uint32_t)xr.activeRenderingMode;
    }
    // The startup request below re-asserts whatever we settled on. Keep
    // g_msLastMode in step so it fires directly instead of running the
    // mode-switch IPD ramp on frame one.
    g_msLastMode = g_input.currentRenderingMode;
    LOG_INFO("Startup rendering mode: %u (%s)", g_input.currentRenderingMode,
             g_rigFlags.hasMode ? "--mode"
                                : envPinnedMode >= 0 ? "SIM_DISPLAY_OUTPUT"
                                : (xr.activeRenderingMode >= 0 ? "adopted from runtime"
                                                               : "app default"));
    g_input.renderingModeChangeRequested = true;
    g_input.lastInputTimeSec = NowSec();


    // Try loading the bundled butterfly.spz scene (copied next to the exe by CMake).
    TryAutoLoadBundledScene();

    LOG_INFO("=== Entering main loop ===");
    LOG_INFO("Controls: WASDEQ=Move  LMB-drag=Rotate  Scroll=Zoom  DblClick=Focus");
    LOG_INFO("          -/= Depth  Space=Reset  M=Auto-Orbit  V=Mode");
    LOG_INFO("          L/Open=Load  Tab=HUD  ESC=Quit  (.ply/.spz/.sog also accept drag-and-drop)");

    // Depth-aware cursor: the runtime draws it (default look) in front of the
    // splats where they pop out of the glass; the app supplies the depth (the
    // renderer's splat ray cast). Inert when the extension is off / opted out.
    dxr::CursorDepth cursor;
    gsdemo::CursorDepthAdoption cursorAdopt;
    cursorAdopt.setup(cursor, g_gsRenderer.rayCaster(), xr.cursorDepthSpecVersion);
    if (!cursorAdopt.scripted()) cursor.setWindowCocoa((__bridge void*)g_metalView);

    // The Library (non-fatal: without it Open is the NSOpenPanel). Made on its first
    // show, at the window's size; lists on its own thread. DXR_GS_BROWSER=0 turns it
    // off; =open shows it at start, =scene never.
    const char* browserEnv = getenv("DXR_GS_BROWSER");
    if (browserEnv != nullptr && browserEnv[0] == '0') {
        LOG_INFO("Library off (DXR_GS_BROWSER=0)");
    } else {
        g_places.Init(ExeDir());  // the samples sit beside the binary (the .app's Contents/Resources)
        if (!DeterministicLoadRequested()) g_depthMemory.load(g_places.Dir());  // captures keep 100 %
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
        // DXR_GS_BROWSER_TOUCH=1: the touch look (Android's), to see it here; a dev aid,
        // driven by DXR_GS_VIEW_PROBE's tap@ (the mouse does not reach it).
        if (const char* t = getenv("DXR_GS_BROWSER_TOUCH"); t != nullptr && t[0] == '1') {
            bi.touch = true;
            LOG_INFO("Library: touch look (DXR_GS_BROWSER_TOUCH=1)");
        }
        // The Library is the home screen: a standalone launch with no scene named opens on
        // it; the bundled sample still loads behind it, so Back shows a scene at once.
        const bool home = browserEnv != nullptr ? strcmp(browserEnv, "open") == 0
                                                : (IsStandaloneSession(xr) && g_cliScenePath.empty() &&
                                                   getenv("DXR_GS_CAPTURE_FRAME") == nullptr);
        if (gsbrowser::hud_init(bi) && home) gsbrowser::request_show();
    }

    auto lastTime = std::chrono::high_resolution_clock::now();
    bool browserHeldCursor = false;  // the Library parked the depth cursor off the canvas

    while (g_running && !xr.exitRequested) {
        PumpMacOSEvents();

        auto now = std::chrono::high_resolution_clock::now();
        float deltaTime = std::chrono::duration<float>(now - lastTime).count();
        lastTime = now;
        g_frameCount++;

        // DXR_GS_CAPTURE_FRAME=<n>: fire the 'I' atlas capture once, on frame n,
        // and log the path. A dev aid for autonomous verification on macOS,
        // where `screencapture` needs a TCC grant the harness does not have and
        // silently returns an all-black image when it is missing — the runtime
        // readback needs no such permission and gives the PRE-display-processor
        // tiles, which is the honest thing to measure a rest view against.
        // Unset (the default) does nothing at all.
        {
            static long s_captureFrame = -2;
            if (s_captureFrame == -2) {
                const char* e = getenv("DXR_GS_CAPTURE_FRAME");
                s_captureFrame = e ? strtol(e, nullptr, 10) : -1;
                if (s_captureFrame >= 0)
                    LOG_INFO("DXR_GS_CAPTURE_FRAME=%ld — will capture the atlas once",
                             s_captureFrame);
            }
            if (s_captureFrame >= 0 && (long)g_frameCount == s_captureFrame) {
                g_input.captureAtlasRequested = true;
            }
        }

        // DXR_GS_FOCUS_PROBE=<x>,<y>: at frame 240 aim the focus at whatever
        // splat sits under window point (x, y) — the same pick a double-click
        // runs — and at frame 420 press Space. A dev aid for the same reason
        // the capture trigger is one: synthesising a real double-click needs
        // the accessibility grant the harness does not have, and without it
        // the focus path cannot be exercised at all. It also gives the arms
        // that have no mouse a way to run the same check.
        {
            static float s_probeXY[2] = {-1.0f, -1.0f};
            static bool  s_probeRead = false;
            if (!s_probeRead) {
                s_probeRead = true;
                if (const char* e = getenv("DXR_GS_FOCUS_PROBE")) {
                    float x = 0.0f, y = 0.0f;
                    if (sscanf(e, "%f,%f", &x, &y) == 2) {
                        s_probeXY[0] = x; s_probeXY[1] = y;
                        LOG_INFO("DXR_GS_FOCUS_PROBE=(%.0f, %.0f) — focus at frame 240, "
                                 "Space at frame 420", x, y);
                    } else {
                        LOG_WARN("DXR_GS_FOCUS_PROBE must be <x>,<y>; ignored");
                    }
                }
            }
            if (s_probeXY[0] >= 0.0f) {
                if (g_frameCount == 240) {
                    g_input.teleportMouseX = s_probeXY[0];
                    g_input.teleportMouseY = s_probeXY[1];
                    g_input.teleportRequested = true;
                } else if (g_frameCount == 420) {
                    g_input.resetViewRequested = true;
                }
            }
        }

        // DXR_GS_CHIP_PROBE=1: at frame 240 step the 3D depth down, as '-' does, so a
        // capture shows the chrome's setting chip ("3D depth . 90%"); =seethrough toggles
        // the see-through background instead, as Ctrl+T does (a capture must then show no
        // UI at all). A dev aid for the same reason the focus probe is one: a script
        // cannot press keys here.
        {
            static const char* s_chipProbe = getenv("DXR_GS_CHIP_PROBE");
            if (s_chipProbe && g_frameCount == 240) {
                if (strcmp(s_chipProbe, "seethrough") == 0) ToggleTransparentBg();
                else AdjustDepth(-0.1f);
                LOG_INFO("DXR_GS_CHIP_PROBE: %s", s_chipProbe);
            }
        }

        // DXR_GS_VIEW_PROBE="<frame>:<action>,...": step the viewpoints on a script
        // (next, prev, home, <index>, print, info, seethrough, cap = an atlas capture
        // named after the frame, rects = log the chrome's rects, click@X/Y = a click on
        // the chrome in HUD pixels, tap@FX/FY = a tap on the touch look (DXR_GS_BROWSER_TOUCH=1)
        // in window fractions, load=<path> = open a scene the way a Library pick
        // does, folder=<path> = a folder picked in "Add folder..." (its page shows),
        // orbit@<deg> / tilt@<deg> = a drag's turn, zoom@<factor> = the wheel's
        // zoom). A test aid: the harness cannot press keys here.
        {
            static std::vector<std::pair<long, std::string>> s_viewProbe;
            static bool s_viewProbeRead = false;
            if (!s_viewProbeRead) {
                s_viewProbeRead = true;
                if (const char* e = getenv("DXR_GS_VIEW_PROBE")) {
                    std::string spec(e);
                    size_t at = 0;
                    while (at < spec.size()) {
                        size_t end = spec.find(',', at);
                        if (end == std::string::npos) end = spec.size();
                        const std::string item = spec.substr(at, end - at);
                        const size_t colon = item.find(':');
                        if (colon != std::string::npos)
                            s_viewProbe.emplace_back(strtol(item.c_str(), nullptr, 10), item.substr(colon + 1));
                        at = end + 1;
                    }
                    LOG_INFO("DXR_GS_VIEW_PROBE: %zu step(s)", s_viewProbe.size());
                }
            }
            for (const auto& step : s_viewProbe) {
                if ((long)g_frameCount != step.first) continue;
                const std::string& a = step.second;
                LOG_INFO("DXR_GS_VIEW_PROBE frame %ld: %s", step.first, a.c_str());
                if (a == "next") GoToView(g_views.nav.NextIndex(), "probe");
                else if (a == "prev") GoToView(g_views.nav.PrevIndex(), "probe");
                else if (a == "home") GoToView(g_views.nav.HomeIndex(), "probe");
                else if (a == "print") PrintViewEntry();
                else if (a == "seethrough") ToggleTransparentBg();
                else if (a == "info") { g_input.hudVisible = !g_input.hudVisible; g_hudUpdateTimer = 1.0f; }
                else if (a == "cap") g_viewProbeCapture = true;
                else if (a.rfind("load=", 0) == 0) g_input.pendingLoadPath = a.substr(5);  // the Library's pick path
                else if (a.rfind("folder=", 0) == 0) gsbrowser::add_folder(a.substr(7));  // "Add folder..." picked it: shows its page
                else if (a.rfind("orbit@", 0) == 0) {  // a drag's turn, degrees
                    g_input.yaw += (float)atof(a.c_str() + 6) * 0.0174532925f;
                    MarkUserInput(g_input);
                } else if (a.rfind("tilt@", 0) == 0) {
                    g_input.pitch += (float)atof(a.c_str() + 5) * 0.0174532925f;
                    MarkUserInput(g_input);
                } else if (a.rfind("zoom@", 0) == 0) {  // the wheel's zoom, as a factor
                    g_input.viewParams.scaleFactor *= (float)atof(a.c_str() + 5);
                    MarkUserInput(g_input);
                }
                else if (a == "rects") {
                    for (const auto& r : gsbrowser::chrome_rects())
                        LOG_INFO("chrome rect: %.0f %.0f %.0f x %.0f", r[0], r[1], r[2], r[3]);
                } else if (a.rfind("tap@", 0) == 0) {
                    // tap@FX/FY: a finger's tap on the touch look, in window fractions.
                    float fx = 0.0f, fy = 0.0f;
                    if (sscanf(a.c_str() + 4, "%f/%f", &fx, &fy) == 2) {
                        gsbrowser::push_touch(0, fx, fy);
                        gsbrowser::push_touch(1, fx, fy);
                    }
                } else if (a.rfind("click@", 0) == 0) {
                    // click@X/Y: a left click on the chrome, in HUD pixels.
                    float cx = 0.0f, cy = 0.0f;
                    if (sscanf(a.c_str() + 6, "%f/%f", &cx, &cy) == 2) {
                        gsbrowser::chrome_poke();
                        gsbrowser::pointer_move(cx, cy);
                        gsbrowser::pointer_button(0, true);
                        gsbrowser::pointer_button(0, false);
                    }
                }
                else if (!a.empty() && isdigit((unsigned char)a[0])) GoToView(atoi(a.c_str()), "probe");
            }
        }

        // While the focus is gliding, say where it is — the whole point of the
        // easing is that it is gradual, and a single before/after pair cannot
        // show that it did not simply jump.
        if (g_cameraRigActive && g_camRig.valid && g_focusEasing &&
            (g_frameCount % 6) == 0) {
            LOG_INFO("focus easing: pivot %.4f m -> %.4f m", g_camRig.pivotM,
                     -g_focusTarget[2]);
        }
        g_avgFrameTime = g_avgFrameTime * 0.95 + deltaTime * 0.05;
        {
            GsRenderQuality q = (GsRenderQuality)g_renderQuality.load();
            std::string line;
            if (g_qualityCycler.tick(std::chrono::duration<double>(now.time_since_epoch()).count(), q, line)) {
                g_renderQuality.store((int)q);
                LOG_INFO("%s", line.c_str());
            }
        }

        // System Settings > Accessibility > Reduce motion: the setting chip shows and
        // hides without fading (read about once a second).
        {
            static int s_rmFrames = 0;
            if (s_rmFrames++ % 60 == 0)
                gsbrowser::chrome_reduced_motion([[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceMotion]);
        }

        // Handle load request (Ctrl+O)
        if (g_input.loadRequested) {
            g_input.loadRequested = false;
            // Standalone: the Library (Ctrl+O again closes it). Under a workspace
            // controller, or with the Library off: the system dialog.
            if (gsbrowser::showing()) gsbrowser::request_back();
            else if (!(IsStandaloneSession(xr) && gsbrowser::request_show())) OpenLoadDialog();
        }
        {
            std::string pick;
            if (gsbrowser::take_pick(pick)) {
                if (SceneFileReadable(pick)) {
                    g_input.pendingLoadPath = pick;  // loads below
                } else {
                    // A Recent entry (or a folder's file) that is gone: it leaves Recent, and
                    // the Library comes back saying so instead of closing on nothing.
                    LOG_WARN("Library pick cannot be read: %s", pick.c_str());
                    gsbrowser::forget_recent(pick);
                    gsbrowser::show_notice("Could not open " + GetPlyFilename(pick));
                    gsbrowser::request_show();
                }
            }
            if (gsbrowser::take_other_files()) OpenLoadDialog();
            if (gsbrowser::take_add_folder()) ChooseBrowserFolder();
            // The Library shows flat (or in 3D, its grid switch on): borrow that mode,
            // hand the old one back.
            int32_t flat = -1, mode3d = -1;
            for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
                if (!xr.renderingModeIsRequestable[i]) continue;
                if (flat < 0 && !xr.renderingModeDisplay3D[i]) flat = (int32_t)i;
                if (mode3d < 0 && xr.renderingModeDisplay3D[i]) mode3d = (int32_t)i;
            }
            gsbrowser::update_mode_borrow(g_input.currentRenderingMode, flat, mode3d, [](uint32_t mode) {
                g_input.currentRenderingMode = mode;
                g_input.renderingModeChangeRequested = true;
            });
            {
                // Hover, for the page and the viewer chrome (tooltips, auto-hide): the
                // pointer is polled (the view has no tracking area), and handed on only
                // when it moved, so it never undoes a click's position.
                static float s_lastX = -1.0f, s_lastY = -1.0f;
                static bool s_lastIn = false;
                float bx = 0, by = 0;
                const bool in = g_window != nil && [g_window isKeyWindow] &&
                                BrowserPointFromView(g_metalView, [g_window mouseLocationOutsideOfEventStream], bx, by);
                if (in && (!s_lastIn || bx != s_lastX || by != s_lastY)) {
                    gsbrowser::pointer_move(bx, by);
                    gsbrowser::chrome_poke();
                } else if (!in && s_lastIn) {
                    gsbrowser::pointer_leave();
                }
                s_lastIn = in;
                s_lastX = bx;
                s_lastY = by;
            }
            if (gsbrowser::showing()) {
                cursor.setPointerUV(-1.0f, -1.0f);  // off the canvas: the OS cursor, no depth cursor
                browserHeldCursor = true;
            } else if (browserHeldCursor) {
                browserHeldCursor = false;
                if (!cursorAdopt.scripted()) cursor.clearPointerUV();  // the window's pointer again
            }
        }

        // Handle drag-and-drop load
        if (!g_input.pendingLoadPath.empty()) {
            std::string p = g_input.pendingLoadPath;
            g_input.pendingLoadPath.clear();
            if (ValidateSceneFile(p)) {
                LOG_INFO("Loading dropped scene: %s", p.c_str());
                StartSceneLoad(p, true, ToastCouldNotOpen);
            }
        }

        // Handle Auto-Orbit toggle (M key or button)
        if (g_input.animateToggleRequested) {
            g_input.animateToggleRequested = false;
            g_input.animateEnabled = !g_input.animateEnabled;
            g_input.lastInputTimeSec = NowSec(); // don't snap-start
        }

        // The move between viewpoints: a camera-rig move unwinds the scene orbit it
        // started from.
        // Under DXR_GS_VIEW_PROBE a capture stalls the loop for a few hundred ms;
        // step the move at a fixed 1/30 s so a captured frame is mid-move.
        static const bool s_viewProbeClock = getenv("DXR_GS_VIEW_PROBE") != nullptr;
        g_views.Tick(s_viewProbeClock ? std::min(deltaTime, 1.0f / 30.0f) : deltaTime,
                     g_cameraRigActive && g_camRig.valid, g_input.yaw, g_input.pitch);

        // UpdateCameraMovement consumes resetViewRequested, so sample it first.
        const bool resetThisFrame = g_input.resetViewRequested;
        if (resetThisFrame) gsbrowser::chrome_note_reset();  // the "View reset" chip
        UpdateCameraMovement(g_input, deltaTime, xr.displayHeightM);
        if (g_roamActive) RoamStep(resetThisFrame, deltaTime);
        // One point, one easing: this moves the orbit centre, the pivot plane
        // and the convergence together, because they are the same point.
        StepFocusEase();

        if (resetThisFrame) {
            // Land any in-flight refit on the reset target, so the animation
            // cannot drag the base back off what Space just restored.
            g_fitTransition.start(g_fitVHeight, g_fitVHeight, 0.0f);
        } else {
            // Re-derive the base against the viewport the runtime resolved
            // (published from the previous frame's locate) and advance the move.
            RefitForViewport(deltaTime);
        }

        // Handle rendering mode change (V=cycle, 0-3=direct, Mode button, or the
        // startup default-mode request) through the dxr::ModeSwitch sequencer:
        // it eases g_input.viewParams.ipdFactor around the switch and fires the
        // request on the right frame. Held until the session is running so the
        // request reaches a begun session (this handler runs before PollEvents).
        if (!g_modeSwitchConfigured) {
            g_modeSwitch.configure(0.18f, dxr::ModeSwitchEasing::SmoothStep);
            g_modeSwitchConfigured = true;
        }
        {
            g_depthMemory.sync(g_input.viewParams);
            const float steady = g_input.viewParams.steadyIpdFactor;
            auto vcOf = [&](uint32_t m) -> uint32_t {
                return (m < xr.renderingModeCount && xr.renderingModeViewCounts[m] > 0)
                           ? xr.renderingModeViewCounts[m] : 1;
            };
            if (g_input.renderingModeChangeRequested && xr.sessionRunning &&
                xr.pfnRequestDisplayRenderingModeEXT && xr.session != XR_NULL_HANDLE) {
                g_input.renderingModeChangeRequested = false;
                const uint32_t target = g_input.currentRenderingMode;
                if (target == g_msLastMode) {
                    // Startup / re-assert / same mode: fire directly, no ramp.
                    xr.pfnRequestDisplayRenderingModeEXT(xr.session, target);
                    g_msLastMode = target;
                } else {
                    const float curIpd = g_modeSwitch.active() ? g_modeSwitch.ipd() : steady;
                    g_modeSwitch.request(target, vcOf(target), g_msLastMode, vcOf(g_msLastMode),
                                         curIpd, steady);
                }
            }
            if (g_modeSwitch.active()) {
                float ipd = steady; bool fire = false; uint32_t mode = g_msLastMode;
                g_modeSwitch.update(deltaTime, &ipd, &fire, &mode);
                g_input.viewParams.ipdFactor = ipd;
                if (fire && xr.pfnRequestDisplayRenderingModeEXT && xr.session != XR_NULL_HANDLE) {
                    xr.pfnRequestDisplayRenderingModeEXT(xr.session, mode);
                    g_msLastMode = mode;
                }
            } else {
                g_input.viewParams.ipdFactor = steady;
            }
        }

        PollEvents(xr);

        if (xr.sessionRunning) {
            XrFrameState frameState;
            if (BeginFrame(xr, frameState)) {
                std::vector<XrCompositionLayerProjectionView> projectionViews;
                bool rendered = false;
                // The Library's page and the viewer chrome: one HUD layer over everything,
                // at the window's pixel size (its UI scale is the backing scale factor).
                // Laid out BEFORE the projection: the Library's 3D grid is drawn there, in
                // place of the scene (gsbrowser::render_grid_3d below).
                XrCompositionLayerWindowSpaceDXR browserLayer = {};
                bool browserOn = false;
                if (g_metalView != nil && g_window != nil) {
                    const CGFloat bs = g_window.backingScaleFactor > 0 ? g_window.backingScaleFactor : 1.0;
                    const NSSize vs = g_metalView.bounds.size;
                    const uint32_t hw = (uint32_t)lround(vs.width * bs), hh = (uint32_t)lround(vs.height * bs);
                    const gsbrowser::ViewerState viewer = BuildViewerState(xr);
                    std::vector<gsbrowser::ViewerPress> presses;
                    browserOn = gsbrowser::render(&browserLayer, hw, hh, (float)bs, &viewer, &presses);
                    for (const gsbrowser::ViewerPress &press : presses) HandleViewerPress(xr, press);
                }

                if (frameState.shouldRender) {
                    XrViewLocateInfo locateInfo = {XR_TYPE_VIEW_LOCATE_INFO};
                    locateInfo.viewConfigurationType = xr.viewConfigType;
                    locateInfo.displayTime = frameState.predictedDisplayTime;
                    locateInfo.space = xr.localSpace;

                    XrViewState viewState = {XR_TYPE_VIEW_STATE};
                    XrViewEyeTrackingStateDXR eyeTrackingState = {};
                    eyeTrackingState.type = (XrStructureType)XR_TYPE_VIEW_EYE_TRACKING_STATE_DXR;
                    viewState.next = &eyeTrackingState;

                    // Clean +Y-up world camera pose (no Y-mirror — the GsRenderer now
                    // owns the Vulkan Y-down flip at its view stage; see updateUniforms).
                    // On the CAMERA rig the rig pose is the capture camera's REST pose and
                    // never the orbit: a drag turns the scene (see mouseDragged), so feeding
                    // yaw/pitch here as well would double-apply the rotation.
                    const bool camRig = g_cameraRigActive && g_camRig.valid;
                    XrPosef cameraPose;
                    // The opening rig's pose for the Library's picture (gs_thumbnail.h): no
                    // chrome shift, and on the camera rig the pair's head centre with no rest
                    // anchor (its viewer is centred).
                    XrPosef thumbPose;
                    // Does the ACTIVE mode render one view or a pair? Known before the
                    // locate (it is a property of the mode, not of the result), and the
                    // camera rig's pose depends on it: a pair straddles the head centre,
                    // a single view IS the photograph. Same expression the post-locate
                    // monoMode uses.
                    const bool camMonoMode =
                        (xr.renderingModeCount > 0 &&
                         g_input.currentRenderingMode < xr.renderingModeCount)
                            ? !xr.renderingModeDisplay3D[g_input.currentRenderingMode]
                            : false;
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
                        quat_from_yaw_pitch(g_input.yaw, g_input.pitch, &cameraPose.orientation);
                        cameraPose.position = {g_input.cameraPosX, g_input.cameraPosY, g_input.cameraPosZ};
                        thumbPose = cameraPose;
                        // Centre the scene in the rect the chrome leaves (common/splat_safe_area.h):
                        // the content moves by (dx, dy) on the display plane, so the rig moves by
                        // minus that along its own right / up axes. z is untouched, and the orbit
                        // still turns about the scene centre, which stays on the safe centre.
                        // Display rig only: the camera rig's rest view IS the photograph (its
                        // frustum comes from the capture intrinsics), and shifting it off the
                        // capture camera would trade a correct picture for a centred one.
                        NSSize vs = g_window ? [[g_window contentView] bounds].size
                                             : NSMakeSize(g_windowW, g_windowH);
                        if (vs.width > 0.0 && vs.height > 0.0) {
                            const gsdemo::SafeArea& sa = g_safeGlide.Update(g_fitSafe, deltaTime);
                            float dx = 0.0f, dy = 0.0f;
                            gsdemo::SafeOffset(sa,
                                               g_input.viewParams.virtualDisplayHeight /
                                                   g_input.viewParams.scaleFactor,
                                               (float)(vs.width / vs.height), dx, dy);
                            if (dx != 0.0f || dy != 0.0f) {
                                float ox, oy, oz;
                                quat_rotate_vec3(cameraPose.orientation, -dx, -dy, 0.0f, &ox, &oy, &oz);
                                cameraPose.position.x += ox;
                                cameraPose.position.y += oy;
                                cameraPose.position.z += oz;
                            }
                        }
                    }
                    const float rigVH =
                        g_input.viewParams.virtualDisplayHeight / g_input.viewParams.scaleFactor;
                    // Canvas aspect the runtime will derive the horizontal FOV from.
                    const float canvasAspect =
                        (g_windowH > 0) ? ((float)g_windowW / (float)g_windowH) : 1.0f;

                    // XR_DXR_view_rig (#396 W7): chain the display rig so the runtime
                    // owns the window resolve + off-axis Kooima and returns render-ready
                    // XrView{pose, fov}. The raw channel (behind eye-tracking state)
                    // carries display-space eyes for the HUD readout.
                    const bool useRig =
                        xr.hasViewRigExt && xr.displayWidthM > 0 && xr.displayHeightM > 0;
                    XrDisplayRigDXR displayRig = {XR_TYPE_DISPLAY_RIG_DXR};
                    XrCameraRigDXR  camRigDesc  = {XR_TYPE_CAMERA_RIG_DXR};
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
                        // the baseline by a nominal 63 mm face because the runtime scales
                        // the TRACKED eye spread; metersToVirtual is 1 because a lifted
                        // scene is already metric.
                        camRigDesc.pose = cameraPose;
                        // The block's dxr.* are ABSOLUTE scalars the producer chose,
                        // multiplied onto the measured-IPD scaling and the user's own
                        // depth control. Never normalised against convergence.
                        camRigDesc.ipdFactor = g_camRig.IpdScale(g_camRigMeasuredIpdM) *
                                               g_camRig.dxrIpdFactor *
                                               g_input.viewParams.ipdFactor;
                        camRigDesc.parallaxFactor = g_camRig.dxrParallaxFactor *
                                                    g_input.viewParams.parallaxFactor *
                                                    (g_roamActive ? g_roamEyeScale : 1.0f);
                        camRigDesc.convergenceDiopters = g_camRig.ConvergenceDiopters();
                        camRigDesc.verticalFov = g_camRig.VerticalFovRad(canvasAspect);
                        camRigDesc.metersToVirtual = 1.0f;
                        locateInfo.next = &camRigDesc;
                        eyeTrackingState.next = &viewRigRaw;
                    } else if (useRig) {
                        displayRig.pose = cameraPose;
                        displayRig.virtualDisplayHeight = rigVH;
                        displayRig.ipdFactor = g_input.viewParams.ipdFactor * g_displayFileIpd;
                        displayRig.parallaxFactor = g_input.viewParams.parallaxFactor * g_displayFileParallax;
                        displayRig.perspectiveFactor = g_input.viewParams.perspectiveFactor;
                        locateInfo.next = &displayRig;
                        eyeTrackingState.next = &viewRigRaw;
                    }

                    // A move between viewpoints (gs_viewpoints.h): the descriptor glides
                    // from the one submitted last, through the shared interpolator.
                    if (useRig) {
                        const dxr_rig live = camRig ? GsDxrRigFromCamera(camRigDesc)
                                                    : GsDxrRigFromDisplay(displayRig);
                        dxr_rig out;
                        if (g_views.Filter(live, &out)) {
                            if (out.type == DXR_RIG_CAMERA) GsDxrRigToCamera(out, camRigDesc);
                            else GsDxrRigToDisplay(out, displayRig);
                        }
                        static const bool s_viewProbeLog = getenv("DXR_GS_VIEW_PROBE") != nullptr;
                        if (s_viewProbeLog && g_views.trans.Active() && (g_frameCount % 3) == 0) {
                            const dxr_pose& p = out.type == DXR_RIG_DISPLAY ? out.u.display.pose : out.u.camera.pose;
                            LOG_INFO("viewpoint move: frame %llu %s pos (%.2f %.2f %.2f) q (%.3f %.3f %.3f %.3f) "
                                     "%s %.4f ipd %.3f spread %.2f",
                                     (unsigned long long)g_frameCount, out.type == DXR_RIG_DISPLAY ? "display" : "camera",
                                     p.position.x, p.position.y, p.position.z, p.orientation.x, p.orientation.y,
                                     p.orientation.z, p.orientation.w,
                                     out.type == DXR_RIG_DISPLAY ? "vH" : "dpt",
                                     out.type == DXR_RIG_DISPLAY ? out.u.display.virtual_display_height
                                                                 : out.u.camera.inv_convergence_distance,
                                     out.type == DXR_RIG_DISPLAY ? out.u.display.ipd_factor : out.u.camera.ipd_factor,
                                     g_views.trans.IpdScale());
                            if (out.type == DXR_RIG_CAMERA)
                                LOG_INFO("viewpoint move:   htan %.4f m2v %.3f parallax %.3f | live pos (%.2f %.2f %.2f) "
                                         "q (%.3f %.3f %.3f %.3f) dpt %.4f yaw %.3f pitch %.3f",
                                         out.u.camera.half_tan_vfov, out.u.camera.m2v, out.u.camera.parallax_factor,
                                         live.u.camera.pose.position.x, live.u.camera.pose.position.y,
                                         live.u.camera.pose.position.z, live.u.camera.pose.orientation.x,
                                         live.u.camera.pose.orientation.y, live.u.camera.pose.orientation.z,
                                         live.u.camera.pose.orientation.w, live.u.camera.inv_convergence_distance,
                                         g_input.yaw, g_input.pitch);
                        }
                    }

                    uint32_t runtimeViewCount = xr.maxViewCount > 0 ? xr.maxViewCount : 2;
                    if (runtimeViewCount > 8) runtimeViewCount = 8;
                    XrView views[8] = {};
                    for (uint32_t v = 0; v < runtimeViewCount; v++) views[v].type = XR_TYPE_VIEW;

                    cursor.chain(locateInfo, viewState);
                    XrResult locResult = xrLocateViews(xr.session, &locateInfo, &viewState,
                        runtimeViewCount, &runtimeViewCount, views);
                    if (XR_SUCCEEDED(locResult) &&
                        (viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) &&
                        (viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {

                        // --- Per-frame mode metadata ---
                        uint32_t modeViewCount = (xr.renderingModeCount > 0 && g_input.currentRenderingMode < xr.renderingModeCount)
                            ? xr.renderingModeViewCounts[g_input.currentRenderingMode] : 2u;
                        if (modeViewCount < 1) modeViewCount = 1;
                        if (modeViewCount > runtimeViewCount) modeViewCount = runtimeViewCount;
                        bool display3D = (xr.renderingModeCount > 0)
                            ? xr.renderingModeDisplay3D[g_input.currentRenderingMode] : true;
                        bool monoMode = !display3D;
                        uint32_t tileColumns = (xr.renderingModeCount > 0 && xr.renderingModeTileColumns[g_input.currentRenderingMode] > 0)
                            ? xr.renderingModeTileColumns[g_input.currentRenderingMode]
                            : (monoMode ? 1u : 2u);
                        uint32_t tileRows = (xr.renderingModeCount > 0 && xr.renderingModeTileRows[g_input.currentRenderingMode] > 0)
                            ? xr.renderingModeTileRows[g_input.currentRenderingMode]
                            : 1u;

                        int eyeCount = monoMode ? 1 : (int)modeViewCount;

                        // runtime#1486 INV-3.1: eyeCount is what gets RENDERED (the
                        // layer itself carries every located view — ADR-041, see
                        // the projectionViews sizing below), so it is the single place to reconcile the counts that can
                        // disagree: the active mode's view count, the count xrLocateViews
                        // returned (modeViewCount is already clamped to it above), and
                        // the number of tiles the swapchain atlas actually has. Never submit more
                        // views than any of them; never drop to 0 (that blanks the
                        // display) — floor is 1. One-shot log per distinct
                        // disagreement, never per-frame.
                        {
                            const uint32_t sliceCap = (tileColumns ? tileColumns : 1u) *
                                                      (tileRows ? tileRows : 1u);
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

                        // Depth-aware cursor: the views just located (render-ready,
                        // in the world the splats live in) are what the NEXT frame's
                        // footprint rays are fired through, so describe this frame's
                        // rig, near cull and model transform alongside them.
                        cursor.afterLocate(views, (uint32_t)eyeCount);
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
                            if (camRig && (SceneOrbitYaw() != 0.0f || SceneOrbitPitch() != 0.0f)) {
                                float sceneM[16];
                                g_camRig.SceneOrbitMatrix(SceneOrbitYaw(), SceneOrbitPitch(), sceneM);
                                cs.hasModel = gsdemo::InvertAffine(sceneM, cs.cloudFromLocate);
                            }
                        }
                        if (cursorAdopt.endFrame(cursor)) LOG_INFO("%s", cursorAdopt.summary());

                        // HUD eye readout. Under the rig, views[] carries render-ready
                        // WORLD eyes, so the display-space eyes come from the raw channel
                        // (XrViewDisplayRawDXR); without the rig, fall back to views[].
                        // The same raw channel carries the canvas the runtime
                        // RESOLVED for this locate — the viewport the auto-fit
                        // must frame against. RefitForViewport picks it up next
                        // tick and re-derives the base if the aspect moved.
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
                            if (!(tr.canvasWidthM > 0.0f) && xr.displayPixelWidth > 0 && xr.displayPixelHeight > 0) {
                                tr.canvasWidthM = xr.displayWidthM * (float)g_windowW / (float)xr.displayPixelWidth;
                                tr.canvasHeightM = xr.displayHeightM * (float)g_windowH / (float)xr.displayPixelHeight;
                            }
                            tr.nominalZ = xr.nominalViewerZ > 0.0f ? xr.nominalViewerZ : 0.5f;
                            tr.cameraNearM = kGsCameraRigNearM;
                            tr.cameraFarM = kGsCameraRigFarM;
                            g_thumb.offerRig(tr);
                        }
                        if (useRig) {
                            g_autoFitCanvas.PublishFromRaw(
                                viewRigRaw.canvasSizeMeters.width,
                                viewRigRaw.canvasSizeMeters.height,
                                viewRigRaw.canvasRectPx.extent.width,
                                viewRigRaw.canvasRectPx.extent.height);
                        }

                        if (useRig && viewRigRaw.eyeCountOutput > 0) {
                            for (uint32_t v = 0; v < viewRigRaw.eyeCountOutput && v < 8; v++) {
                                xr.eyePositions[v][0] = viewRigRaw.rawEyes[v].x;
                                xr.eyePositions[v][1] = viewRigRaw.rawEyes[v].y;
                                xr.eyePositions[v][2] = viewRigRaw.rawEyes[v].z;
                            }
                            // The raw channel is the only place the UNSCALED eye spread
                            // appears, and it is what the camera rig's absolute ipdFactor
                            // is a multiplier on. Measured once per locate (it tracks a
                            // real face), used on the next — one frame of lag on a number
                            // that barely moves, versus a nominal that is simply wrong
                            // (this sim display reports 60 mm, not 63).
                            if (viewRigRaw.eyeCountOutput >= 2) {
                                const float dx = viewRigRaw.rawEyes[1].x - viewRigRaw.rawEyes[0].x;
                                const float dy = viewRigRaw.rawEyes[1].y - viewRigRaw.rawEyes[0].y;
                                const float dz = viewRigRaw.rawEyes[1].z - viewRigRaw.rawEyes[0].z;
                                const float sep = sqrtf(dx * dx + dy * dy + dz * dz);
                                if (sep > 1.0e-4f) g_camRigMeasuredIpdM = sep;
                            }
                        } else {
                            for (uint32_t v = 0; v < modeViewCount && v < 8; v++) {
                                xr.eyePositions[v][0] = views[v].pose.position.x;
                                xr.eyePositions[v][1] = views[v].pose.position.y;
                                xr.eyePositions[v][2] = views[v].pose.position.z;
                            }
                        }
                        xr.isEyeTracking = (eyeTrackingState.isTracking == XR_TRUE);
                        xr.activeEyeTrackingMode = (uint32_t)eyeTrackingState.activeMode;

                        // Per-view extent driven entirely by the current rendering
                        // mode's view_scale and the live window size. Atlas dims
                        // (used for the projection viewport per eye and for the 'I'
                        // capture region) follow as cols × renderW × rows × renderH.
                        // The swapchain was sized at creation time to fit the
                        // largest atlas of a window that fills the display;
                        // ClampTileToAtlas covers a larger one.
                        float scaleX = (xr.renderingModeCount > 0 && g_input.currentRenderingMode < xr.renderingModeCount) ? xr.renderingModeScaleX[g_input.currentRenderingMode] : 1.0f;
                        float scaleY = (xr.renderingModeCount > 0 && g_input.currentRenderingMode < xr.renderingModeCount) ? xr.renderingModeScaleY[g_input.currentRenderingMode] : 1.0f;
                        uint32_t renderW = (uint32_t)((double)g_windowW * scaleX);
                        uint32_t renderH = (uint32_t)((double)g_windowH * scaleY);
                        if (renderW == 0) renderW = 1;
                        if (renderH == 0) renderH = 1;
                        gsdemo::ClampTileToAtlas(renderW, renderH, tileColumns, tileRows, xr.swapchain.width, xr.swapchain.height);
                        g_renderW = renderW; g_renderH = renderH;

                        // --- Consume the runtime's render-ready XrView{pose, fov} (#396 W7) ---
                        // The runtime owns the off-axis Kooima (window resolve included); the
                        // app keeps only the clip policy (fov is clip-independent). near =
                        // ez - vH, far = ez + far_offset, where ez = rig-local eye Z
                        // (RigLocalEyeZ == the display-space eye Z display3d used to resolve).
                        // Transparent-bg (Ctrl+T) clamps far to the ZDP (foreground-only);
                        // opaque pushes it to ~infinity (1000·vH). The view matrix is the
                        // plain clean-frame mat4_view_from_xr_pose — GsRenderer owns the
                        // Vulkan Y-down flip at its view stage. eyeViews[] is just a per-view
                        // container so the projection/render loops below stay unchanged.
                        std::vector<Display3DView> eyeViews((size_t)eyeCount);
                        bool hasKooima = useRig;
                        if (useRig) {
                            // Mono: collapse the active views to their centroid (pose + fov).
                            std::vector<XrView> srcViews;
                            if (monoMode && modeViewCount >= 1) {
                                XrView cv = views[0];
                                XrVector3f c = {0, 0, 0};
                                XrFovf f = {0, 0, 0, 0};
                                for (uint32_t v = 0; v < modeViewCount; v++) {
                                    c.x += views[v].pose.position.x;
                                    c.y += views[v].pose.position.y;
                                    c.z += views[v].pose.position.z;
                                    f.angleLeft  += views[v].fov.angleLeft;
                                    f.angleRight += views[v].fov.angleRight;
                                    f.angleUp    += views[v].fov.angleUp;
                                    f.angleDown  += views[v].fov.angleDown;
                                }
                                float inv = 1.0f / (float)modeViewCount;
                                cv.pose.position = {c.x * inv, c.y * inv, c.z * inv};
                                cv.fov = {f.angleLeft * inv, f.angleRight * inv,
                                          f.angleUp * inv, f.angleDown * inv};
                                srcViews.assign(1, cv);
                            } else {
                                for (int e = 0; e < eyeCount; e++)
                                    srcViews.push_back(views[e < (int)runtimeViewCount ? e : 0]);
                            }

                            float camShiftU = 0.0f, camShiftV = 0.0f;
                            if (camRig) {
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
                                if (!g_roamActive) {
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
                                    // Points vs pixels (Retina, mixed-scale desktops):
                                    // canvasRectPx is in the runtime's pixel space —
                                    // BACKING pixels of the screen the window is on, not
                                    // AppKit points — and the runtime turns it into metres
                                    // with ONE scale, canvasSizeMeters / canvasRectPx.extent
                                    // (= displaySizeMeters / its display pixel count). So
                                    // the canvas centre is divided by the pixel count THAT
                                    // scale implies, not by an independently sourced one:
                                    // if the panel's native mode and the screen's backing
                                    // store ever disagree (a "looks like" scaled mode), the
                                    // offset still lands in the very frame the rig
                                    // measures its eye in. When the runtime reports no
                                    // canvas metres, fall back to displayPixelWidth/Height,
                                    // which is what the runtime divides by in that case.
                                    uint32_t pxW = xr.displayPixelWidth, pxH = xr.displayPixelHeight;
                                    if (cr.extent.width > 0 && cr.extent.height > 0 &&
                                        viewRigRaw.canvasSizeMeters.width > 0.0f &&
                                        viewRigRaw.canvasSizeMeters.height > 0.0f) {
                                        const float impliedW = xr.displayWidthM * (float)cr.extent.width /
                                                               viewRigRaw.canvasSizeMeters.width;
                                        const float impliedH = xr.displayHeightM * (float)cr.extent.height /
                                                               viewRigRaw.canvasSizeMeters.height;
                                        // Sanity: a backing/native mismatch is a factor
                                        // of ~1-2; anything wilder (a rotated or zone
                                        // canvas the runtime describes differently) keeps
                                        // the display-info count.
                                        auto plausible = [](float implied, uint32_t info) {
                                            return implied >= 1.0f &&
                                                   (info == 0 || (implied > 0.25f * (float)info &&
                                                                  implied < 4.0f * (float)info));
                                        };
                                        if (plausible(impliedW, xr.displayPixelWidth) &&
                                            plausible(impliedH, xr.displayPixelHeight)) {
                                            pxW = (uint32_t)lroundf(impliedW);
                                            pxH = (uint32_t)lroundf(impliedH);
                                        }
                                        static uint32_t s_restPxLoggedW = 0, s_restPxLoggedH = 0;
                                        if (pxW != s_restPxLoggedW || pxH != s_restPxLoggedH) {
                                            s_restPxLoggedW = pxW;
                                            s_restPxLoggedH = pxH;
                                            LOG_INFO("Camera rig rest anchor: canvas pixel space = %ux%u px across the "
                                                     "panel (display info says %ux%u; runtime canvas %dx%d px = %.4fx%.4f m)",
                                                     pxW, pxH, xr.displayPixelWidth, xr.displayPixelHeight,
                                                     cr.extent.width, cr.extent.height,
                                                     viewRigRaw.canvasSizeMeters.width, viewRigRaw.canvasSizeMeters.height);
                                        }
                                    }
                                    float offX = 0.0f, offY = 0.0f, canvasCx = 0.0f, canvasCy = 0.0f;
                                    if (GsRestOffsetFromCanvas(restEyeX, restEyeY, cr.offset.x, cr.offset.y,
                                                               cr.extent.width, cr.extent.height, pxW, pxH,
                                                               xr.displayWidthM, xr.displayHeightM,
                                                               &offX, &offY, &canvasCx, &canvasCy)) {
                                        // Not while a viewpoint move is in flight: the locate then
                                        // answers the INTERPOLATED descriptor (whose parallax can be
                                        // hundreds of times the rig's), not this rig's.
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
                            }
                            // One-shot: what we DECLARED vs what came back. The camera
                            // rig lives or dies on the returned frustum matching the
                            // photo's, and a silent aspect disagreement is exactly the
                            // "wrong zoom" this rig exists to prevent.
                            if (camRig) {
                                static bool s_fovLogged = false;
                                if (!s_fovLogged && eyeCount > 0) {
                                    s_fovLogged = true;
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
                            float camSceneOrbit[16];
                            const bool camOrbiting =
                                camRig && (SceneOrbitYaw() != 0.0f || SceneOrbitPitch() != 0.0f);
                            if (camOrbiting)
                                g_camRig.SceneOrbitMatrix(SceneOrbitYaw(), SceneOrbitPitch(), camSceneOrbit);

                            for (int eye = 0; eye < eyeCount; eye++) {
                                const XrView& sv = srcViews[eye];
                                float near_z, far_z;
                                XrFovf fov = sv.fov;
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
                                    // there is no virtual display to anchor them to. FAR is
                                    // deliberately far past any content (a deconverged lift
                                    // puts the sky at the depth worker's cap); a splat
                                    // rasteriser sorts rather than depth-tests, so the huge
                                    // near:far ratio costs no precision. Transparent mode
                                    // still clips at the ZDP, which here is the pivot.
                                    near_z = g_views.CameraNear(kGsCameraRigNearM);
                                    far_z  = g_transparentBg ? g_camRig.pivotM : kGsCameraRigFarM;
                                } else {
                                    // A viewpoint move: the planes of the submitted descriptor.
                                    XrPosef clipPose = cameraPose;
                                    float clipVH = rigVH;
                                    dxr_pose mp;
                                    if (g_views.DisplayClip(&mp, &clipVH))
                                        clipPose = {{mp.orientation.x, mp.orientation.y, mp.orientation.z, mp.orientation.w},
                                                    {mp.position.x, mp.position.y, mp.position.z}};
                                    float ez = RigLocalEyeZ(clipPose, sv.pose.position);
                                    near_z = (ez - clipVH > 1.0e-4f) ? (ez - clipVH) : 1.0e-4f;
                                    far_z  = g_transparentBg ? ez : (ez + 1000.0f * clipVH);
                                }
                                if (far_z < near_z + 1.0e-4f) far_z = near_z + 1.0e-4f;
                                mat4_view_from_xr_pose(eyeViews[eye].view_matrix, sv.pose);
                                if (camOrbiting) {
                                    // view * scene: the drag's rotation is a MODEL transform
                                    // folded into the view matrix (this renderer has no
                                    // separate model stage). It is rigid, so the gaussian
                                    // covariances rotate with it correctly.
                                    float combined[16];
                                    mat4_multiply(combined, eyeViews[eye].view_matrix, camSceneOrbit);
                                    memcpy(eyeViews[eye].view_matrix, combined, sizeof(combined));
                                }
                                mat4_from_xr_fov(eyeViews[eye].projection_matrix, fov, near_z, far_z);
                                eyeViews[eye].fov = fov;
                                eyeViews[eye].eye_world = sv.pose.position;
                                eyeViews[eye].orientation = sv.pose.orientation;
                                eyeViews[eye].eye_display = {0.0f, 0.0f,
                                    camRig ? g_camRig.pivotM
                                           : RigLocalEyeZ(cameraPose, sv.pose.position)};
                                eyeViews[eye].near_z = near_z;
                                eyeViews[eye].far_z = far_z;
                            }
                        }

                        // Double-click focus: ray from CENTER physical eyes through the
                        // physical mouse location on the display surface, pick nearest splat,
                        // then smoothly move & re-orient the virtual display to face back
                        // along the ray.
                        // Double-click picks a splat on BOTH rigs; what it then does
                        // differs, because the two rigs mean different things by
                        // "focus". The DISPLAY rig moves its orbit centre there (and
                        // the display with it). The CAMERA rig moves the focus point —
                        // so the pivot plane and the convergence follow it — and leaves
                        // the camera exactly where it is: the viewpoint is the
                        // photograph's and is not the user's to move (camera.ts, "the
                        // window is FIXED in space").
                        if (g_input.teleportRequested && useRig) {
                            g_input.teleportRequested = false;
                            NSSize viewSize = [[g_window contentView] bounds].size;
                            float ndcX = 2.0f * g_input.teleportMouseX / (float)viewSize.width - 1.0f;
                            // Cocoa locationInWindow has y=0 at the BOTTOM of the window.
                            // OpenGL/+Y-up NDC also has y=-1 at the bottom, so this maps
                            // directly with no negation. (The Windows demo negates because
                            // Win32 mouse y=0 is at the TOP.)
                            float ndcY = 2.0f * g_input.teleportMouseY / (float)viewSize.height - 1.0f;

                            // Center-eye pick view reconstructed from the render-ready rig
                            // views: average the active eye poses + fovs into a symmetric
                            // center frustum in the clean +Y-up world frame the splats live
                            // in (no Y flip — the pick ray must match the world, not the
                            // Vulkan raster). A well-conditioned near/far (the ray is a full
                            // line). pickClipFar in transparent mode is the ZDP = rig-local
                            // center eye Z, matching the old centerView.eye_display.z.
                            XrVector3f cpos = {0, 0, 0};
                            XrFovf cfov = {0, 0, 0, 0};
                            for (int e = 0; e < eyeCount; e++) {
                                cpos.x += eyeViews[e].eye_world.x;
                                cpos.y += eyeViews[e].eye_world.y;
                                cpos.z += eyeViews[e].eye_world.z;
                                cfov.angleLeft  += eyeViews[e].fov.angleLeft;
                                cfov.angleRight += eyeViews[e].fov.angleRight;
                                cfov.angleUp    += eyeViews[e].fov.angleUp;
                                cfov.angleDown  += eyeViews[e].fov.angleDown;
                            }
                            float invE = 1.0f / (float)eyeCount;
                            XrPosef cpose;
                            cpose.position = {cpos.x * invE, cpos.y * invE, cpos.z * invE};
                            cpose.orientation = cameraPose.orientation;
                            cfov = {cfov.angleLeft * invE, cfov.angleRight * invE,
                                    cfov.angleUp * invE, cfov.angleDown * invE};
                            float ez = RigLocalEyeZ(cameraPose, cpose.position);
                            float pickNear, pickFar;
                            if (camRig) {
                                pickNear = kGsCameraRigNearM;
                                pickFar  = kGsCameraRigFarM;
                            } else {
                                pickNear = (ez - rigVH > 1.0e-4f) ? (ez - rigVH) : 1.0e-4f;
                                pickFar  = ez + 1000.0f * rigVH;
                            }
                            float pickView[16], pickProj[16];
                            mat4_view_from_xr_pose(pickView, cpose);
                            // The click landed on an ORBITED scene, so the ray has to be
                            // unprojected through the same transform the renderer used,
                            // or it picks whatever was at those pixels before the drag.
                            if (camRig && (SceneOrbitYaw() != 0.0f || SceneOrbitPitch() != 0.0f)) {
                                float sceneM[16], combined[16];
                                g_camRig.SceneOrbitMatrix(SceneOrbitYaw(), SceneOrbitPitch(), sceneM);
                                mat4_multiply(combined, pickView, sceneM);
                                memcpy(pickView, combined, sizeof(combined));
                            }
                            mat4_from_xr_fov(pickProj, cfov, pickNear, pickFar);

                            XrVector3f rayOriginV, rayDirV;
                            display3d_unproject_ndc_to_ray(ndcX, ndcY,
                                pickView, pickProj, &rayOriginV, &rayDirV);

                            float rayOrigin[3] = {rayOriginV.x, rayOriginV.y, rayOriginV.z};
                            float rayDir[3]    = {rayDirV.x,    rayDirV.y,    rayDirV.z};
                            float hitPos[3];
                            // Only recenter on visible splats: reject any in front of the
                            // near plane (pickNear), and — in transparent/foreground mode —
                            // behind the ZDP (ez). Opaque mode shows everything behind the
                            // display, so no far reject there. A full miss returns false.
                            float pickClipFar = camRig ? (g_transparentBg ? g_camRig.pivotM : 0.0f)
                                                       : (g_transparentBg ? ez : 0.0f);
                            if (g_gsRenderer.pickGaussian(rayOrigin, rayDir, hitPos, 100.0f,
                                                          pickView,
                                                          pickNear, pickClipFar)) {
                              if (camRig) {
                                // Camera rig: move the FOCUS, not the camera. The pivot
                                // plane and the convergence follow it because they are
                                // the same point, and the easing makes that a glide.
                                SetFocusTargetWorld(hitPos[0], hitPos[1], hitPos[2],
                                                    "double-click");
                              } else {
                                // Both endpoints stored in the clean +Y-up WORLD frame (the
                                // same frame as g_input.cameraPosX/Y/Z and the splats) so the
                                // slerp interpolates consistently.
                                XrPosef fromWorld;
                                fromWorld.orientation = cameraPose.orientation;
                                fromWorld.position = {g_input.cameraPosX, g_input.cameraPosY, g_input.cameraPosZ};
                                XrPosef target;
                                target.position = {hitPos[0], hitPos[1], hitPos[2]};
                                target.orientation = cameraPose.orientation;
                                g_input.transitionFrom = fromWorld;
                                g_input.transitionTo = target;
                                g_input.transitionT = 0.0f;
                                g_input.transitioning = true;
                                LOG_INFO("Focus on splat (%.3f, %.3f, %.3f)",
                                    hitPos[0], hitPos[1], hitPos[2]);
                              }
                            }
                        } else if (g_input.teleportRequested) {
                            g_input.teleportRequested = false; // consume without Kooima
                        }

                        rendered = true;
                        uint32_t imageIndex;
                        if (AcquireSwapchainImage(xr, imageIndex)) {
                            // ADR-041 (runtime#1612): the layer carries EVERY located
                            // view; only [0, eyeCount) are rendered and the tail is
                            // aliased onto view 0 right after the fill loop. Under
                            // PRIMARY_MULTIVIEW_DXR xrEndFrame refuses anything
                            // shorter, so a 1-view (2D) frame submitted as one view was
                            // dropped outright — the panel went 2D while still showing
                            // the last woven 3D frame. The max() only matters if the
                            // locate returned 0 views (eyeCount is floored at 1).
                            projectionViews.assign(
                                (size_t)(runtimeViewCount > (uint32_t)eyeCount ? runtimeViewCount
                                                                               : (uint32_t)eyeCount),
                                {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
                            std::vector<std::array<float, 16>> viewMat((size_t)eyeCount);
                            std::vector<std::array<float, 16>> projMat((size_t)eyeCount);
                            std::vector<std::pair<uint32_t, uint32_t>> tileOffsets((size_t)eyeCount);
                            for (int eye = 0; eye < eyeCount; eye++) {
                                int srcView = eye < (int)runtimeViewCount ? eye : 0;
                                XrFovf submitFov = {};
                                bool haveSubmitFov = false;
                                if (hasKooima) {
                                    memcpy(viewMat[eye].data(), eyeViews[eye].view_matrix, sizeof(float) * 16);
                                    memcpy(projMat[eye].data(), eyeViews[eye].projection_matrix, sizeof(float) * 16);
                                    views[srcView].pose.position = eyeViews[eye].eye_world;
                                    views[srcView].pose.orientation = cameraPose.orientation;
                                } else if (camRig) {
                                    // No XR_DXR_view_rig on this runtime: the rig cannot be
                                    // declared, so there is no head-tracked off-axis frustum.
                                    // Keep at least the photo's own symmetric frustum (plus
                                    // its principal-point shift) so the rest view is still the
                                    // right picture, and say so once.
                                    static bool s_warned = false;
                                    if (!s_warned) {
                                        s_warned = true;
                                        LOG_WARN("Camera rig: runtime does not advertise %s — "
                                                 "rendering the photo frustum without head "
                                                 "parallax", XR_DXR_VIEW_RIG_EXTENSION_NAME);
                                    }
                                    float du = 0.0f, dv = 0.0f;
                                    g_camRig.PrincipalShiftTan(du, dv);
                                    const float tv = 0.5f * (float)g_camRig.height / g_camRig.fy;
                                    const float th = 0.5f * (float)g_camRig.width  / g_camRig.fx;
                                    const float aspect = (renderH > 0)
                                        ? ((float)renderW / (float)renderH) : 1.0f;
                                    const float tvUse = (th > 0.0f && aspect > 1.0e-4f &&
                                                         th / aspect < tv) ? (th / aspect) : tv;
                                    const float thUse = tvUse * aspect;
                                    XrFovf fov;
                                    fov.angleLeft  = atanf(-thUse + du);
                                    fov.angleRight = atanf( thUse + du);
                                    fov.angleUp    = atanf( tvUse + dv);
                                    fov.angleDown  = atanf(-tvUse + dv);
                                    mat4_view_from_xr_pose(viewMat[eye].data(), views[srcView].pose);
                                    mat4_from_xr_fov(projMat[eye].data(), fov,
                                                     kGsCameraRigNearM, kGsCameraRigFarM);
                                    submitFov = fov;
                                    haveSubmitFov = true;
                                } else {
                                    mat4_view_from_xr_pose(viewMat[eye].data(), views[srcView].pose);
                                    mat4_from_xr_fov(projMat[eye].data(), views[srcView].fov, 0.01f, 100.0f);
                                }

                                // Tile-aware viewport: row-major eye layout in the atlas.
                                // For mono (cols=rows=1) this collapses to (0, 0).
                                uint32_t tileX = (uint32_t)(eye % (int)tileColumns);
                                uint32_t tileY = (uint32_t)(eye / (int)tileColumns);
                                uint32_t vpX = tileX * renderW;
                                uint32_t vpY = tileY * renderH;
                                tileOffsets[eye] = {vpX, vpY};

                                projectionViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                                projectionViews[eye].subImage.swapchain = xr.swapchain.swapchain;
                                projectionViews[eye].subImage.imageRect.offset = {(int32_t)vpX, (int32_t)vpY};
                                projectionViews[eye].subImage.imageRect.extent = {(int32_t)renderW, (int32_t)renderH};
                                projectionViews[eye].subImage.imageArrayIndex = 0;
                                projectionViews[eye].pose = views[srcView].pose;
                                projectionViews[eye].fov = hasKooima ? eyeViews[eye].fov
                                    : (haveSubmitFov ? submitFov : views[srcView].fov);
                            }
                            DxrAliasInactiveViews(projectionViews.data(), views, runtimeViewCount,
                                                  (uint32_t)eyeCount);

                            // Render 3DGS or placeholder
                            VkImage targetImage = swapchainImages[imageIndex].image;
                            VkFormat swapFormat = (VkFormat)xr.swapchain.format;

                            // The Library's 3D grid, when it is on, fills the atlas instead
                            // of the scene (browser_hud.h).
                            const bool gridDrawn = browserOn &&
                                gsbrowser::render_grid_3d(targetImage, swapFormat, xr.swapchain.width,
                                                          xr.swapchain.height, renderW, renderH, tileColumns,
                                                          (uint32_t)eyeCount);
                            if (gridDrawn) {
                                // Drawn.
                            } else if (g_gsRenderer.hasScene()) {
                                // Render quality (R): read by the next renderEye.
                                g_gsRenderer.setRenderQuality((GsRenderQuality)g_renderQuality.load());
                                // INV-4.10: every view into ONE command buffer,
                                // ONE submit, never waited (GsAdrenoRenderer's
                                // per-frame ring) — endFrame() before the
                                // swapchain release below.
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
                                {
                                    std::vector<GsRevealView> rv((size_t)eyeCount);
                                    for (int eye = 0; eye < eyeCount; eye++) rv[eye] = {viewMat[eye].data(), projMat[eye].data()};
                                    const float convD = camRigDesc.convergenceDiopters > 0.0f ? 1.0f / camRigDesc.convergenceDiopters
                                                                                               : g_camRig.pivotM;
                                    const GsRevealFocus focus = camRig ? GsRevealFocus::Ahead(convD)
                                                                       : GsRevealFocus::At(thumbPose.position.x, thumbPose.position.y,
                                                                                           thumbPose.position.z);
                                    g_loads.UpdateReveal(g_gsRenderer, rv.data(), eyeCount, focus,
                                                         !gsbrowser::showing(), gsbrowser::reduced_motion());
                                }
                                g_gsRenderer.beginFrame();
                                for (int eye = 0; eye < eyeCount; eye++) {
                                    // Geometric near/far culls come from the resolved
                                    // per-eye view-space planes (this splat rasterizer
                                    // does not clip against the projection matrix planes).
                                    // In transparent mode far_z = ez (the ZDP), so the far
                                    // cull keeps only foreground; in opaque mode far_z =
                                    // ez + 1000*vH is effectively infinite (no far cull).
                                    // near_z = ez - near_offset does the near clipping.
                                    float clipNear = hasKooima ? eyeViews[eye].near_z : 0.0f;
                                    float clipFar  = hasKooima ? eyeViews[eye].far_z  : 0.0f;
                                    g_gsRenderer.renderEye(
                                        targetImage, swapFormat,
                                        xr.swapchain.width, xr.swapchain.height,
                                        tileOffsets[eye].first, tileOffsets[eye].second,
                                        renderW, renderH,
                                        viewMat[eye].data(), projMat[eye].data(),
                                        /*transparentBg=*/g_transparentBg,
                                        clipNear, clipFar, /*clipFadeFrac=*/0.15f);
                                }
                                g_gsRenderer.endFrame();
                            } else {
                                RenderPlaceholder(vkDevice, graphicsQueue, cmdPool,
                                    targetImage, swapFormat,
                                    xr.swapchain.width, xr.swapchain.height,
                                    g_input.yaw, g_input.pitch);
                            }

                            // ── #112 coverage self-test (macOS only, env-gated) ──
                            // DXR_GAUSS_MASKCOV_TEST=1 arms the preprocess stage's
                            // pre-cull silhouette scatter and dumps what it produced.
                            // The real consumer of this raster is the Windows
                            // transparent leg's XR_DXR_depth_budget content mask — the
                            // one leg a macOS box cannot reach — so this hook is what
                            // makes the new storage image, the scatter and the readback
                            // exercisable at all. The ASCII dump matters as much as the
                            // count: an upside-down silhouette has exactly the same
                            // covered-texel total as a right-way-up one.
                            {
                                static const bool s_covTest =
                                    (getenv("DXR_GAUSS_MASKCOV_TEST") != nullptr);
                                if (s_covTest) {
                                    g_gsRenderer.setSilhouetteCoverage(true);
                                    static std::vector<uint8_t> s_cov;
                                    if (g_gsRenderer.readSilhouetteCoverage(s_cov)) {
                                        const uint32_t cw = g_gsRenderer.silhouetteCoverageWidth();
                                        const uint32_t ch = g_gsRenderer.silhouetteCoverageHeight();
                                        size_t on = 0;
                                        for (uint8_t v : s_cov) if (v) ++on;
                                        if ((g_frameCount % 120) == 0) {
                                            LOG_INFO("maskcov: %ux%u, %zu/%zu texels (%.1f%%) covered "
                                                     "(union over %d view(s))",
                                                     cw, ch, on, s_cov.size(),
                                                     s_cov.empty() ? 0.0
                                                         : 100.0 * (double)on / (double)s_cov.size(),
                                                     eyeCount);
                                            // Row-major, top-left origin — printed in that
                                            // order, so the dump reads the way the scene looks.
                                            const uint32_t stepY = (ch + 23u) / 24u;
                                            const uint32_t stepX = (cw + 63u) / 64u;
                                            for (uint32_t y = 0; y < ch; y += stepY) {
                                                std::string row;
                                                for (uint32_t x = 0; x < cw; x += stepX) {
                                                    bool any = false;
                                                    for (uint32_t yy = y; yy < y + stepY && yy < ch && !any; ++yy)
                                                        for (uint32_t xx = x; xx < x + stepX && xx < cw && !any; ++xx)
                                                            any = s_cov[(size_t)yy * cw + xx] != 0;
                                                    row += any ? '#' : '.';
                                                }
                                                LOG_INFO("maskcov| %s", row.c_str());
                                            }
                                        }
                                    }
                                }
                            }

                            // 'I' key: snapshot the multi-view atlas the runtime
                            // composes for this session via xrCaptureAtlasDXR
                            // (XR_DXR_atlas_capture, W6 of #396). The runtime owns
                            // the readback — no app-side staging texture. Skipped
                            // for mono (1×1). The prefix has no ".png"; the runtime
                            // appends "_atlas.png".
                            if (g_viewProbeCapture && xr.pfnCaptureAtlasEXT &&
                                xr.session != XR_NULL_HANDLE) {
                                // DXR_GS_VIEW_PROBE's "cap": the composed atlas (HUD
                                // included) under a name that carries the frame.
                                g_viewProbeCapture = false;
                                const char* tmp = getenv("TMPDIR");
                                char prefix[512];
                                snprintf(prefix, sizeof(prefix), "%s/vp_f%05llu", tmp ? tmp : "/tmp",
                                         (unsigned long long)g_frameCount);
                                XrAtlasCaptureInfoDXR info = {XR_TYPE_ATLAS_CAPTURE_INFO_DXR};
                                info.stage = XR_ATLAS_CAPTURE_STAGE_POST_COMPOSE_DXR;
                                strncpy(info.pathPrefix, prefix, XR_ATLAS_CAPTURE_PATH_MAX_DXR - 1);
                                const XrResult cr = xr.pfnCaptureAtlasEXT(xr.session, &info, nullptr);
                                LOG_INFO("DXR_GS_VIEW_PROBE capture %s_atlas.png -> 0x%x", prefix, (unsigned)cr);
                            }
                            if (g_input.captureAtlasRequested) {
                                g_input.captureAtlasRequested = false;
                                uint32_t cols = tileColumns > 0 ? tileColumns : 1u;
                                uint32_t rows = tileRows > 0 ? tileRows : 1u;
                                if (!g_gsRenderer.hasScene()) {
                                    LOG_WARN("Capture skipped: no scene loaded");
                                } else if (cols <= 1 && rows <= 1) {
                                    LOG_WARN("Capture skipped: mono (1×1) layout");
                                } else if (xr.pfnCaptureAtlasEXT &&
                                           xr.session != XR_NULL_HANDLE) {
                                    // Strip extension from scene filename
                                    // (e.g. "butterfly.spz" → "butterfly").
                                    auto dot = g_loadedFileName.find_last_of('.');
                                    std::string stem = (dot == std::string::npos)
                                        ? g_loadedFileName
                                        : g_loadedFileName.substr(0, dot);
                                    if (stem.empty()) stem = "scene";
                                    std::string prefix = dxr_capture::MakeCaptureAtlasPrefix(
                                        stem, cols, rows);
                                    XrAtlasCaptureInfoDXR info = {XR_TYPE_ATLAS_CAPTURE_INFO_DXR};
                                    info.next = nullptr;
                                    info.stage = XR_ATLAS_CAPTURE_STAGE_PROJECTION_ONLY_DXR;
                                    strncpy(info.pathPrefix, prefix.c_str(),
                                            XR_ATLAS_CAPTURE_PATH_MAX_DXR - 1);
                                    XrResult cr = xr.pfnCaptureAtlasEXT(xr.session, &info, nullptr);
                                    if (XR_SUCCEEDED(cr)) {
                                        LOG_INFO("Atlas capture requested -> %s_atlas.png",
                                                 prefix.c_str());
                                        dxr_capture::TriggerCaptureFlash(
                                            (__bridge void*)g_metalView);
                                    } else {
                                        LOG_WARN("xrCaptureAtlasDXR failed: 0x%x", (unsigned)cr);
                                    }
                                } else {
                                    LOG_WARN("Capture skipped: XR_DXR_atlas_capture not available");
                                }
                            }

                            ReleaseSwapchainImage(xr);
                        } else {
                            rendered = false;
                        }
                    }
                }

                const XrCompositionLayerBaseHeader* browserHdr =
                    browserOn ? (const XrCompositionLayerBaseHeader*)&browserLayer : nullptr;
                XrResult endResult;
                if (rendered) {
                    endResult = EndFrame(xr, frameState.predictedDisplayTime,
                        projectionViews.data(), (uint32_t)projectionViews.size(), browserHdr);
                } else {
                    XrFrameEndInfo ei = {XR_TYPE_FRAME_END_INFO};
                    ei.displayTime = frameState.predictedDisplayTime;
                    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                    ei.layerCount = browserOn ? 1 : 0; ei.layers = browserOn ? &browserHdr : nullptr;
                    endResult = xrEndFrame(xr.session, &ei);
                }
                if (browserOn) {
                    if (endResult == XR_ERROR_LAYER_INVALID) gsbrowser::disable();
                    else gsbrowser::report_frame(XR_SUCCEEDED(endResult));
                }
            }
            // Between frames: a scene loading in the background uploads a piece, or is
            // swapped in (and its `done` runs: the framing, Recent, the thumbnail's arming).
            g_loads.Pump(g_gsRenderer);
            // The Library's picture of a just-opened user scene, once it has settled:
            // two views offscreen, opaque, with the backdrop on the display rig.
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
        } else {
            usleep(100000);
        }

        // Update HUD
        g_hudUpdateTimer += deltaTime;
        if (g_hudUpdateTimer >= 0.5f) {
            g_hudUpdateTimer = 0.0f;
            @autoreleasepool {
                if (g_input.hudVisible) {
                    double fps = (g_avgFrameTime > 0) ? 1.0 / g_avgFrameTime : 0;
                    NSString *sceneInfo = g_gsRenderer.hasScene()
                        ? [NSString stringWithFormat:@"Scene: %s", g_loadedFileName.c_str()]
                        : @"No scene loaded (Ctrl+O)";

                    // Which rig is framing the scene, and the numbers that decided it.
                    NSString *rigLabel =
                        (g_cameraRigActive && g_camRig.valid)
                            ? [NSString stringWithFormat:
                                   @"camera[%s]  f=%.0fpx[%s]  %dx%d  base=%.0fmm\n"
                                   @"     focus[%s] %.2fm%s  est %.0fmm-eq",
                                   g_camRig.rigSource.c_str(),
                                   g_camRig.fy, g_camRig.intrinsicsSource.c_str(),
                                   g_camRig.width, g_camRig.height,
                                   g_camRig.baselineM * 1000.0f,
                                   g_camRig.focusSource.c_str(), g_camRig.pivotM,
                                   g_focusEasing ? " ~" : "",
                                   g_camRig.estimate.valid ? g_camRig.estimate.focal35mm : 0.0f]
                            : [NSString stringWithFormat:@"display  vH=%.3fm",
                                   g_input.viewParams.virtualDisplayHeight];

                    int depthPct = (int)(g_input.viewParams.ipdFactor * 100.0f + 0.5f);
                    // "held" rather than "idle countdown" in transparent mode —
                    // the countdown is being reset every frame, so it will never
                    // reach the turntable and saying otherwise is a lie.
                    const char *orbitLabel = g_input.animateEnabled
                        ? (g_transparentBg ? "ON (held: transparent)"
                                           : (g_input.animationActive ? "ON (running)"
                                                                      : "ON (idle countdown)"))
                        : "OFF";
                    uint32_t activeViewCount = (xr.renderingModeCount > 0 && g_input.currentRenderingMode < xr.renderingModeCount)
                        ? xr.renderingModeViewCounts[g_input.currentRenderingMode] : 2u;
                    NSMutableString *eyesStr = [NSMutableString string];
                    for (uint32_t v = 0; v < activeViewCount && v < 8; v++) {
                        [eyesStr appendFormat:@"View %u: (%.3f, %.3f, %.3f)\n", v,
                            xr.eyePositions[v][0], xr.eyePositions[v][1], xr.eyePositions[v][2]];
                    }
                    NSString *text = [NSString stringWithFormat:
                        @"%s\nSession: %d\n"
                        "Mode: %s (%s, %u view%s)\n"
                        "%@\n"
                        "Rig: %@\n"
                        "Depth/IPD: %d%%  Zoom: %.2fx  Auto-Orbit: %s\n"
                        "Transparent: %s\n"
                        "FPS: %.0f (%.1f ms)\n"
                        "Render: %ux%u  Window: %ux%u\n"
                        "Render quality: %s, scale %.2f (R)\n"
                        "Display: %.3f x %.3f m\n"
                        "%@"
                        "Vdisplay: (%.2f, %.2f, %.2f)\n",
                        xr.systemName, (int)xr.sessionState,
                        (xr.renderingModeCount > 0 && xr.renderingModeNames[g_input.currentRenderingMode][0] != '\0') ? xr.renderingModeNames[g_input.currentRenderingMode] : "Unknown",
                        (xr.renderingModeCount > 0 ? (xr.renderingModeDisplay3D[g_input.currentRenderingMode] ? "3D" : "2D") : "3D"),
                        activeViewCount, activeViewCount == 1 ? "" : "s",
                        sceneInfo,
                        rigLabel,
                        depthPct, g_input.viewParams.scaleFactor, orbitLabel,
                        g_transparentBg ? "ON" : "OFF",
                        fps, g_avgFrameTime * 1000.0,
                        g_renderW, g_renderH, g_windowW, g_windowH,
                        gsRenderQualityLabel(g_gsRenderer.renderQuality()), g_gsRenderer.lastRenderScale(),
                        xr.displayWidthM, xr.displayHeightM,
                        eyesStr,
                        g_input.cameraPosX, g_input.cameraPosY, g_input.cameraPosZ];
                    // The info panel (the viewer chrome draws it top left); the keys are in
                    // the shortcuts sheet (F1) now.
                    g_infoLines.clear();
                    std::stringstream lines([text UTF8String]);
                    for (std::string line; std::getline(lines, line);)
                        if (!line.empty()) g_infoLines.push_back(line);
                    // A photo-lifted scene: what its file says about the camera.
                    if (g_gsRenderer.hasScene())
                        for (const std::string& l : GsCaptureInfoLines(g_gsRenderer.sceneCamera()))
                            g_infoLines.push_back(l);
                } else {
                    g_infoLines.clear();
                }
            }
        }
    }

    // Clean exit
    if (!xr.exitRequested && xr.session != XR_NULL_HANDLE && xr.sessionRunning) {
        xrRequestExitSession(xr.session);
        for (int i = 0; i < 100 && !xr.exitRequested; i++) {
            PollEvents(xr); usleep(10000);
        }
    }

    LOG_INFO("=== Shutting down ===");
    // A load still being read is not waited for (gs_load_queue.h).
    g_loads.Cancel(g_gsRenderer);
    const bool loaderEnded = g_loads.Shutdown(200);
    gsbrowser::hud_destroy();  // its swapchain and Vulkan objects, while the session and device live
    g_thumb.shutdown();        // finishes a pending write; its Vulkan objects, while the device lives
    g_gsRenderer.cleanup();
    if (cmdPool != VK_NULL_HANDLE) vkDestroyCommandPool(vkDevice, cmdPool, nullptr);
    CleanupOpenXR(xr);
    // MoltenVK may throw std::system_error ("mutex lock failed") during device/instance
    // destruction due to internal threading cleanup.  Catch and ignore since we're exiting.
    try {
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
    } catch (const std::exception& e) {
        LOG_WARN("Vulkan cleanup exception (ignored): %s", e.what());
    }
    LOG_INFO("Application shutdown complete");
    if (!loaderEnded) GsQuitWithoutWaiting(0);
    return 0;
}
