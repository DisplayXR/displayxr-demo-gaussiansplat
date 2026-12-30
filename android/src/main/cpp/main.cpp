// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// gausssplat_vk_android entry point. Android leg of the DisplayXR
// Gaussian-splat demo: reuses cube_handle_vk_android's OpenXR-Android
// harness (loader → instance → Vulkan device → stereo swapchains →
// session) and the SHARED 3dgs_common GsRenderer (8 compute shaders,
// 32-bit packed sort keys — no shaderInt64, Adreno-compatible), rendering
// the bundled butterfly.spz per view into one 2x1 atlas swapchain. The
// runtime's DP weaves the views.
//
// The in-app Library (3dgs_common/browser/, shared with the desktop legs) is
// the home screen, and the viewer chrome (displayxr::ui: top bar, dock / rail,
// More, sheets, the setting chip) is drawn over the scene in the same
// full-window HUD layer, at the screen plane, submitted last. Touches reach it
// from MainActivity (chrome first, then the Library, then the scene gestures).
//
// W7 (#396): chains XR_DXR_view_rig on xrLocateViews and consumes the
// runtime's render-ready XrView{pose, fov} — on the Android out-of-process
// path the server-side Kooima (runtime #510/#513) resolves the live window,
// orientation, and tracked eyes. The app keeps only the clip policy
// (near = ez - vH, far = ez + 1000·vH via rig_local_eye_z).

#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android_native_app_glue.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <android/configuration.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <jni.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/system_properties.h>
#include <unistd.h>
#include <vector>

#include "gs_adreno_renderer.h"
#include "gs_load_queue.h"   // GsLoadQueue — scenes load on a worker; the upload is spread over frames
#include "gs_vulkan_utils.h"  // gsChooseSwapchainFormat — _SRGB first (INV-4.6)
#include "gs_rest_anchor.h"  // GsRestTanAt — the rest anchor at another depth / convergence
#include "gs_camera_rig.h"   // GsCameraRig — the photo-lifted rig, FILE-driven here

// XR_DXR_view_rig (#396 W7): vendored DisplayXR extension header.
#include <openxr/XR_DXR_view_rig.h>
#include "gs_viewpoints.h"   // extras.displayxr.views (after XR_DXR_view_rig.h: its descriptor converters)
// XR_DXR_display_info: the panel pixel size, so the load-time auto-fit
// can use the real viewport instead of reconstructing one.
#include <openxr/XR_DXR_display_info.h>
// DxrSelectViewConfigType (runtime#1486 opt-in) — displayxr-common's
// common/dxr_view_config.h, the same header all four legs use (fetched by
// android/src/main/cpp/CMakeLists.txt; runtime#1612).
#include <dxr_view_config.h>
#include <android/native_window.h>
// The display's rendering modes (the 2D | 3D switch, the Library's mode borrow)
// and the smooth 2D<->3D disparity ramp -- displayxr-common, header-only.
#include <mode_table.h>
#include <mode_switch.h>

// The Library and the viewer chrome (3dgs_common/browser/browser_hud.h), its
// APK-asset reader + Samples catalog, the bundled scenes, and the safe-area
// framing rule (common/splat_safe_area.h: the display-rig fit runs clear of the
// chrome).
#include "browser_hud.h"
#include "asset_splat_io.h"
#include "android_places.h"  // the Library's Recent and added folders (SceneLibrary.kt)
#include "desktop_places.h"  // kSourceFolder: the tag of an added folder's source
#include "library_cache.h"  // dxr::library::ThumbnailKey / TrimThumbnailCache — the thumbnail cache
#include "gs_thumbnail.h"   // GsThumbnailMaker — the Library's picture of a user scene
#include "sample_splats.h"
#include "gs_orbit_motion.h"  // OrbitMotion — the glide back on a reset; the pitch range
#include "gs_roam.h"          // GsSceneHasGround
#include "gs_photo_focus.h"   // the camera rig's Focus steps
#include "gs_capture_info.h"  // a photo-lifted scene's capture camera, for the Info panel
#include "splat_safe_area.h"
#include "render_quality_setting.h"  // Auto / Full / Balanced / Performance

#define LOG_TAG "gausssplat_vk_android"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#ifdef XRT_DEBUG_ANDROID_VERBOSE
#define DXR_HW_DBG(...)      __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "HW_DBG_APP: " __VA_ARGS__)
#define DXR_HW_DBG_ONCE(...) do {                                                                  \
		static bool _logged = false;                                                                \
		if (!_logged) { __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "HW_DBG_APP[once]: " __VA_ARGS__); _logged = true; } \
	} while (0)
#else
#define DXR_HW_DBG(...)      ((void)0)
#define DXR_HW_DBG_ONCE(...) ((void)0)
#endif

namespace {

const char *
xr_result_str(XrResult r)
{
	switch (r) {
	case XR_SUCCESS:                       return "XR_SUCCESS";
	case XR_ERROR_RUNTIME_FAILURE:         return "XR_ERROR_RUNTIME_FAILURE";
	case XR_ERROR_RUNTIME_UNAVAILABLE:     return "XR_ERROR_RUNTIME_UNAVAILABLE";
	case XR_ERROR_INSTANCE_LOST:           return "XR_ERROR_INSTANCE_LOST";
	case XR_ERROR_INITIALIZATION_FAILED:   return "XR_ERROR_INITIALIZATION_FAILED";
	case XR_ERROR_API_VERSION_UNSUPPORTED: return "XR_ERROR_API_VERSION_UNSUPPORTED";
	case XR_ERROR_EXTENSION_NOT_PRESENT:   return "XR_ERROR_EXTENSION_NOT_PRESENT";
	default:                               return nullptr;
	}
}

void
log_xr_result(const char *what, XrResult r)
{
	const char *name = xr_result_str(r);
	if (name != nullptr) {
		LOGI("%s -> %s", what, name);
	} else {
		LOGI("%s -> XrResult(%d)", what, (int)r);
	}
}

XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system_id = XR_NULL_SYSTEM_ID;
// Panel pixels from XR_DXR_display_info (0 = unavailable). This is the
// viewport the auto-fit rule wants: the window, which on this fullscreen
// app is the whole panel. See apply_auto_fit for why it must not be
// reconstructed from the tile grid.
bool g_has_display_info = false;
uint32_t g_panel_px_w = 0;
uint32_t g_panel_px_h = 0;
XrVersion g_required_vk_version = XR_MAKE_VERSION(1, 1, 0);

VkInstance g_vk_instance = VK_NULL_HANDLE;
VkPhysicalDevice g_vk_phys_device = VK_NULL_HANDLE;
VkDevice g_vk_device = VK_NULL_HANDLE;
VkQueue g_vk_queue = VK_NULL_HANDLE;
uint32_t g_vk_queue_family = UINT32_MAX;

XrSession g_session = XR_NULL_HANDLE;
XrSessionState g_session_state = XR_SESSION_STATE_UNKNOWN;
bool g_session_running = false;
bool g_exit_requested = false;
XrSpace g_app_space = XR_NULL_HANDLE;

constexpr uint32_t kViewCount = 2;

// runtime#1486 / #1500 — the view configuration this session begins with.
// Resolved once by DxrSelectViewConfigType() in query_system_and_graphics_reqs()
// and then fed to xrEnumerateViewConfigurationViews, xrBeginSession and every
// xrLocateViews, so all four legs of this demo route through one helper.
//
// This leg is STEREO-FIXED (kViewCount = 2 sizes g_views[], projection_views[]
// and the whole render path), so unlike the desktop legs it gains no modes from
// opting in — it opts in for uniformity, and create_swapchains() falls BACK to
// PRIMARY_STEREO if the multiview config reports a count it cannot fill. On
// today's Android hardware (2-view panel) both configs report 2 and the
// behaviour is bit-for-bit unchanged.
XrViewConfigurationType g_view_config_type = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;

// Each view's TILE in the atlas: the runtime's recommended per-view rect.
struct PerView
{
	uint32_t width{0};
	uint32_t height{0};
};
PerView g_views[kViewCount];

// ONE atlas swapchain, kViewCount tiles side by side (view i at x = i * tile
// width). Each projection view submits its tile as subImage.imageRect. It used
// to be one swapchain per view; the atlas is what lets the Library's 3D grid
// (gsbrowser::render_grid_3d) draw every view of a frame into one image, and it
// is the shape every desktop leg already submits. In a 2D mode the runtime's
// compositor clamps the 2-view layer to the mode's one tile and shows view 0.
XrSwapchain g_atlas_swapchain = XR_NULL_HANDLE;
uint32_t g_atlas_w = 0;
uint32_t g_atlas_h = 0;
XrSwapchainImageVulkanKHR g_atlas_images[8]{};
uint32_t g_atlas_image_count = 0;

VkFormat g_swapchain_format = VK_FORMAT_UNDEFINED;

// The Adreno/TBDR-native splat renderer (graphics pipeline: preprocess →
// depth-sort N → instanced alpha-blended quads, ROP composite in tile memory).
// Renders butterfly.spz to each eye's swapchain image; the Leia DP weaves them.
GsAdrenoRenderer g_gs;
bool g_gs_ready = false;
// A scene is on screen and framed. False while a load that freed the old scene for room
// (gs_scene_prepare.h) is still on its way.
std::atomic<bool> g_scene_loaded{false};
// Scenes load in the background (gs_load_queue.h): read, parsed and prepared on a worker
// (an APK sample is copied out there too), uploaded and swapped in between frames by
// g_loads.Pump on android_main, so the looper is never held by a parse (Home during a
// long load used to end in "not responding"). A wait animation takes the old scene's place
// until then (gs_load_wait.h).
GsLoadQueue g_loads;
// Render quality (More > Render quality). android_main only.
RenderQualitySetting g_quality;

// Scene framing (W7): recenter the splat on its robust centroid so it
// straddles the world origin — which IS the virtual display plane (the
// display rig below has an identity pose). The runtime's render-ready views
// look at the origin from the tracked eye positions, so a recentered scene
// frames itself; size is governed by g_rig_vh (virtual display height in
// world units), not by pushing the model away.
float g_scene_center[3] = {0.0f, 0.0f, 0.0f};
// Slow turntable spin about Y (radians/frame). 0 = static. The angle is
// accumulated (g_spin_angle) and only advances after 10 s of no touch input
// (g_last_input_ms), so the scene is still at startup and while the user interacts.
float g_spin_speed = 0.01f;
float g_spin_angle = 0.0f;                 // render-thread accumulated auto-spin
std::atomic<int64_t> g_last_input_ms{0};   // last touch (ms); 0 = uninit → set frame 0

// Milliseconds on a monotonic clock (usable from the UI/JNI threads and render).
static int64_t now_ms() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(
	           std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}
// Any touch resets the auto-spin idle timer.
static void mark_user_input() { g_last_input_ms.store(now_ms(), std::memory_order_relaxed); }

// The chip a photo-lifted scene opens with, naming its capture camera
// (gs_capture_info.h), and that scene's Info panel lines. Set at load, read by the
// chrome on the render thread.
static std::mutex g_capture_mutex;
static std::string g_capture_chip;
static int64_t g_capture_chip_until_ms = 0;
static std::vector<std::string> g_capture_lines;

// XR_DXR_view_rig state (#396 W7). g_has_view_rig latches at instance create
// when the runtime advertises the extension. The rig is a DISPLAY rig with
// an identity pose: the virtual display plane sits at the world origin, the
// recentered splat straddles it (ZDP), and the runtime returns render-ready
// per-eye view poses + off-axis FOVs around it. g_rig_vh is the virtual
// display height in world units, auto-derived from the scene extent at load
// (the screen roughly spans the scene — desktop auto-fit semantics).
bool g_has_view_rig = false;
std::atomic<float> g_rig_vh{1.0f};

// ── The CAMERA rig (3dgs_common/gs_camera_rig.h) ────────────────────────────
// Everything above is the DISPLAY rig: auto-fit the scene to a virtual display
// and orbit that display around it. A scene lifted from a photograph wants the
// other model — framed through the camera it was predicted from — and says so
// by carrying a `camera` block in its SOG meta.json.
//
// FILE-DRIVEN on this arm. There is no argv here, so there are no `--rig=` /
// `--fx=` overrides to parse: every load resets GsRigFlags and GsSelectRigKind
// answers purely from the file (a scene from the Library or the system file
// picker alike). The one override is the chrome's Object | Scene switch, offered
// only when the file already chose the camera rig. A .spz/.ply that declares no
// camera and does not read as a photo lift keeps g_camera_rig_active false.
GsRigFlags  g_rig_flags;        //!< all-unset: "take it from the file"; the chrome's
                                //!< Object | Scene switch sets it (switch_rig), every
                                //!< load resets it
GsCameraRig g_cam_rig;          //!< resolved camera rig, valid while active
bool        g_camera_rig_active = false;
//! The framing block's dxr.ipd_factor as the display rig takes it (GsDisplayRigFileIpd):
//! multiplied onto the depth setting in the display-rig descriptor.
float       g_display_file_ipd = 1.0f;
//! The same for dxr.parallax_factor (GsDisplayRigFileParallax).
float       g_display_file_parallax = 1.0f;
//! Eye spread the runtime last reported (the raw channel's rawEyes[]). The
//! camera rig's ipdFactor is an ABSOLUTE multiplier on THAT, so measuring it is
//! what makes the rendered pair exactly the capture baseline rather than
//! whatever nominal face the panel assumes. 0 until the first locate lands.
float       g_cam_rig_measured_ipd_m = 0.0f;
// Rest anchor: XrCameraRigDXR is defined against the DISPLAY, whose nominal
// viewer does not sit on the panel axis, so at rest the rig puts the eye off
// the declared camera and shears the window to match. Correct for a tracked
// scene, wrong for a PHOTO. Sample the untracked eye centroid + frustum centre
// once and cancel both; head motion is a DELTA from that rest and survives
// intact. Sampled, not assumed — the offset is a property of the panel.
bool        g_cam_rig_rest_sampled = false;
float       g_cam_rig_rest_eye_xy[2] = {0.0f, 0.0f};
float       g_cam_rig_rest_tan[2] = {0.0f, 0.0f};
//! The parallax factor and convergence (1/m) the anchor was sampled under: the cancelled
//! frustum shear follows both (GsRestTanAt), and the 3D depth stepper changes the first.
float       g_cam_rig_rest_parallax = 1.0f;
float       g_cam_rig_rest_invd = 0.0f;

//! The loaded scene can take either rig: the camera rig won on its OWN (the
//! file declared a capture camera, or the cloud reads as a photo lift), so the
//! chrome's Object | Scene switch may hand it the display rig and back. Never
//! offered the other way: forcing a camera rig onto an object scan would invent
//! intrinsics for it.
bool        g_scene_rig_available = false;
//! The loaded scene is a photo scene (GsIsPhotoScene), whichever rig shows it now: no
//! turntable, which would turn the hollow back of the lift to the viewer.
bool        g_photo_scene = false;

// ── Display rendering modes (XR_DXR_display_info) ─────────────────────────────
// The chrome's 2D | 3D switch and the Library's mode borrow request modes; every
// request goes through dxr::ModeSwitch on android_main, which eases the display
// rig's ipdFactor and parallaxFactor to 0 before a 3D->2D request fires (2D lands
// on the rest pose instead of jumping from the tracked head) and back up after a
// 2D->3D one. The app never forces a mode at startup: the runtime's stands until
// the user (or the Library's borrow) asks for another.
PFN_xrEnumerateDisplayRenderingModesDXR g_pfn_enum_modes = nullptr;
PFN_xrRequestDisplayRenderingModeDXR g_pfn_request_mode = nullptr;
dxr::ModeTable g_mode_table;
constexpr uint32_t kMaxModes = 8;
uint32_t g_rmode_count = 0;                 //!< modes with modeIndex < kMaxModes
uint32_t g_rmode_vc[kMaxModes] = {};        //!< view count per modeIndex (1 = 2D)
bool g_rmode_3d[kMaxModes] = {};            //!< hardwareDisplay3D per modeIndex
bool g_rmode_requestable[kMaxModes] = {};
char g_rmode_names[kMaxModes][64] = {};
std::atomic<uint32_t> g_rmode_current{0};   //!< follows the runtime's events
int32_t g_ms_want = -1;                     //!< this frame's request (-1 = none)
dxr::ModeSwitch g_mode_switch;
float g_ms_ipd = 1.0f;                      //!< the rig's share of depth this frame (both rigs)
float g_ms_parallax = 1.0f;

// ── 3D depth (the chrome's More > 3D depth stepper) ─────────────────────────
// The display rig's steady ipdFactor AND parallaxFactor, 10 % .. 100 %, the
// macOS leg's - / = keys. dxr::ModeSwitch ramps from / to it.
float g_depth = 1.0f;
// The same stepper on the camera rig, with its own value: a photo keeps its setting
// apart from the objects'. A share of the photo as authored (100 % = the capture
// baseline and the full head movement), on the eye spread and the head parallax alike.
float g_photo_depth = 1.0f;

// ── Focus (the chrome's More > Focus stepper, photo scenes; gs_photo_focus.h) ──
// Steps the zero-parallax plane away from (+) or towards (-) the viewer. The orbit
// centre stays. 0 = the scene's own convergence, and every new scene starts there.
int g_photo_focus = 0;
GsPhotoFocusRange g_photo_focus_range;  //!< of the view in force, set when it is framed
// The same stepper while the display rig shows the photo scene (Object), with its own
// value: 0 = the orbit centre on the glass.
int g_object_focus = 0;
GsPhotoFocusRange g_object_focus_range;

// ── The viewer chrome and the Library (3dgs_common/browser/browser_hud.h) ────
// System-bar / cutout insets (window fractions l, t, r, b), from MainActivity.
std::atomic<float> g_inset_frac[4] = {{0.0f}, {0.0f}, {0.0f}, {0.0f}};
// The chrome's px per dp (density / 160), set with the HUD. 0 = no chrome yet.
std::atomic<float> g_chrome_px_per_dp{0.0f};
// The live window in pixels (the view rig's canvas rect, else the ANativeWindow):
// the HUD's size, and the scale for MainActivity's touch fractions.
std::atomic<uint32_t> g_win_px_w{0};
std::atomic<uint32_t> g_win_px_h{0};
// The rect the display-rig fit framed against (common/splat_safe_area.h), and the
// render thread's eased copy for the display-plane offset. Render thread only.
gsdemo::SafeArea g_fit_safe;
gsdemo::SafeAreaGlide g_safe_glide;
bool g_auto_rotate = true;          //!< the dock's Auto-rotate: the idle turntable runs
bool g_info_panel = false;          //!< More > Info
std::string g_scene_title;          //!< the loaded scene's file name ("" = none)
float g_avg_frame_ms = 0.0f;        //!< for the info panel
std::atomic<bool> g_open_picker_request{false};  //!< native -> Kotlin (polled)
std::mutex g_picked_path_mutex;
std::string g_picked_path;                       //!< a document Kotlin staged
std::string g_picked_thumb;                      //!< ... and where its thumbnail goes ("" = none)
std::string g_picked_uri;                        //!< ... and the document it was copied from ("" = none)
std::atomic<bool> g_picked_pending{false};
std::atomic<bool> g_add_folder_request{false};   //!< the Library's "Add folder..." (Kotlin polls)
std::mutex g_open_uri_mutex;
std::string g_open_uri;                          //!< a document the Library picked (Kotlin copies it)
// The Library's picture of a user scene, made the first time it opens (gs_thumbnail.h).
GsThumbnailMaker g_thumb;
std::string g_thumbs_dir;  //!< <internal data>/thumbs: the user scenes' pictures
// The splat model of the frame the thumbnail's rig was taken from (this leg's display rig
// lives in a recentred, spun frame; the camera rig's orbit turns the scene).
float g_thumb_model[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

// Tablet gesture state (fed via MainActivity.dispatchTouchEvent → nativeOnTouch +
// a GestureDetector, runtime#499). All applied to the DISPLAY rig pose / vH at
// xrLocateViews; the OOP runtime honors the app-supplied rig pose, so none of this
// needs a runtime change. Mirrors the macOS/Windows gauss controls:
//   1-finger drag  → orbit (rig orientation, yaw about up / pitch about right)
//   2-finger pinch → zoom  (scales the virtual display height)
//   double-tap     → focus: raycast the splat; the picked 3D point becomes the
//                    orbit/spin PIVOT (g_scene_center), so orbit AND the auto-spin
//                    rotate about the tapped feature, at its true depth.
//   long-press     → reset: orbit, zoom and pivot glide back to the opening view
//                    together; a new touch takes over from wherever they are
std::atomic<float> g_orbit_yaw{0.0f};   // 1-finger drag, 0.005 rad/px, -= convention
std::atomic<float> g_open_yaw{0.0f};    // the loaded scene's opening yaw (sample_splats.h); reset returns here
std::atomic<float> g_open_pitch{0.0f};  // the view's pitch; reset returns here
std::atomic<float> g_orbit_pitch{0.0f}; // clamped to g_pitch_range
std::atomic<float> g_zoom{1.0f};        // pinch: >1 zooms in (rig_vh = base/g_zoom)
// The reset glide. Touch changes the pose on the UI thread and the glide on the render
// thread, so both hold the mutex from reading it to writing it. No fling here.
std::mutex g_orbit_mutex;
gsorbit::OrbitMotion g_orbit_motion;
constexpr float kOrbitPitchLimit = 1.5f;  // rad
std::atomic<bool> g_touch_down{false};    // a finger is on the scene
gsorbit::PitchRange g_pitch_range{-kOrbitPitchLimit, kOrbitPitchLimit};  // under g_orbit_mutex

//! The scene in force only turns inside the photo cone: the camera rig's always, and a
//! photo scene the display rig shows (Object), whose back is hollow.
bool
orbit_in_cone()
{
	return g_camera_rig_active || g_photo_scene;
}

//! That cone, in the orbit's own angles: about the opening view.
GsPhotoCone
photo_cone()
{
	GsPhotoCone cone;  // the camera rig's scene orbit rests at 0, 0
	if (!g_camera_rig_active) {
		cone.yaw = g_open_yaw.load(std::memory_order_relaxed);
		cone.pitch = g_open_pitch.load(std::memory_order_relaxed);
	}
	return cone;
}

// ── Load-time fit extents, cached so a viewport change can re-derive the base
// without re-measuring the scene (they are properties of the CONTENT, not of
// the viewport). 0 = no scene fitted yet.
float g_fit_ext_w = 0.0f;
float g_fit_ext_h = 0.0f;
// The fill the cached extents were fitted with: 0.88 for the shared bounds
// (they bake a 1.10x margin), 0.80 for the percentile fallback (they do not).
float g_fit_fill = 0.8f;
// Viewport the current base was derived from, so a config change that does not
// alter the aspect (a resize that keeps proportions) does not retrigger.
float g_fit_vp_w = 0.0f;
float g_fit_vp_h = 0.0f;

// ── Base-vHeight transition (rotation refit) ────────────────────────────────
// Rotation changes the VIEWPORT, not the content and not the user's intent, so
// the BASE is re-derived while g_zoom / orbit / pivot are left alone. Because
// the render path already computes rig_vh = base / g_zoom, a pinch stays
// RELATIVE: 2x of the old fit becomes 2x of the new one, so the subject keeps
// its apparent size instead of jumping.
//
// Scalar mirror of dxr::RigTransition (displayxr-common common/rig_transition.h)
// with Easing::SmoothStep -- same curve, same "t_ starts landed" convention.
// Not linked directly: that class lerps whole dxr_rig structs and lives in a
// .cpp inside displayxr_common_lib, which an Android build cannot link (the
// same reason auto_fit.h is inlined here).
constexpr float kRefitDurationS = 0.20f;
// The live window, published by handle_cmd. Polled each frame rather than
// keyed off a specific APP_CMD: rotation can surface as CONFIG_CHANGED,
// WINDOW_RESIZED, or a TERM+INIT pair depending on the device, and polling is
// correct for all of them. The aspect guard in refit_for_viewport makes the
// poll cheap and makes "settled" fall out for free -- a mid-rotation
// intermediate size that lands on the same aspect never retriggers.
std::atomic<ANativeWindow *> g_native_window{nullptr};
std::atomic<float> g_vh_from{0.0f};
std::atomic<float> g_vh_to{0.0f};
std::atomic<float> g_vh_t{1.0f}; //!< normalized progress; 1 = idle/landed

inline float
refit_curve(float t)
{
	if (t <= 0.0f)
		return 0.0f;
	if (t >= 1.0f)
		return 1.0f;
	return t * t * (3.0f - 2.0f * t); // SmoothStep, matches RigTransition
}

//! Seconds since the previous call (monotonic). First call returns 0.
inline float
frame_dt_s()
{
	static int64_t prev_ns = 0;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	const int64_t now_ns = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
	if (prev_ns == 0) {
		prev_ns = now_ns;
		return 0.0f;
	}
	const float dt = (float)(now_ns - prev_ns) * 1e-9f;
	prev_ns = now_ns;
	// Clamp: a backgrounded app would otherwise land the lerp instantly on
	// resume, which is the snap this transition exists to avoid.
	return (dt > 0.1f) ? 0.1f : dt;
}

void refit_for_viewport(float vp_w, float vp_h, const gsdemo::SafeArea &safe, const char *why);

//! The rect the viewer chrome leaves on a w x h window (common/splat_safe_area.h):
//! under the top bar and left of the right rail (landscape) / above the bottom
//! dock (portrait), inside the system bars. The whole window when there is no
//! chrome (the HUD is off). The chrome as LAID OUT, so it does not move when the
//! chrome auto-hides in 3D. Any thread.
gsdemo::SafeArea
chrome_safe_area(float w, float h)
{
	float frac[4];
	const float insets[4] = {g_inset_frac[0].load(std::memory_order_relaxed) * w,
	                         g_inset_frac[1].load(std::memory_order_relaxed) * h,
	                         g_inset_frac[2].load(std::memory_order_relaxed) * w,
	                         g_inset_frac[3].load(std::memory_order_relaxed) * h};
	const float dp = g_chrome_px_per_dp.load(std::memory_order_relaxed);
	gsbrowser::chrome_content_area(w, h, dp, insets, /*touch=*/true,
	                               gsbrowser::available() && dp > 0.0f, frac);
	return gsdemo::SafeAreaFrom(frac);
}

//! Advance the refit lerp and publish the interpolated base. No-op when landed.
void
refit_update(float dt_s)
{
	// Poll the window first: a rotation shows up here as a new aspect, and so
	// does the chrome moving between the bottom dock and the side rail (the fit
	// frames against the rect the chrome leaves, not the whole window).
	if (ANativeWindow *win = g_native_window.load(std::memory_order_relaxed)) {
		const int32_t ww = ANativeWindow_getWidth(win);
		const int32_t wh = ANativeWindow_getHeight(win);
		if (ww > 0 && wh > 0) {
			const gsdemo::SafeArea safe = chrome_safe_area((float)ww, (float)wh);
			float sw = (float)ww, sh = (float)wh;
			gsdemo::SafeViewport(safe, sw, sh);
			refit_for_viewport(sw, sh, safe, "viewport change");
		}
	}

	float t = g_vh_t.load(std::memory_order_relaxed);
	if (t >= 1.0f) {
		return;
	}
	t += (kRefitDurationS > 0.0f) ? (dt_s / kRefitDurationS) : 1.0f;
	if (t > 1.0f) {
		t = 1.0f;
	}
	g_vh_t.store(t, std::memory_order_relaxed);
	const float a = g_vh_from.load(std::memory_order_relaxed);
	const float b = g_vh_to.load(std::memory_order_relaxed);
	g_rig_vh.store(a + (b - a) * refit_curve(t), std::memory_order_relaxed);
}

//! A display rig placed on a stored viewpoint (GsDisplayRigPlacement): its size is
//! the pose's, so the rotation refit leaves it alone.
bool g_view_placed = false;

//! Re-derive the base vHeight for a new viewport and start the transition.
//! Retargets in flight rather than restarting, so a rotation that settles in
//! two steps does not snap back to the old value mid-lerp. `vp_w` x `vp_h` is
//! the SAFE viewport (the window scaled to `safe`); the fit runs on it and its
//! vH is scaled back to span the window (common/splat_safe_area.h).
void
refit_for_viewport(float vp_w, float vp_h, const gsdemo::SafeArea &safe, const char *why)
{
	if (!(g_fit_ext_w > 0.0f) || !(g_fit_ext_h > 0.0f)) {
		return; // nothing fitted yet
	}
	if (g_view_placed) {
		return; // a stored viewpoint's size is the pose's
	}
	if (!(vp_w > 0.0f) || !(vp_h > 0.0f)) {
		return;
	}
	// Only the ASPECT moves the fit; ignore a resize that keeps proportions --
	// unless the safe rect itself moved (its centre is the display-plane offset).
	const float a_new = vp_w / vp_h;
	const float a_old = (g_fit_vp_h > 0.0f) ? (g_fit_vp_w / g_fit_vp_h) : -1.0f;
	if (a_old > 0.0f && std::fabs(a_new - a_old) < 1e-3f && !safe.Differs(g_fit_safe)) {
		return;
	}
	const float kFill = g_fit_fill;
	float vh = g_fit_ext_h / kFill;
	const float vh_w = g_fit_ext_w / (kFill * a_new);
	if (vh_w > vh) {
		vh = vh_w;
	}
	vh *= gsdemo::SafeVHeightScale(safe);  // safe vH -> window vH
	if (!(vh > 1e-3f)) {
		return;
	}
	g_fit_vp_w = vp_w;
	g_fit_vp_h = vp_h;
	g_fit_safe = safe;
	g_vh_from.store(g_rig_vh.load(std::memory_order_relaxed),
	                std::memory_order_relaxed);
	g_vh_to.store(vh, std::memory_order_relaxed);
	g_vh_t.store(0.0f, std::memory_order_relaxed);
	LOGI("refit (%s): viewport=%.0fx%.0f aspect=%.3f base %.2f -> %.2f "
	     "(zoom %.2fx preserved)",
	     why, vp_w, vp_h, a_new, g_vh_from.load(std::memory_order_relaxed), vh,
	     g_zoom.load(std::memory_order_relaxed));
}

// Double-tap focus: the UI thread sets a pending tap NDC; the render loop raycasts it
// (needs the located views) and smooth-transitions g_scene_center — the recenter pivot
// build_splat_model rotates about — toward the hit. 3D, so the tapped feature's true
// depth becomes the pivot (and lands at the comfortable ZDP). A reset is a pending
// request too: step_reset_glide starts it.
std::atomic<bool> g_focus_pending{false};
std::atomic<float> g_focus_ndc_x{0.0f};
std::atomic<float> g_focus_ndc_y{0.0f};
std::atomic<bool> g_reset_pending{false};
// Pivot transition state — render-thread-only (g_scene_center is render-local).
bool g_pivot_transitioning = false;
float g_pivot_from[3] = {0, 0, 0};
float g_pivot_to[3] = {0, 0, 0};
float g_pivot_t = 0.0f;
constexpr float kPivotMoveS = 0.28f;
float g_scene_center_orig[3] = {0, 0, 0}; // framed centroid (set at load) — reset target

// ── Stored viewpoints (extras.displayxr.views; 3dgs_common/gs_viewpoints.h) ──
// Render thread only (the dock's presses are served there too). (`g_views` is
// this leg's swapchain views, hence the longer name.)
GsViewpoints g_viewpoints;
GsPhotoLiftSignature g_last_photo_sig;  //!< the loaded scene's, for the views' rig labels
float g_display_h_m = 0.0f;             //!< XR_DXR_display_info: panel height, metres
float g_nominal_z = 0.0f;               //!< ... and the nominal viewing distance
// The load-time display fit, so stepping back to an opening view that names no
// viewpoint restores it.
float g_load_center[3] = {0.0f, 0.0f, 0.0f};
float g_load_vh = 1.0f;
float g_load_yaw = 0.0f;

// Build a quaternion from yaw (about +Y) then pitch (about +X), verbatim from
// common/view_rig_math.h quat_from_yaw_pitch (inlined to avoid an extra include
// path on the Android build). Same convention as the macOS/Windows gauss.
static inline void
orbit_quat_from_yaw_pitch(float yaw, float pitch, XrQuaternionf *out)
{
	float cy = cosf(yaw / 2.0f), sy = sinf(yaw / 2.0f);
	float cp = cosf(pitch / 2.0f), sp = sinf(pitch / 2.0f);
	// q = qYaw * qPitch (yaw applied in the world frame, pitch in the local frame).
	out->w = cy * cp;
	out->x = cy * sp;
	out->y = sy * cp;
	out->z = -sy * sp;
}

std::atomic<int> g_display_rotation{0};
std::atomic<bool> g_runtime_unavailable{false};
uint64_t g_frame_count = 0;

// ─── matrix helpers (column-major float[16]) ─────────────────────────────
struct Mat4 { float m[16]; };

Mat4
view_matrix_from_pose(const XrPosef &pose)
{
	const float x = pose.orientation.x, y = pose.orientation.y;
	const float z = pose.orientation.z, w = pose.orientation.w;
	const float xx = x * x, yy = y * y, zz = z * z;
	const float xy = x * y, xz = x * z, yz = y * z;
	const float wx = w * x, wy = w * y, wz = w * z;

	const float r00 = 1.0f - 2.0f * (yy + zz);
	const float r01 = 2.0f * (xy + wz);
	const float r02 = 2.0f * (xz - wy);
	const float r10 = 2.0f * (xy - wz);
	const float r11 = 1.0f - 2.0f * (xx + zz);
	const float r12 = 2.0f * (yz + wx);
	const float r20 = 2.0f * (xz + wy);
	const float r21 = 2.0f * (yz - wx);
	const float r22 = 1.0f - 2.0f * (xx + yy);

	const float tx = -(r00 * pose.position.x + r01 * pose.position.y + r02 * pose.position.z);
	const float ty = -(r10 * pose.position.x + r11 * pose.position.y + r12 * pose.position.z);
	const float tz = -(r20 * pose.position.x + r21 * pose.position.y + r22 * pose.position.z);

	Mat4 v{};
	v.m[0]  = r00; v.m[1]  = r10; v.m[2]  = r20; v.m[3]  = 0.0f;
	v.m[4]  = r01; v.m[5]  = r11; v.m[6]  = r21; v.m[7]  = 0.0f;
	v.m[8]  = r02; v.m[9]  = r12; v.m[10] = r22; v.m[11] = 0.0f;
	v.m[12] = tx;  v.m[13] = ty;  v.m[14] = tz;  v.m[15] = 1.0f;
	return v;
}

// Asymmetric perspective from the runtime's render-ready off-axis FOV
// (#396 W7). Clean +Y-up — GsRenderer owns the Vulkan Y-down handling at the
// RASTER stage (preprocess.comp), so neither the view nor the projection is
// reflected here. Mirrors mat4_from_xr_fov in macos/main.mm / windows
// (per-platform local helper duplication is the accepted pattern).
Mat4
mat4_from_xr_fov(const XrFovf &fov, float near_z, float far_z)
{
	const float tan_l = std::tan(fov.angleLeft);
	const float tan_r = std::tan(fov.angleRight);
	const float tan_d = std::tan(fov.angleDown);
	const float tan_u = std::tan(fov.angleUp);
	const float tan_w = tan_r - tan_l;
	const float tan_h = tan_u - tan_d;

	Mat4 p{};
	p.m[0]  = 2.0f / tan_w;
	p.m[5]  = 2.0f / tan_h;
	p.m[8]  = (tan_r + tan_l) / tan_w;
	p.m[9]  = (tan_u + tan_d) / tan_h;
	p.m[10] = -(far_z + near_z) / (far_z - near_z);
	p.m[11] = -1.0f;
	p.m[14] = -(2.0f * far_z * near_z) / (far_z - near_z);
	return p;
}

// Display-local eye distance for the ZDP-anchored clip: z of
// (rigPose^-1 * eyeWorld). Degenerates to eye_world.z at identity rig pose.
// Mirrors rig_local_eye_z in cube_handle_vk_android / RigLocalEyeZ on the
// desktop legs.
float
rig_local_eye_z(const XrPosef &rig, const XrVector3f &eye_world)
{
	const float dx = eye_world.x - rig.position.x;
	const float dy = eye_world.y - rig.position.y;
	const float dz = eye_world.z - rig.position.z;
	const float qx = -rig.orientation.x, qy = -rig.orientation.y;
	const float qz = -rig.orientation.z, qw = rig.orientation.w;
	const float cx = qy * dz - qz * dy + qw * dx;
	const float cy = qz * dx - qx * dz + qw * dy;
	return dz + 2.0f * (qx * cy - qy * cx);
}

Mat4
mat4_identity()
{
	Mat4 r{};
	r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
	return r;
}

// Column-major a*b.
Mat4
mat4_mul(const Mat4 &a, const Mat4 &b)
{
	Mat4 r{};
	for (int c = 0; c < 4; ++c) {
		for (int row = 0; row < 4; ++row) {
			float s = 0.0f;
			for (int k = 0; k < 4; ++k) {
				s += a.m[k * 4 + row] * b.m[c * 4 + k];
			}
			r.m[c * 4 + row] = s;
		}
	}
	return r;
}

// Splat model transform (same for both eyes): recenter on the scene centroid
// so the splat straddles the display plane (world origin), then a slow
// turntable spin about Y. NO Y-flip and NO push-back (W7): the renderer's
// raster-stage flip owns Vulkan Y-down, and framing comes from g_rig_vh.
// M = RotY(angle) * Translate(-center)
Mat4
build_splat_model(float angle)
{
	Mat4 recenter = mat4_identity();
	recenter.m[12] = -g_scene_center[0];
	recenter.m[13] = -g_scene_center[1];
	recenter.m[14] = -g_scene_center[2];

	const float c = std::cos(angle), s = std::sin(angle);
	Mat4 roty = mat4_identity();
	roty.m[0] = c;  roty.m[2] = -s;
	roty.m[8] = s;  roty.m[10] = c;

	return mat4_mul(roty, recenter);
}

// ─── OpenXR-Android bring-up (reused verbatim from cube_handle_vk_android) ─
bool
initialize_loader(struct android_app *app)
{
	PFN_xrInitializeLoaderKHR xrInitializeLoaderKHR = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    XR_NULL_HANDLE, "xrInitializeLoaderKHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xrInitializeLoaderKHR));
	if (res != XR_SUCCESS || xrInitializeLoaderKHR == nullptr) {
		LOGE("xrGetInstanceProcAddr(xrInitializeLoaderKHR) failed (%d)", (int)res);
		return false;
	}
	XrLoaderInitInfoAndroidKHR loader_init = {};
	loader_init.type = XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR;
	loader_init.applicationVM = app->activity->vm;
	loader_init.applicationContext = app->activity->clazz;
	res = xrInitializeLoaderKHR(
	    reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR *>(&loader_init));
	log_xr_result("xrInitializeLoaderKHR", res);
	return res == XR_SUCCESS;
}

bool
create_instance(struct android_app *app)
{
	g_runtime_unavailable.store(false, std::memory_order_relaxed);

	// Detect XR_DXR_view_rig (#396 W7) before instance creation; enable it
	// when advertised. Without it the plain locate path still renders but
	// with the device's fixed FOV (no server-side Kooima) — log loudly.
	g_has_view_rig = false;
	{
		uint32_t n = 0;
		if (xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr) ==
		        XR_SUCCESS &&
		    n > 0 && n < 256) {
			XrExtensionProperties props[256];
			for (uint32_t i = 0; i < n; ++i) {
				props[i] = {};
				props[i].type = XR_TYPE_EXTENSION_PROPERTIES;
			}
			if (xrEnumerateInstanceExtensionProperties(nullptr, n, &n, props) ==
			    XR_SUCCESS) {
				for (uint32_t i = 0; i < n; ++i) {
					if (std::strcmp(props[i].extensionName,
					                XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0) {
						g_has_view_rig = true;
					}
					if (std::strcmp(props[i].extensionName,
					                XR_DXR_DISPLAY_INFO_EXTENSION_NAME) == 0) {
						g_has_display_info = true;
					}
				}
			}
		}
	}
	LOGI("XR_DXR_view_rig: %s", g_has_view_rig ? "AVAILABLE" : "NOT FOUND");
	if (!g_has_view_rig) {
		LOGW("XR_DXR_view_rig missing — falling back to plain xrLocateViews "
		     "(fixed device FOV, no server-side Kooima; expect degraded 3D)");
	}

	const char *extensions[5] = {
	    XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
	    XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME,
	};
	uint32_t extension_count = 2;
	if (g_has_view_rig) {
		extensions[extension_count++] = XR_DXR_VIEW_RIG_EXTENSION_NAME;
	}
	if (g_has_display_info) {
		extensions[extension_count++] = XR_DXR_DISPLAY_INFO_EXTENSION_NAME;
	}
	XrInstanceCreateInfoAndroidKHR android_info = {};
	android_info.type = XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR;
	android_info.applicationVM = app->activity->vm;
	android_info.applicationActivity = app->activity->clazz;

	XrInstanceCreateInfo create_info = {};
	create_info.type = XR_TYPE_INSTANCE_CREATE_INFO;
	create_info.next = &android_info;
	std::strncpy(create_info.applicationInfo.applicationName,
	             "DXR Splat Viewer", XR_MAX_APPLICATION_NAME_SIZE - 1);
	create_info.applicationInfo.applicationVersion = 1;
	std::strncpy(create_info.applicationInfo.engineName, "displayxr",
	             XR_MAX_ENGINE_NAME_SIZE - 1);
	create_info.applicationInfo.engineVersion = 1;
	create_info.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
	create_info.enabledExtensionCount = extension_count;
	create_info.enabledExtensionNames = extensions;

	XrResult res = XR_ERROR_RUNTIME_UNAVAILABLE;
	for (int attempt = 0; attempt < 5; ++attempt) {
		res = xrCreateInstance(&create_info, &g_instance);
		if (res != XR_ERROR_RUNTIME_UNAVAILABLE) {
			break;
		}
		LOGW("xrCreateInstance: runtime unavailable (attempt %d/5); launch the "
		     "DisplayXR app once if this persists…", attempt + 1);
		usleep(400 * 1000);
	}
	log_xr_result("xrCreateInstance", res);
	if (res != XR_SUCCESS) {
		if (res == XR_ERROR_RUNTIME_UNAVAILABLE) {
			g_runtime_unavailable.store(true, std::memory_order_relaxed);
		}
		return false;
	}
	LOGI("ANDROID_POC_SENTINEL xrCreateInstance=XR_SUCCESS");
	return true;
}

bool
query_system_and_graphics_reqs()
{
	XrSystemGetInfo sys_info = {};
	sys_info.type = XR_TYPE_SYSTEM_GET_INFO;
	sys_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	XrResult res = xrGetSystem(g_instance, &sys_info, &g_system_id);
	log_xr_result("xrGetSystem(HMD)", res);
	if (res != XR_SUCCESS) {
		sys_info.formFactor = XR_FORM_FACTOR_HANDHELD_DISPLAY;
		res = xrGetSystem(g_instance, &sys_info, &g_system_id);
		log_xr_result("xrGetSystem(HANDHELD)", res);
		if (res != XR_SUCCESS) {
			return false;
		}
	}

	// runtime#1486: pick the view configuration before anything view-typed runs
	// (create_swapchains / xrBeginSession / xrLocateViews all read this). The
	// helper degrades to PRIMARY_STEREO on a runtime that does not advertise
	// PRIMARY_MULTIVIEW_DXR, or when XR_DXR_display_info was not enabled.
	g_view_config_type = DxrSelectViewConfigType(g_instance, g_system_id);
	LOGI("View configuration: %s", DxrViewConfigTypeName(g_view_config_type));

	// Panel pixels for the load-time auto-fit. XR_DXR_display_info reports the
	// native panel directly, which is the viewport the fit rule wants (this app
	// is fullscreen, so window == panel). Falls back to per-view / view_scale,
	// the same recovery dxr::PanelPixelsFromView performs.
	if (g_has_display_info) {
		XrDisplayInfoDXR di = {};
		di.type = XR_TYPE_DISPLAY_INFO_DXR;
		XrSystemProperties sysprops = {};
		sysprops.type = XR_TYPE_SYSTEM_PROPERTIES;
		sysprops.next = &di;
		if (xrGetSystemProperties(g_instance, g_system_id, &sysprops) ==
		    XR_SUCCESS) {
			if (di.displayPixelWidth > 0 && di.displayPixelHeight > 0) {
				g_panel_px_w = di.displayPixelWidth;
				g_panel_px_h = di.displayPixelHeight;
			} else if (di.recommendedViewScaleX > 0.0f &&
			           di.recommendedViewScaleY > 0.0f) {
				// No panel size reported — recover it from the recommended
				// view scale, which is recommended_px / display_px.
				g_panel_px_w = 0; // filled in create_swapchains once views exist
				g_panel_px_h = 0;
			}
			g_display_h_m = di.displaySizeMeters.height;
			g_nominal_z = di.nominalViewerPositionInDisplaySpace.z;
			LOGI("display_info: panel=%ux%u view_scale=(%.3f,%.3f)",
			     di.displayPixelWidth, di.displayPixelHeight,
			     di.recommendedViewScaleX, di.recommendedViewScaleY);
		} else {
			LOGW("xrGetSystemProperties(XrDisplayInfoDXR) failed — auto-fit "
			     "falls back to the per-view aspect");
		}
	}

	PFN_xrGetVulkanGraphicsRequirements2KHR get_reqs = nullptr;
	res = xrGetInstanceProcAddr(
	    g_instance, "xrGetVulkanGraphicsRequirements2KHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&get_reqs));
	if (res != XR_SUCCESS || get_reqs == nullptr) {
		LOGE("xrGetInstanceProcAddr(GraphicsRequirements2) failed (%d)", (int)res);
		return false;
	}
	XrGraphicsRequirementsVulkanKHR reqs = {};
	reqs.type = XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR;
	res = get_reqs(g_instance, g_system_id, &reqs);
	log_xr_result("xrGetVulkanGraphicsRequirements2KHR", res);
	if (res != XR_SUCCESS) {
		return false;
	}
	g_required_vk_version = reqs.minApiVersionSupported;
	return true;
}

bool
create_vulkan_instance()
{
	PFN_xrCreateVulkanInstanceKHR xr_create_vk_instance = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    g_instance, "xrCreateVulkanInstanceKHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xr_create_vk_instance));
	if (res != XR_SUCCESS || xr_create_vk_instance == nullptr) {
		LOGE("xrGetInstanceProcAddr(CreateVulkanInstance) failed (%d)", (int)res);
		return false;
	}
	VkApplicationInfo app_info = {};
	app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app_info.pApplicationName = "DXR Splat Viewer";
	app_info.applicationVersion = 1;
	app_info.pEngineName = "displayxr";
	app_info.engineVersion = 1;
	app_info.apiVersion = VK_MAKE_VERSION(
	    XR_VERSION_MAJOR(g_required_vk_version),
	    XR_VERSION_MINOR(g_required_vk_version), 0);

	VkInstanceCreateInfo vk_ci = {};
	vk_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	vk_ci.pApplicationInfo = &app_info;

	XrVulkanInstanceCreateInfoKHR xr_ci = {};
	xr_ci.type = XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR;
	xr_ci.systemId = g_system_id;
	xr_ci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
	xr_ci.vulkanCreateInfo = &vk_ci;

	VkResult vk_result = VK_SUCCESS;
	res = xr_create_vk_instance(g_instance, &xr_ci, &g_vk_instance, &vk_result);
	log_xr_result("xrCreateVulkanInstanceKHR", res);
	if (res != XR_SUCCESS || vk_result != VK_SUCCESS) {
		LOGE("xrCreateVulkanInstanceKHR vk_result=%d", (int)vk_result);
		return false;
	}
	return true;
}

bool
pick_physical_device()
{
	PFN_xrGetVulkanGraphicsDevice2KHR xr_get_phys = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    g_instance, "xrGetVulkanGraphicsDevice2KHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xr_get_phys));
	if (res != XR_SUCCESS || xr_get_phys == nullptr) {
		LOGE("xrGetInstanceProcAddr(GraphicsDevice2) failed (%d)", (int)res);
		return false;
	}
	XrVulkanGraphicsDeviceGetInfoKHR info = {};
	info.type = XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR;
	info.systemId = g_system_id;
	info.vulkanInstance = g_vk_instance;
	res = xr_get_phys(g_instance, &info, &g_vk_phys_device);
	log_xr_result("xrGetVulkanGraphicsDevice2KHR", res);
	return res == XR_SUCCESS;
}

bool
create_vulkan_device()
{
	uint32_t qf_count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(g_vk_phys_device, &qf_count, nullptr);
	if (qf_count == 0) {
		LOGE("No Vulkan queue families");
		return false;
	}
	VkQueueFamilyProperties qf_props[16] = {};
	const uint32_t qf_cap = sizeof(qf_props) / sizeof(qf_props[0]);
	if (qf_count > qf_cap) {
		qf_count = qf_cap;
	}
	vkGetPhysicalDeviceQueueFamilyProperties(g_vk_phys_device, &qf_count, qf_props);

	g_vk_queue_family = UINT32_MAX;
	for (uint32_t i = 0; i < qf_count; ++i) {
		if (qf_props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
			g_vk_queue_family = i;
			break;
		}
	}
	if (g_vk_queue_family == UINT32_MAX) {
		LOGE("No graphics-capable queue family");
		return false;
	}

	const float priority = 1.0f;
	VkDeviceQueueCreateInfo qci = {};
	qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	qci.queueFamilyIndex = g_vk_queue_family;
	qci.queueCount = 1;
	qci.pQueuePriorities = &priority;

	// shaderInt64 is NO LONGER needed: the 3dgs sort uses 32-bit packed keys
	// (the whole point of the Adreno port — Adreno has no shaderInt64).
	// render.comp writes a writeonly image2D without a format qualifier, so
	// request shaderStorageImageWriteWithoutFormat when available. The
	// runtime's xrCreateVulkanDeviceKHR copies pEnabledFeatures through
	// verbatim (oxr_vk_create_vulkan_device).
	VkPhysicalDeviceFeatures supported = {};
	vkGetPhysicalDeviceFeatures(g_vk_phys_device, &supported);

	VkPhysicalDeviceFeatures features = {};
	features.shaderStorageImageWriteWithoutFormat =
	    supported.shaderStorageImageWriteWithoutFormat;

	VkDeviceCreateInfo dci = {};
	dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;
	dci.pEnabledFeatures = &features;

	PFN_xrCreateVulkanDeviceKHR xr_create_vk_device = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    g_instance, "xrCreateVulkanDeviceKHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xr_create_vk_device));
	if (res != XR_SUCCESS || xr_create_vk_device == nullptr) {
		LOGE("xrGetInstanceProcAddr(CreateVulkanDevice) failed (%d)", (int)res);
		return false;
	}
	XrVulkanDeviceCreateInfoKHR xr_ci = {};
	xr_ci.type = XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR;
	xr_ci.systemId = g_system_id;
	xr_ci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
	xr_ci.vulkanPhysicalDevice = g_vk_phys_device;
	xr_ci.vulkanCreateInfo = &dci;

	VkResult vk_result = VK_SUCCESS;
	res = xr_create_vk_device(g_instance, &xr_ci, &g_vk_device, &vk_result);
	log_xr_result("xrCreateVulkanDeviceKHR", res);
	if (res != XR_SUCCESS || vk_result != VK_SUCCESS) {
		LOGE("xrCreateVulkanDeviceKHR vk_result=%d", (int)vk_result);
		return false;
	}
	vkGetDeviceQueue(g_vk_device, g_vk_queue_family, 0, &g_vk_queue);
	LOGI("Vulkan device ready: queue_family=%u", g_vk_queue_family);
	return true;
}

bool
create_session()
{
	XrGraphicsBindingVulkanKHR binding = {};
	binding.type = XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR;
	binding.instance = g_vk_instance;
	binding.physicalDevice = g_vk_phys_device;
	binding.device = g_vk_device;
	binding.queueFamilyIndex = g_vk_queue_family;
	binding.queueIndex = 0;

	XrSessionCreateInfo ci = {};
	ci.type = XR_TYPE_SESSION_CREATE_INFO;
	ci.next = &binding;
	ci.systemId = g_system_id;
	XrResult res = xrCreateSession(g_instance, &ci, &g_session);
	log_xr_result("xrCreateSession", res);
	return res == XR_SUCCESS;
}

// Publish the rendering-mode table (g_mode_table, just re-read) into the
// g_rmode_* arrays, each mode in the slot its modeIndex names. Called at
// bring-up and again on XrEventDataRenderingModeTableChangedDXR (display_info
// v27): a live 3D-mode switch may remap an entry while the active index stays.
// The atlas swapchain is never recreated: this leg submits two views whatever
// the mode, and the compositor clamps them to the active mode's tiles.
void
apply_mode_table()
{
	if (!g_mode_table.lastRefreshOk()) {
		LOGW("xrEnumerateDisplayRenderingModesDXR failed; keeping the previous mode table");
		return;
	}
	uint32_t vc[kMaxModes] = {};
	bool d3[kMaxModes] = {}, req[kMaxModes] = {};
	char names[kMaxModes][64] = {};
	uint32_t count = 0;
	int32_t active = -1;
	for (const XrDisplayRenderingModeInfoDXR &m : g_mode_table.modes()) {
		LOGI("RMODE idx=%u \"%s\" views=%u tiles=%ux%u hw3D=%d active=%d requestable=%d", m.modeIndex,
		     m.modeName, m.viewCount, m.tileColumns, m.tileRows, (int)m.hardwareDisplay3D, (int)m.isActive,
		     (int)m.isRequestable);
		if (m.modeIndex >= kMaxModes) {
			continue;
		}
		vc[m.modeIndex] = m.viewCount > 0 ? m.viewCount : 1;
		d3[m.modeIndex] = m.hardwareDisplay3D == XR_TRUE;
		req[m.modeIndex] = m.isRequestable == XR_TRUE;
		std::strncpy(names[m.modeIndex], m.modeName, sizeof(names[0]) - 1);
		count = std::max(count, m.modeIndex + 1);
		if (m.isActive) {
			active = (int32_t)m.modeIndex;
		}
	}
	std::memcpy(g_rmode_vc, vc, sizeof(vc));
	std::memcpy(g_rmode_3d, d3, sizeof(d3));
	std::memcpy(g_rmode_requestable, req, sizeof(req));
	std::memcpy(g_rmode_names, names, sizeof(names));
	g_rmode_count = count;
	if (active >= 0) {
		g_rmode_current.store((uint32_t)active, std::memory_order_relaxed);
	}
	LOGI("Display rendering modes: %u, current=%u", count, g_rmode_current.load(std::memory_order_relaxed));
}

// Resolve the rendering-mode entry points and read the table. Best-effort: without
// them the chrome's 2D | 3D switch is hidden and the Library borrows no mode.
bool
enumerate_rendering_modes()
{
	if (!g_has_display_info) {
		LOGI("XR_DXR_display_info not enabled: no rendering-mode switch");
		return true;
	}
	xrGetInstanceProcAddr(g_instance, "xrEnumerateDisplayRenderingModesDXR",
	                      reinterpret_cast<PFN_xrVoidFunction *>(&g_pfn_enum_modes));
	xrGetInstanceProcAddr(g_instance, "xrRequestDisplayRenderingModeDXR",
	                      reinterpret_cast<PFN_xrVoidFunction *>(&g_pfn_request_mode));
	if (g_pfn_enum_modes == nullptr || g_pfn_request_mode == nullptr) {
		LOGI("Rendering-mode entry points not resolved: no rendering-mode switch");
		g_pfn_enum_modes = nullptr;
		g_pfn_request_mode = nullptr;
		return true;
	}
	g_mode_table.refresh(g_pfn_enum_modes, g_session);
	apply_mode_table();
	return true;
}

bool
create_swapchains()
{
	uint32_t expected_view_count = 0;
	XrResult res = xrEnumerateViewConfigurationViews(
	    g_instance, g_system_id, g_view_config_type,
	    0, &expected_view_count, nullptr);

	// runtime#1486: this leg renders a FIXED kViewCount atlas. Under
	// PRIMARY_MULTIVIEW_DXR the runtime reports the device MAX across rendering
	// modes, which on a future >2-view Android panel would exceed what this
	// render path can fill. Rather than fail startup (what the bare `!=` check
	// used to do), fall back to PRIMARY_STEREO — which the runtime guarantees
	// reports exactly 2 — and carry on. Only a PRIMARY_STEREO that still
	// disagrees is fatal.
	if (res == XR_SUCCESS && expected_view_count != kViewCount &&
	    g_view_config_type != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
		LOGI("%s reports %u views; this leg is fixed at %u — falling back to PRIMARY_STEREO",
		     DxrViewConfigTypeName(g_view_config_type), expected_view_count, kViewCount);
		g_view_config_type = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
		res = xrEnumerateViewConfigurationViews(
		    g_instance, g_system_id, g_view_config_type,
		    0, &expected_view_count, nullptr);
	}
	if (res != XR_SUCCESS || expected_view_count != kViewCount) {
		LOGE("Expected %u views, runtime reports %u", kViewCount, expected_view_count);
		return false;
	}
	XrViewConfigurationView view_configs[kViewCount] = {};
	for (uint32_t i = 0; i < kViewCount; ++i) {
		view_configs[i].type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
	}
	res = xrEnumerateViewConfigurationViews(
	    g_instance, g_system_id, g_view_config_type,
	    kViewCount, &expected_view_count, view_configs);
	if (res != XR_SUCCESS) {
		log_xr_result("xrEnumerateViewConfigurationViews", res);
		return false;
	}

	uint32_t format_count = 0;
	res = xrEnumerateSwapchainFormats(g_session, 0, &format_count, nullptr);
	if (res != XR_SUCCESS || format_count == 0) {
		log_xr_result("xrEnumerateSwapchainFormats(count)", res);
		return false;
	}
	int64_t formats[64] = {};
	if (format_count > 64) {
		format_count = 64;
	}
	res = xrEnumerateSwapchainFormats(g_session, format_count, &format_count, formats);
	if (res != XR_SUCCESS) {
		log_xr_result("xrEnumerateSwapchainFormats(fill)", res);
		return false;
	}
	// _SRGB first (INV-4.6). This leg used to prefer {R8G8B8A8_UNORM,
	// B8G8R8A8_UNORM}; since runtime v2.21.7 (#1589) an UNORM swapchain is read
	// as LINEAR and sRGB-encoded on the way to the panel, so the renderer's
	// display-referred bytes were encoded twice — washed out on the tablet.
	// On an _SRGB swapchain gsCmdBlitToSwapchain (scratch + vkCmdCopyImage)
	// lands them byte-exact. Same helper as the macOS and Linux legs.
	g_swapchain_format = (VkFormat)gsChooseSwapchainFormat(formats, format_count);
	LOGI("Chose swapchain format: 0x%x", (uint32_t)g_swapchain_format);

	// Every view's tile is the recommended per-view rect; the atlas holds them
	// side by side (kViewCount x 1). Sized once, never reallocated.
	uint32_t tile_w = 0, tile_h = 0;
	for (uint32_t i = 0; i < kViewCount; ++i) {
		tile_w = std::max(tile_w, view_configs[i].recommendedImageRectWidth);
		tile_h = std::max(tile_h, view_configs[i].recommendedImageRectHeight);
	}
	for (uint32_t i = 0; i < kViewCount; ++i) {
		g_views[i].width = tile_w;
		g_views[i].height = tile_h;
	}
	g_atlas_w = tile_w * kViewCount;
	g_atlas_h = tile_h;

	XrSwapchainCreateInfo ci = {};
	ci.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
	// MUTABLE_FORMAT: the renderer writes the _SRGB image through an UNORM
	// view (its present pass) instead of a scratch + vkCmdCopyImage, which
	// on Adreno allocated and zeroed GPU memory inside the driver every
	// frame (#143). Paired with g_gs.setSwapchainMutableFormat(true).
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
	                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
	                XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
	ci.format = g_swapchain_format;
	ci.sampleCount = view_configs[0].recommendedSwapchainSampleCount;
	ci.width = g_atlas_w;
	ci.height = g_atlas_h;
	ci.faceCount = 1;
	ci.arraySize = 1;
	ci.mipCount = 1;
	res = xrCreateSwapchain(g_session, &ci, &g_atlas_swapchain);
	if (res != XR_SUCCESS) {
		log_xr_result("xrCreateSwapchain", res);
		return false;
	}
	uint32_t img_count = 0;
	res = xrEnumerateSwapchainImages(g_atlas_swapchain, 0, &img_count, nullptr);
	if (res != XR_SUCCESS) {
		log_xr_result("xrEnumerateSwapchainImages(count)", res);
		return false;
	}
	if (img_count > 8) {
		img_count = 8;
	}
	for (uint32_t j = 0; j < img_count; ++j) {
		g_atlas_images[j].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR;
	}
	res = xrEnumerateSwapchainImages(
	    g_atlas_swapchain, img_count, &img_count,
	    reinterpret_cast<XrSwapchainImageBaseHeader *>(g_atlas_images));
	if (res != XR_SUCCESS) {
		log_xr_result("xrEnumerateSwapchainImages(fill)", res);
		return false;
	}
	g_atlas_image_count = img_count;
	LOGI("Atlas swapchain: %ux%u (%u tiles of %ux%u), %u images", g_atlas_w, g_atlas_h,
	     kViewCount, tile_w, tile_h, img_count);
	return true;
}

bool
create_reference_space()
{
	XrReferenceSpaceCreateInfo ci = {};
	ci.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
	ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
	ci.poseInReferenceSpace.orientation = {0, 0, 0, 1};
	ci.poseInReferenceSpace.position = {0, 0, 0};
	XrResult res = xrCreateReferenceSpace(g_session, &ci, &g_app_space);
	log_xr_result("xrCreateReferenceSpace(LOCAL)", res);
	return res == XR_SUCCESS;
}

// Initialize the 3DGS renderer against the runtime's Vulkan resources.
bool
gs_init()
{
	if (!g_gs.init(g_vk_instance, g_vk_phys_device, g_vk_device, g_vk_queue,
	               g_vk_queue_family, g_views[0].width, g_views[0].height)) {
		LOGE("GsAdrenoRenderer::init failed");
		return false;
	}
	// create_swapchains() asked for XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT (#143).
	g_gs.setSwapchainMutableFormat(true);
	// The Adreno/TBDR-native renderer self-tunes: it reads debug.dxr.gs.scale /
	// .keep / .minalpha internally in init() (PR #44), so the old compute-era
	// setRenderScale / setKeepFraction / setCullMinOpacity calls are gone — those
	// methods don't exist on this renderer.
	g_gs_ready = true;
	// The Library's picture of a user scene (gs_thumbnail.h): written off this thread, the
	// cache kept to its limit, and the Library told so it can show it.
	{
		const char *why = "";
		g_thumb.setEnabled(GsThumbnailsEnabledFromEnv(&why));
		if (g_thumb.enabled() && g_thumb.init(g_vk_phys_device, g_vk_device, g_vk_queue, g_vk_queue_family,
		                                      g_swapchain_format, g_views[0].width, g_views[0].height)) {
			g_thumb.setOnWritten([](bool ok, const std::string &path) {
				if (!ok) return;
				dxr::library::TrimThumbnailCache(g_thumbs_dir);
				gsbrowser::thumbnails_changed();
				LOGI("Thumbnail written: %s", path.c_str());
			});
			LOGI("Thumbnails on (%s)", why);
		} else {
			LOGI("Thumbnails off (%s)", why);
		}
	}
	LOGI("GsAdrenoRenderer initialized (%ux%u/eye)", g_views[0].width, g_views[0].height);
	return true;
}

// Copy a bundled scene (an APK asset: a Library sample) into app-private storage at
// `out_path` -- the scene loaders take a filesystem path. On the loader's worker
// (AAssetManager may be used from any thread); gives up when `cancel` is set.
bool
stage_asset(AAssetManager *mgr, const std::string &name, const std::string &out_path, const std::atomic<bool> &cancel)
{
	if (cancel.load()) return false;
	AAsset *asset = AAssetManager_open(mgr, name.c_str(), AASSET_MODE_STREAMING);
	if (asset == nullptr) {
		LOGE("%s not found in assets", name.c_str());
		return false;
	}
	bool ok = false;
	FILE *f = std::fopen(out_path.c_str(), "wb");
	if (f != nullptr) {
		ok = true;
		std::vector<char> buf(1 << 20);
		int n = 0;
		while (ok && (n = AAsset_read(asset, buf.data(), buf.size())) > 0)
			ok = std::fwrite(buf.data(), 1, (size_t)n, f) == (size_t)n && !cancel.load();
		ok = ok && n == 0;
		ok = (std::fclose(f) == 0) && ok;
	}
	AAsset_close(asset);
	if (!ok && !cancel.load()) LOGE("failed to stage %s to %s", name.c_str(), out_path.c_str());
	return ok;
}

// End a reset glide where it is, or one that waits to start.
void
stop_reset_glide()
{
	std::lock_guard<std::mutex> lk(g_orbit_mutex);
	g_reset_pending.store(false, std::memory_order_relaxed);
	g_orbit_motion.stop();
}

// Once a frame, before the rig pose is read: start a requested reset and advance the
// glide. Yaw (the short way round), pitch, zoom and pivot arrive together
// (gs_orbit_motion.h, as the reset on the desktop).
void
step_reset_glide(float dt)
{
	std::lock_guard<std::mutex> lk(g_orbit_mutex);
	gsorbit::OrbitPose pose;
	pose.yaw = g_orbit_yaw.load(std::memory_order_relaxed);
	pose.pitch = g_orbit_pitch.load(std::memory_order_relaxed);
	pose.zoom = g_zoom.load(std::memory_order_relaxed);
	for (int a = 0; a < 3; a++) pose.pos[a] = g_scene_center[a];
	// A move between viewpoints ends first: it writes the orbit itself.
	if (!g_viewpoints.trans.Moving() && g_reset_pending.exchange(false, std::memory_order_acquire)) {
		gsorbit::OrbitPose home;  // the camera rig's scene orbit rests at 0, 0
		// A photo scene's glide starts inside the cone it turns in.
		if (orbit_in_cone()) photo_cone().Clamp(pose.yaw, pose.pitch);
		if (!g_camera_rig_active) {
			// The turntable's turn is undone as well: it becomes part of the yaw.
			pose.yaw -= g_spin_angle;
			g_spin_angle = 0.0f;
			home.yaw = g_open_yaw.load(std::memory_order_relaxed);
			home.pitch = g_open_pitch.load(std::memory_order_relaxed);
		}
		for (int a = 0; a < 3; a++) home.pos[a] = g_scene_center_orig[a];
		g_pivot_transitioning = false;
		g_orbit_motion.startReset(pose, home);
	}
	if (!g_orbit_motion.step(dt, pose)) {
		// A photo scene is looked at from where it was taken: once the fingers are off,
		// the turn eases back to that view. A new touch takes over at once.
		if (!orbit_in_cone() || g_touch_down.load(std::memory_order_relaxed) ||
		    g_viewpoints.trans.Moving())
			return;
		photo_cone().Relax(dt, pose.yaw, pose.pitch);
		// The zoom too on the camera rig, which does not show it. On the display rig the
		// pinch is the user's: it stays until a reset.
		if (g_camera_rig_active) {
			const float k = 1.0f - expf(-dt / kGsPhotoRelaxS);
			const float lz = logf(pose.zoom > 1e-3f ? pose.zoom : 1e-3f);
			pose.zoom = expf(lz - lz * k);
			if (fabsf(pose.zoom - 1.0f) < 1e-4f) pose.zoom = 1.0f;
		}
		g_orbit_yaw.store(pose.yaw, std::memory_order_relaxed);
		g_orbit_pitch.store(pose.pitch, std::memory_order_relaxed);
		g_zoom.store(pose.zoom, std::memory_order_relaxed);
		return;
	}
	g_orbit_yaw.store(pose.yaw, std::memory_order_relaxed);
	g_orbit_pitch.store(pose.pitch, std::memory_order_relaxed);
	g_zoom.store(pose.zoom, std::memory_order_relaxed);
	for (int a = 0; a < 3; a++) g_scene_center[a] = pose.pos[a];
}

// How far a drag may tilt, for the rig and the view just framed: a scene that stands on a
// ground is not seen from below (gs_roam.h). A photo scene has its own cone, on either rig.
void
update_pitch_range()
{
	const bool ground = !orbit_in_cone() &&
	                    GsSceneHasGround(g_gs.sceneCamera(), g_gs.sceneMeasurements());
	const float open = g_camera_rig_active ? 0.0f : g_open_pitch.load(std::memory_order_relaxed);
	std::lock_guard<std::mutex> lk(g_orbit_mutex);
	g_pitch_range = gsorbit::OrbitPitchRange(kOrbitPitchLimit, ground, open);
	LOGI("Orbit: %s, pitch %.0f..%.0f deg", ground ? "stands on a ground" : "no ground",
	     g_pitch_range.min * 57.2957795f, g_pitch_range.max * 57.2957795f);
}

// Which rig frames the loaded scene, from g_rig_flags: all-unset (every load)
// means the file decides -- a `camera` block or a photo-lift signature means the
// camera rig, otherwise the display rig and the auto-fit. The chrome's Object |
// Scene switch re-runs this with the rig named (switch_rig).
void
apply_rig_for_camera(const GsSceneCamera &view_cam)
{
	// Which rig frames this scene? The file decides (there are no CLI overrides
	// on this arm; only the chrome's Object | Scene switch names a rig) — a
	// `camera` block means the camera rig, its absence means the display rig and
	// the auto-fit (fit_loaded_scene). A camera rig that cannot be resolved falls
	// back to the display rig with a WARN rather than inventing intrinsics.
	g_camera_rig_active = false;
	stop_reset_glide();  // a new framing: nothing to glide back from
	// The view's dxr.ipd_factor as the display rig takes it (read on that rig only).
	g_display_file_ipd = GsDisplayRigFileIpd(view_cam);
	g_display_file_parallax = GsDisplayRigFileParallax(view_cam);
	{
		const GsSceneCamera &cam = view_cam;
		// The last step of the waterfall: when nothing has declared a rig,
		// ask the cloud whether it looks like a photograph. This arm has no
		// command line at all, so on Android it is the ONLY way a block-less
		// lift can reach the camera rig.
		const GsPhotoLiftSignature sig =
		    GsDetectPhotoLift(g_gs.sceneMeasurements(), g_gs.fitBounds());
		LOGI("Photo-lift signature: front=%.4f%% (need %.1f%%) focal=%.1fmm-eq [%s] "
		     "origin-outside=%.3f (need %.3f) -> %s%s%s",
		     sig.forwardFraction * 100.0f, kGsPhotoLiftMinForwardFrac * 100.0f,
		     sig.focal35mm, sig.focalGatePassed ? "lens" : "not a lens",
		     sig.originOutsideRatio, kGsPhotoLiftMinOriginOutside,
		     sig.isPhotoLift ? "PHOTO LIFT" : "object scan",
		     sig.failedTerm ? " (" : "",
		     sig.failedTerm ? (std::string(sig.failedTerm) + ")").c_str() : "");
		g_last_photo_sig = sig;
		g_photo_scene = GsIsPhotoScene(g_gs.sceneCamera(), sig);
		if (GsSelectRigKind(cam, g_rig_flags, nullptr, &sig) == GsRigKind::Camera) {
			float bounds_depth = 0.0f;
			float bc[3], be[3];
			// Only the main object's forward depth is wanted here, as a
			// coarse focus fallback; the fit bounds were measured at load
			// by the shared module (gs_scene_fit.h).
			const GsFitBounds &fb = g_gs.fitBounds();
			if (fb.valid && -fb.center[2] > 0.0f) {
				bounds_depth = -fb.center[2];
			}
			// The v2 waterfall takes everything the cloud says in one
			// struct, measured at load: the vertices are long gone by now.
			GsRigResolveInput rig_in;
			rig_in.measurements = &g_gs.sceneMeasurements();
			rig_in.boundsForwardDepthM = bounds_depth;
			std::string why;
			if (GsResolveCameraRig(cam, g_rig_flags, rig_in, g_cam_rig, &why)) {
				g_camera_rig_active = true;
				g_photo_focus_range =
				    GsPhotoFocusRangeFor(g_cam_rig, g_gs.sceneMeasurements().depthSamples);
				g_photo_focus = GsPhotoFocusClampStep(g_photo_focus_range, g_photo_focus);
				LOGI("Focus range: %.3f .. %.3f m around %.3f m (%s)", g_photo_focus_range.nearM,
				     g_photo_focus_range.farM, g_photo_focus_range.authoredM,
				     g_photo_focus_range.measured ? "content depth" : "not measured");
				g_cam_rig_rest_sampled = false;  // a new scene, a new camera
				g_spin_angle = 0.0f;             // no turntable on a photo lift
				update_pitch_range();
				LOGI("Camera rig: fx=%.3f fy=%.3f cx=%.1f cy=%.1f %dx%d "
				     "baseline=%.4fm pivot=%.3fm (%s)",
				     g_cam_rig.fx, g_cam_rig.fy, g_cam_rig.cx, g_cam_rig.cy,
				     g_cam_rig.width, g_cam_rig.height, g_cam_rig.baselineM,
				     g_cam_rig.pivotM, g_cam_rig.focusSource.c_str());
			} else {
				LOGW("Camera rig requested but %s — framing with the display rig",
				     why.c_str());
			}
		}
	}
}

// The display rig's load-time fit; see the long comment inside. Runs for every
// scene (under the camera rig its outputs are simply not read), so a later
// switch to the display rig finds it ready.
void
fit_loaded_scene()
{
	// Auto-frame (W7): recenter on the robust scene centroid (so the splat
	// straddles the display plane at the origin) and derive the virtual
	// display height so the scene caps at 80% of the view in BOTH axes.
	// The block below mirrors displayxr-common auto_fit.h AutoFitVHeight
	// (the desktop legs call the header directly; the Android CMake does not
	// pull displayxr-common, so the rule is inlined here). Viewport = the
	// PANEL, whose aspect is reconstructed from the per-view swapchain rect
	// (valid by now: gs_init runs before this and g_gs_ready gates entry).
	// The per-view rect alone is the WRONG viewport: the runtime recommends
	// display_pixels × the mode's view scale, and a 2-view mode tiles
	// side-by-side with scale 0.5×1.0 — so per-view aspect is HALF the panel
	// aspect. Multiplying the width back by the view count recovers the true
	// panel aspect (the same grid-cancellation the modelviewer Android leg
	// does with the mode's real tile counts, specialized to kViewCount = 2
	// horizontal tiles). getRobustSceneBounds bakes NO comfort margin, so the
	// fill fraction is the shared default 0.80 — unlike the desktop legs,
	// which compensate getMainObjectBounds' 1.10x bake with 0.88.
	float ext[3] = {1.0f, 1.0f, 1.0f};
	if (g_gs.getRobustSceneBounds(0.05f, 0.95f, g_scene_center, ext)) {
		// Remember the framed centroid as the long-press reset target.
		g_scene_center_orig[0] = g_scene_center[0];
		g_scene_center_orig[1] = g_scene_center[1];
		g_scene_center_orig[2] = g_scene_center[2];
		// The bounds are percentiles over gaussian CENTRES, so they under-report
		// what is actually drawn and the asset renders larger than `kFill`.
		// Measured on device for the bundled scene:
		//
		//   p05_95 width 1.474   (what this used to fit)
		//   p01_99 width 1.715   = 1.164x   -- the percentile trim
		//   visible             ~= 1.25x    -- from "the asset fits the width
		//                                      exactly" when 0.80 was asked for
		//
		// So the trim explains ~1.16x and the remaining ~1.07x is the splat
		// FOOTPRINT: a percentile over centres cannot see how far each blob
		// extends past its own centre, and the per-gaussian scales live GPU-side
		// so the CPU cannot measure it here.
		//
		// Fix the BOX, not the fill: `kFill` keeps the shared rule's meaning
		// (the asset occupies 80% of the viewport), and the box is corrected to
		// approximate the asset. Widen to [1%,99%] -- still trims true floaters
		// -- then inflate by the footprint term.
		//
		// kSplatFootprint is calibrated against ONE asset and ONE visual
		// judgement, so treat it as an estimate, not a constant of nature. The
		// desktop legs do the same kind of correction in the other direction:
		// their bounds bake a 1.10x margin and they use fill 0.88 to cancel it.
		constexpr float kSplatFootprint = 1.07f;
		const float kFill = 0.8f;
		// Viewport = the PANEL. This app is fullscreen, so window == panel;
		// XR_DXR_display_info reports it directly.
		//
		// It used to be reconstructed as per-view width x kViewCount. That
		// reconstructs the ATLAS, not the panel, and the two agree only when
		// view_scale == 1/tile_count. This panel breaks that: 2x1 tiles at
		// scale 0.750x0.750 on 2560x1600 gives a 1920x1200 per-view rect, so
		// the multiply reported 3840x1200 -- aspect 3.200 where the panel is
		// 1.600. The runtime's own DP log agrees: "HW_GEO: view=1920x1200
		// (aspect 1.600) tiles=2x1 atlas=3840x1200". A 2x-too-wide aspect
		// halves the vh_w term below, so the width cap stopped binding and
		// this fit silently degraded to height-only.
		//
		// Fallback when display_info is absent: the per-view rect's OWN
		// aspect, no multiply. That is exact for an isotropically-scaled mode
		// (both current modes: 2D 1.0x1.0, LeiaSR 0.75x0.75) and merely
		// approximate for a hypothetical anamorphic one -- still far closer
		// than the tile reconstruction it replaces.
		//
		// PRIORITY: the app's own WINDOW, then the panel, then the per-view
		// aspect. The window is the only source that tracks ORIENTATION. The
		// panel from display_info is the NATIVE (landscape) 2560x1600 whatever
		// way up the device is held, so on a portrait launch it reports aspect
		// 1.600 where the viewport is really 1600x2560 = 0.625 -- and the fit
		// then stays height-bound and the asset overflows sideways. Measured:
		// a 1.47x1.18 scene wants rig_vh 1.47 under 1.600 (height-bound) but
		// 2.94 under 0.625 (width-bound), i.e. twice as small.
		float vp_w = (float)g_views[0].width;
		float vp_h = (float)g_views[0].height;
		const char *vp_src = "per-view aspect (no window, no display_info)";
		if (g_panel_px_w > 0 && g_panel_px_h > 0) {
			vp_w = (float)g_panel_px_w;
			vp_h = (float)g_panel_px_h;
			vp_src = "panel (display_info, orientation-blind)";
		}
		if (ANativeWindow *win = g_native_window.load(std::memory_order_relaxed)) {
			const int32_t win_w = ANativeWindow_getWidth(win);
			const int32_t win_h = ANativeWindow_getHeight(win);
			if (win_w > 0 && win_h > 0) {
				vp_w = (float)win_w;
				vp_h = (float)win_h;
				vp_src = "window (ANativeWindow)";
			}
		}
		// ...minus the viewer chrome (common/splat_safe_area.h): the fit frames
		// against the rect under the top bar and left of the rail (landscape) /
		// above the dock (portrait), and its vH is scaled back to span the
		// window; render_frame centres the scene in that rect with a
		// display-plane offset on the rig pose. The camera rig never uses it.
		const gsdemo::SafeArea safe = chrome_safe_area(vp_w, vp_h);
		gsdemo::SafeViewport(safe, vp_w, vp_h);
		// The SHARED fit first, exactly as macos/main.mm and windows/main.cpp
		// frame it: the bounds measured at load by gs_scene_fit.h (floater trim
		// + flood-fill, 1.10x margin baked in, hence fill 0.88), projected into
		// the opening pose (a sample's opening yaw, sample_splats.h), flat x/y
		// rule (the desktop legs' default --fit=flood). The percentile box below
		// is only the fallback now: over the untrimmed cloud it frames a
		// capture's room and its far floaters, not the subject -- a scene with
		// ~3% of its splats scattered 15x past the model framed at 10x its size.
		constexpr float kSharedFitFill = 0.88f;
		float fit_w = ext[0];
		float fit_h = ext[1];
		float fill = kFill;
		float vh = 0.0f;
		const char *bounds_src = "percentile (fallback)";
		const GsFitBounds &fb = g_gs.fitBounds();
		if (fb.valid) {
			const GsFitFrameResult fr =
			    GsFitFrameEx(fb, vp_w, vp_h, kSharedFitFill,
			                 g_open_yaw.load(std::memory_order_relaxed), 0.0f);
			if (fr.valid && fr.vHeightFlat > 1e-3f) {
				for (int i = 0; i < 3; i++) {
					g_scene_center[i] = g_scene_center_orig[i] = fb.center[i];
				}
				fit_w = fr.screenW;
				fit_h = fr.screenH;
				fill = kSharedFitFill;
				vh = fr.vHeightFlat;
				bounds_src = fb.source == GsBoundsSource::FloodFillObject ? "flood/object"
				             : fb.source == GsBoundsSource::FloodFillScene ? "flood/scene"
				                                                           : "percentile";
			}
		}
		if (!(vh > 0.0f)) {
			// Fallback fit extents: widened percentile x footprint. The CENTROID
			// above stays the robust [5%,95%] one -- a centre should not chase
			// floaters.
			{
				float c99[3], e99[3];
				if (g_gs.getRobustSceneBounds(0.01f, 0.99f, c99, e99) &&
				    e99[0] > 0.0f && e99[1] > 0.0f) {
					fit_w = e99[0];
					fit_h = e99[1];
				}
			}
			fit_w *= kSplatFootprint;
			fit_h *= kSplatFootprint;

			vh = fit_h / kFill;
			if (fit_w > 0.0f && vp_w > 0.0f && vp_h > 0.0f) {
				const float vh_w = fit_w / (kFill * (vp_w / vp_h));
				if (vh_w > vh) {
					vh = vh_w;
				}
			}
		}
		vh *= gsdemo::SafeVHeightScale(safe);  // safe vH -> window vH
		if (vh > 1e-3f) {
			g_rig_vh.store(vh, std::memory_order_relaxed);
			// Cache for the rotation refit: the extents are CONTENT
			// properties, so a viewport change re-derives the base from
			// these without re-measuring the scene.
			g_fit_ext_w = fit_w;
			g_fit_ext_h = fit_h;
			g_fit_fill = fill;
			g_fit_vp_w = vp_w;
			g_fit_vp_h = vp_h;
			g_fit_safe = safe;
			g_vh_t.store(1.0f, std::memory_order_relaxed); // landed
		}
		// extent = the bounds framed (the shared ones, 1.10x baked, when used);
		// fit = their on-screen width/height at the opening pose.
		const float *shown_ext = (fill == kFill) ? ext : fb.extent;
		LOGI("scene center=(%.2f,%.2f,%.2f) extent=(%.2f,%.2f,%.2f) "
		     "fit=(%.2f,%.2f) fill=%.2f bounds=%s viewport=%.0fx%.0f aspect=%.3f src=%s "
		     "(%ux%u per view) rig_vh=%.2f safe=x%.3f..%.3f y%.3f..%.3f",
		     g_scene_center[0], g_scene_center[1], g_scene_center[2],
		     shown_ext[0], shown_ext[1], shown_ext[2], fit_w, fit_h, fill, bounds_src, vp_w, vp_h,
		     (vp_h > 0.0f ? vp_w / vp_h : 0.0f), vp_src,
		     g_views[0].width, g_views[0].height,
		     g_rig_vh.load(std::memory_order_relaxed),
		     safe.x0, safe.x1, safe.y0, safe.y1);
	}
}

void apply_rig_for_loaded_scene() { apply_rig_for_camera(g_gs.sceneCamera()); }

// How far Focus may step while the display rig shows a photo scene: the depths the photo
// framed by `cam` holds, step 0 at the orbit centre.
void
update_object_focus_range(const GsSceneCamera &cam)
{
	if (g_camera_rig_active || !g_photo_scene) return;
	GsRigResolveInput in;
	in.measurements = &g_gs.sceneMeasurements();
	GsCameraRig photo;
	if (!GsResolveCameraRig(cam, GsRigFlags(), in, photo)) return;
	g_object_focus_range = GsObjectFocusRangeFor(photo, g_scene_center_orig, in.measurements->depthSamples);
	g_object_focus = GsPhotoFocusClampStep(g_object_focus_range, g_object_focus);
	LOGI("Focus range (Object): %.3f .. %.3f m around %.3f m (%s)", g_object_focus_range.nearM,
	     g_object_focus_range.farM, g_object_focus_range.authoredM,
	     g_object_focus_range.measured ? "content depth" : "not measured");
}

// The display rig's framing for a view: the load-time fit, then (when the view
// names its viewpoint) the shared placement (gs_viewpoints.h), the same on every leg.
void
place_display_view(const GsSceneCamera &cam, bool is_default)
{
	for (int i = 0; i < 3; i++) g_scene_center[i] = g_scene_center_orig[i] = g_load_center[i];
	g_rig_vh.store(g_load_vh, std::memory_order_relaxed);
	g_vh_t.store(1.0f, std::memory_order_relaxed);
	g_open_yaw.store(g_load_yaw, std::memory_order_relaxed);
	g_open_pitch.store(0.0f, std::memory_order_relaxed);
	g_view_placed = false;
	GsDisplayViewPose dv;
	if (GsDisplayRigPlacement(cam, is_default, g_display_h_m, g_nominal_z, dv, g_load_center)) {
		for (int i = 0; i < 3; i++) g_scene_center[i] = g_scene_center_orig[i] = dv.center[i];
		g_open_yaw.store(dv.yaw, std::memory_order_relaxed);
		g_open_pitch.store(dv.pitch, std::memory_order_relaxed);
		if (dv.vHeight > 1e-4f) {
			g_rig_vh.store(dv.vHeight, std::memory_order_relaxed);
			g_view_placed = true;
		}
		LOGI("Display rig: placed on the %s: centre (%.3f, %.3f, %.3f) yaw %.1fdeg pitch %.1fdeg "
		     "vHeight %.3f", is_default ? "opening viewpoint" : "viewpoint", dv.center[0],
		     dv.center[1], dv.center[2], dv.yaw * 57.2957795f, dv.pitch * 57.2957795f, dv.vHeight);
	} else if (g_photo_scene && cam.present && cam.hasRest) {
		// A photo is faced the way it was taken: the cone it turns in is about this heading.
		float pos[3], rot[4], yaw = 0.0f, pitch = 0.0f;
		GsCameraRestPoseRub(cam, pos, rot);
		GsYawPitchFromQuat(rot, yaw, pitch);
		g_open_yaw.store(yaw, std::memory_order_relaxed);
		g_open_pitch.store(pitch, std::memory_order_relaxed);
	}
	// Calm it when its visible background lies far behind the display (gs_comfort.h).
	const GsComfortResult calm = GsCalmDisplayRig(
	    g_gs.sceneMeasurements().depthSamples, g_scene_center, g_open_yaw.load(std::memory_order_relaxed),
	    g_open_pitch.load(std::memory_order_relaxed), g_rig_vh.load(std::memory_order_relaxed), g_display_h_m,
	    g_nominal_z, g_display_file_ipd, g_display_file_parallax);
	LOGI("Display rig: visible background %.3f behind the display (%.2f deg at full depth), ipd %.2f parallax %.2f",
	     calm.backgroundM, calm.separationDeg, g_display_file_ipd, g_display_file_parallax);
	g_orbit_yaw.store(g_open_yaw.load(std::memory_order_relaxed), std::memory_order_relaxed);
	g_orbit_pitch.store(g_open_pitch.load(std::memory_order_relaxed), std::memory_order_relaxed);
	g_zoom.store(1.0f, std::memory_order_relaxed);
	g_spin_angle = 0.0f;
	g_pivot_transitioning = false;
	update_pitch_range();
	update_object_focus_range(cam);
}

dxr_rig_display_info
view_rig_info()
{
	dxr_rig_display_info info = {};
	info.physical_height_m = g_display_h_m > 0.0f ? g_display_h_m : 0.2f;
	info.nominal_distance_m = g_nominal_z > 0.0f ? g_nominal_z : 0.5f;
	const float w = (float)g_win_px_w.load(std::memory_order_relaxed);
	const float h = (float)g_win_px_h.load(std::memory_order_relaxed);
	info.aspect = (w > 0.0f && h > 0.0f) ? w / h : 1.6f;
	return info;
}

// Frame view `i` now, with no move (the transition, if any, is already running).
void
apply_view(int i)
{
	const GsSceneCamera &scene = g_gs.sceneCamera();
	g_rig_flags = g_viewpoints.Flags(scene, i, GsRigFlags());
	const GsSceneCamera cam = g_viewpoints.Camera(scene, i);
	apply_rig_for_camera(cam);
	if (!g_camera_rig_active) place_display_view(cam, GsViewpoints::IsDefault(scene, i));
	else {
		g_orbit_yaw.store(0.0f, std::memory_order_relaxed);  // the scene orbit's rest
		g_orbit_pitch.store(0.0f, std::memory_order_relaxed);
	}
	g_scene_rig_available = g_camera_rig_active;
	g_viewpoints.nav.SetCurrent(i);
}

// Step to view `target` with the move the two views call for (gs_viewpoints.h).
void
go_to_view(int target, const char *why)
{
	stop_reset_glide();
	const float yaw = g_orbit_yaw.load(std::memory_order_relaxed);
	const float pitch = g_orbit_pitch.load(std::memory_order_relaxed);
	float cur_q[4];
	if (g_camera_rig_active) for (int k = 0; k < 4; k++) cur_q[k] = g_cam_rig.restRotation[k];
	else GsQuatFromYawPitch(yaw, pitch, cur_q);
	if (g_viewpoints.Begin(target, g_gs.sceneCamera(), GsRigFlags(), g_camera_rig_active, cur_q,
	                       view_rig_info(), yaw, pitch, why))
		apply_view(target);
}

// The toast slot of the chrome (the capture chip's): `text` for `ms`.
void
show_toast(const std::string &text, int64_t ms)
{
	std::lock_guard<std::mutex> lk(g_capture_mutex);
	g_capture_chip = text;
	g_capture_chip_until_ms = now_ms() + ms;
}

// A scene the queue just swapped in (`path`), framed. A new scene starts from the
// default view: no orbit, no zoom, no spin, the file's own rig.
//! `thumb`: where the Library's picture of this scene goes, made once it settles ("" = none:
//! a bundled sample has its own).
void
frame_loaded_scene(const std::string &path, const std::string &title, const std::string &thumb)
{
	LOGI("Loaded %s: %u gaussians", title.c_str(), g_gs.gaussianCount());
	g_scene_title = title;

	// A bundled sample authored side-on opens on its three-quarter view (sample_splats.h).
	g_open_yaw.store(gsbrowser::SampleOpenYawRad(path.c_str()), std::memory_order_relaxed);
	g_orbit_yaw.store(g_open_yaw.load(std::memory_order_relaxed), std::memory_order_relaxed);
	g_orbit_pitch.store(0.0f, std::memory_order_relaxed);
	g_zoom.store(1.0f, std::memory_order_relaxed);
	g_spin_angle = 0.0f;
	g_pivot_transitioning = false;
	g_focus_pending.store(false, std::memory_order_relaxed);

	g_photo_focus = 0;
	g_object_focus = 0;
	g_rig_flags = GsRigFlags();  // the file decides the first framing
	apply_rig_for_loaded_scene();
	g_scene_rig_available = g_camera_rig_active;
	{
		std::lock_guard<std::mutex> lk(g_capture_mutex);
		g_capture_lines = GsCaptureInfoLines(g_gs.sceneCamera());
		g_capture_chip = GsCaptureChip(g_gs.sceneCamera());
		g_capture_chip_until_ms = g_capture_chip.empty() ? 0 : now_ms() + 4000;
	}
	fit_loaded_scene();
	// The load's display fit, kept for stepping back to an unplaced opening view;
	// then the opening view itself (a `camera` with rig "display" and a rest pose
	// is placed on it) and the scene's viewpoints.
	for (int i = 0; i < 3; i++) g_load_center[i] = g_scene_center[i];
	g_load_vh = g_rig_vh.load(std::memory_order_relaxed);
	g_load_yaw = g_open_yaw.load(std::memory_order_relaxed);
	if (!g_camera_rig_active) place_display_view(g_gs.sceneCamera(), true);
	{
		GsRigResolveInput in;
		in.measurements = &g_gs.sceneMeasurements();
		g_viewpoints.OnLoad(g_gs.sceneCamera(), GsRigFlags(), g_last_photo_sig, g_camera_rig_active,
		                    g_cam_rig, g_rig_vh.load(std::memory_order_relaxed), g_display_h_m,
		                    g_nominal_z, in);
	}
	g_quality.newScene();
	g_scene_loaded.store(true, std::memory_order_relaxed);
	g_thumb.arm(thumb);
}

// Load a scene from a filesystem path (a staged sample, or a document the system
// picker handed over), in the background (g_loads), and frame it once it is on screen.
// A failure shows the old scene again and says so in the toast; when the load had freed
// it for room, there is nothing to look at and the Library comes back. `landed` runs on
// android_main after either; `stage` runs on the worker first (an APK asset is copied
// out there). False: nothing to load into yet.
bool
load_scene_path(const std::string &path, const std::string &title, const std::string &thumb,
                std::function<void(bool ok)> landed = std::function<void(bool)>(),
                GsLoadQueue::Stage stage = GsLoadQueue::Stage())
{
	if (!g_gs_ready) {
		return false;
	}
	g_loads.Load(
	    g_gs, path,
	    [title, thumb, landed](const GsLoadOutcome &o) {
		    if (o.ok) {
			    frame_loaded_scene(o.path, title, thumb);
		    } else {
			    LOGE("could not load %s: %s", o.requested.c_str(), o.error.c_str());
			    if (!g_gs.hasScene()) {
				    g_scene_loaded.store(false, std::memory_order_relaxed);
				    g_scene_title.clear();
				    g_scene_rig_available = false;
				    g_camera_rig_active = false;
				    gsbrowser::request_show();  // nothing to look at: back to the Library
			    }
			    show_toast("Could not open " + title, 3000);
		    }
		    if (landed) landed(o.ok);
	    },
	    std::move(stage));
	return true;
}

// A bundled scene by asset name (a Library pick, or the start-up sample): the worker
// copies it out of the APK into app-private storage, then reads it.
bool
load_asset_scene(struct android_app *app, const char *name)
{
	if (!g_gs_ready) {
		return false;
	}
	std::string title = name;  // the Library's caption for a bundled sample
	for (const gsbrowser::SampleSplat &sample : gsbrowser::kSampleSplats) {
		if (std::strcmp(sample.file, name) == 0 && sample.title != nullptr) title = sample.title;
	}
	AAssetManager *mgr = app->activity->assetManager;
	const std::string asset = name;
	const std::string path = std::string(app->activity->internalDataPath) + "/" + name;
	return load_scene_path(path, title, std::string(), std::function<void(bool)>(),
	                       [mgr, asset](std::string &out, const std::atomic<bool> &cancel) {
		                       return stage_asset(mgr, asset, out, cancel);
	                       });
}

// The chrome's Object | Scene switch: a scene the waterfall framed with the
// camera rig can be handed the display rig and back (g_scene_rig_available).
void
switch_rig(bool scene_rig)
{
	if (!g_scene_rig_available || scene_rig == g_camera_rig_active) {
		return;
	}
	g_rig_flags = GsRigFlags();
	g_rig_flags.hasRig = true;
	g_rig_flags.rig = scene_rig ? GsRigKind::Camera : GsRigKind::Display;
	// The current viewpoint's block, re-framed with the other rig.
	g_viewpoints.trans.Cancel();
	const int cv = g_viewpoints.nav.Current();
	const GsSceneCamera &scene = g_gs.sceneCamera();
	const GsSceneCamera cam = g_viewpoints.Camera(scene, cv);
	apply_rig_for_camera(cam);
	if (!g_camera_rig_active) place_display_view(cam, GsViewpoints::IsDefault(scene, cv));
	LOGI("Rig switched to %s from the chrome", g_camera_rig_active ? "camera (Scene)" : "display (Object)");
}

void
handle_session_state(XrSessionState new_state)
{
	g_session_state = new_state;
	switch (new_state) {
	case XR_SESSION_STATE_READY: {
		XrSessionBeginInfo begin = {};
		begin.type = XR_TYPE_SESSION_BEGIN_INFO;
		begin.primaryViewConfigurationType = g_view_config_type;  // runtime#1486
		XrResult res = xrBeginSession(g_session, &begin);
		log_xr_result("xrBeginSession", res);
		if (res == XR_SUCCESS) {
			g_session_running = true;
		}
		break;
	}
	case XR_SESSION_STATE_STOPPING: {
		XrResult res = xrEndSession(g_session);
		log_xr_result("xrEndSession", res);
		g_session_running = false;
		break;
	}
	case XR_SESSION_STATE_EXITING:
	case XR_SESSION_STATE_LOSS_PENDING:
		g_exit_requested = true;
		break;
	default:
		break;
	}
}

void
poll_xr_events()
{
	for (;;) {
		XrEventDataBuffer ev = {};
		ev.type = XR_TYPE_EVENT_DATA_BUFFER;
		XrResult res = xrPollEvent(g_instance, &ev);
		if (res == XR_EVENT_UNAVAILABLE) {
			break;
		}
		if (res != XR_SUCCESS) {
			log_xr_result("xrPollEvent", res);
			break;
		}
		if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
			const auto *e = reinterpret_cast<const XrEventDataSessionStateChanged *>(&ev);
			if (e->session == g_session) {
				LOGI("session state -> %d", (int)e->state);
				handle_session_state(e->state);
			}
		} else if (ev.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR) {
			const auto *e = reinterpret_cast<const XrEventDataRenderingModeChangedDXR *>(&ev);
			LOGI("rendering mode changed: %u -> %u", e->previousModeIndex, e->currentModeIndex);
			g_rmode_current.store(e->currentModeIndex, std::memory_order_relaxed);
		} else if (ev.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR) {
			// display_info v27: a screen's 3D mode was switched live. Re-read the
			// table and adopt the event's active index.
			dxr::RenderingModeTableChange change;
			if (dxr::DecodeRenderingModeTableChanged(reinterpret_cast<const XrEventDataBaseHeader *>(&ev),
			                                         &change)) {
				LOGI("rendering mode table changed (active mode %u): re-reading it", change.activeModeIndex);
				if (g_pfn_enum_modes != nullptr) {
					g_mode_table.refresh(g_pfn_enum_modes, g_session);
					apply_mode_table();
				}
				g_rmode_current.store(change.activeModeIndex, std::memory_order_relaxed);
			}
		} else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
			g_exit_requested = true;
		}
	}
}

// ── The viewer chrome's state and presses (3dgs_common/browser/browser_hud.h) ──
// Both run on android_main, inside render_frame (the renderer is not thread-safe).

void reset_view(void);

// 3D depth (More > 3D depth, - / =) of the rig in force: its steady ipd and parallax,
// what dxr::ModeSwitch holds while idle in 3D and ramps from / to around 2D.
float &
rig_depth()
{
	return g_camera_rig_active && g_cam_rig.valid ? g_photo_depth : g_depth;
}

void
adjust_depth(float delta)
{
	float &d = rig_depth();
	d = std::min(1.0f, std::max(0.1f, d + delta));
	LOGI("3D depth (%s): %d%%", &d == &g_photo_depth ? "photo" : "object", (int)(d * 100.0f + 0.5f));
}

// Focus (More > Focus) of the rig in force: the depth on the glass, a step nearer or further.
void
adjust_focus(int delta)
{
	const bool cam_rig = g_camera_rig_active && g_cam_rig.valid;
	if (!cam_rig && !g_photo_scene) return;
	int &step = cam_rig ? g_photo_focus : g_object_focus;
	const GsPhotoFocusRange &range = cam_rig ? g_photo_focus_range : g_object_focus_range;
	step = GsPhotoFocusClampStep(range, step + delta);
	LOGI("Focus (%s): step %d, %.3f m from the photo's camera", cam_rig ? "photo" : "object", step,
	     GsPhotoFocusDistance(range, step));
}

gsbrowser::ViewerState
build_viewer_state(float hud_w, float hud_h)
{
	gsbrowser::ViewerState v;
	v.title = g_scene_loaded.load(std::memory_order_relaxed) ? g_scene_title : std::string();  // none while a load replaces it
	v.library = gsbrowser::available();
	v.touch = true;
	bool any3d = false, requestable3d = false;
	for (uint32_t i = 0; i < g_rmode_count; i++) {
		if (!g_rmode_3d[i]) continue;
		any3d = true;
		if (g_rmode_requestable[i]) requestable3d = true;
	}
	const uint32_t cur = g_rmode_current.load(std::memory_order_relaxed);
	v.have3D = any3d;
	v.mode_locked = !requestable3d || g_pfn_request_mode == nullptr;
	v.is3D = cur < kMaxModes && g_rmode_vc[cur] > 1;
	v.mode_busy = g_mode_switch.active();
	const bool scene = g_scene_loaded.load(std::memory_order_relaxed);
	const bool cam_rig = g_camera_rig_active && g_cam_rig.valid;
	v.auto_rotate_available = !cam_rig && !g_photo_scene;  // no turntable on a photo scene, on either rig
	v.auto_rotate = g_auto_rotate && v.auto_rotate_available;
	v.rig_available = g_scene_rig_available && scene;
	v.scene_rig = cam_rig;
	v.see_through_available = false;     // the Android window has no see-through mode
	{
		char depth[16];
		std::snprintf(depth, sizeof(depth), "%d%%", (int)(rig_depth() * 100.0f + 0.5f));
		v.depth = depth;
	}
	v.focus_available = cam_rig || (scene && g_photo_scene);
	if (v.focus_available) {
		const int step = cam_rig ? g_photo_focus : g_object_focus;
		char focus[16];
		std::snprintf(focus, sizeof(focus), step == 0 ? "%d" : "%+d", step);
		v.focus = focus;
	}
	v.quality = g_quality.label();
	v.quality_detail = g_quality.detail(g_gs);
	v.info = g_info_panel;
	if (g_info_panel) {
		char line[160];
		if (scene) {
			std::snprintf(line, sizeof(line), "Scene: %s (%u gaussians)", g_scene_title.c_str(),
			              g_gs.gaussianCount());
			v.info_lines.push_back(line);
		} else {
			v.info_lines.push_back("No scene loaded");
		}
		std::snprintf(line, sizeof(line), "Mode: %s (%s)",
		              cur < kMaxModes && g_rmode_names[cur][0] != '\0' ? g_rmode_names[cur] : "?",
		              v.is3D ? "3D" : "2D");
		v.info_lines.push_back(line);
		std::snprintf(line, sizeof(line), "Rig: %s  vH %.2f  zoom %.2fx", cam_rig ? "camera (Scene)" : "display (Object)",
		              g_rig_vh.load(std::memory_order_relaxed), g_zoom.load(std::memory_order_relaxed));
		v.info_lines.push_back(line);
		std::snprintf(line, sizeof(line), "Atlas: %ux%u (%u tiles of %ux%u)", g_atlas_w, g_atlas_h, kViewCount,
		              g_views[0].width, g_views[0].height);
		v.info_lines.push_back(line);
		std::snprintf(line, sizeof(line), "Window: %.0fx%.0f px  %.1f ms/frame", hud_w, hud_h, g_avg_frame_ms);
		v.info_lines.push_back(line);
		// A photo-lifted scene: what its file says about the camera.
		std::lock_guard<std::mutex> lk(g_capture_mutex);
		if (scene)
			for (const std::string &l : g_capture_lines) v.info_lines.push_back(l);
	}
	{
		// The capture camera's chip, fading out over its last 0.25 s.
		std::lock_guard<std::mutex> lk(g_capture_mutex);
		const int64_t left = g_capture_chip_until_ms - now_ms();
		if (!g_capture_chip.empty() && left > 0) {
			v.toast = g_capture_chip;
			v.toast_alpha = left < 250 ? (float)left / 250.0f : 1.0f;
		}
	}
	// A scene is loading: the wait animation in place of the old scene.
	v.loading = g_loads.UpdateWait(g_gs, gsbrowser::available());
	v.views = g_viewpoints.nav.Names();
	v.view_rigs = g_viewpoints.rigLabels;
	v.view_current = g_viewpoints.nav.Current();
	v.view_detail = g_viewpoints.nav.Detail();
	v.view_rig_now = GsRigLabel(cam_rig ? GsRigKind::Camera : GsRigKind::Display);
	// Insets: the system bars and the cutout (fractions from MainActivity) in HUD px.
	v.insets[0] = g_inset_frac[0].load(std::memory_order_relaxed) * hud_w;
	v.insets[1] = g_inset_frac[1].load(std::memory_order_relaxed) * hud_h;
	v.insets[2] = g_inset_frac[2].load(std::memory_order_relaxed) * hud_w;
	v.insets[3] = g_inset_frac[3].load(std::memory_order_relaxed) * hud_h;
	return v;
}

void
handle_viewer_press(const gsbrowser::ViewerPress &p)
{
	mark_user_input();
	switch (p.action) {
	case gsbrowser::ViewerAction::Back:
		if (!gsbrowser::request_show()) g_open_picker_request.store(true, std::memory_order_relaxed);
		break;
	case gsbrowser::ViewerAction::Open:
		// The Library has "Other files..."; Open goes to the system picker directly.
		g_open_picker_request.store(true, std::memory_order_relaxed);
		break;
	case gsbrowser::ViewerAction::Mode2D:
	case gsbrowser::ViewerAction::Mode3D: {
		// Through dxr::ModeSwitch (g_ms_want), as every other mode request here.
		const bool want3d = p.action == gsbrowser::ViewerAction::Mode3D;
		for (uint32_t i = 0; i < g_rmode_count; i++) {
			if (!g_rmode_requestable[i]) continue;
			if (want3d ? g_rmode_3d[i] : (!g_rmode_3d[i] && g_rmode_vc[i] == 1)) {
				g_ms_want = (int32_t)i;
				break;
			}
		}
		break;
	}
	case gsbrowser::ViewerAction::AutoRotate:
		g_auto_rotate = !g_auto_rotate;
		LOGI("auto-rotate %s", g_auto_rotate ? "on" : "off");
		break;
	case gsbrowser::ViewerAction::Reset:
		reset_view();
		gsbrowser::chrome_note_reset();  // the kit's "View reset" chip
		break;
	case gsbrowser::ViewerAction::Rig: switch_rig(p.option == 1); break;
	case gsbrowser::ViewerAction::Viewpoint: go_to_view(p.option, "dock"); break;
	case gsbrowser::ViewerAction::SeeThrough: break;  // not offered here
	case gsbrowser::ViewerAction::DepthDown: adjust_depth(-0.1f); break;
	case gsbrowser::ViewerAction::DepthUp: adjust_depth(+0.1f); break;
	case gsbrowser::ViewerAction::FocusNear: adjust_focus(-1); break;
	case gsbrowser::ViewerAction::FocusFar: adjust_focus(+1); break;
	case gsbrowser::ViewerAction::QualityNext: g_quality.step(g_gs, +1); break;
	case gsbrowser::ViewerAction::QualityPrev: g_quality.step(g_gs, -1); break;
	case gsbrowser::ViewerAction::Hands: break;       // no hand tracking on this leg
	case gsbrowser::ViewerAction::Info: g_info_panel = !g_info_panel; break;
	}
}

bool
render_frame()
{
	// Frame-phase profiler: wall-clock wait / render(2 eyes) / endFrame to see
	// whether the wall is app compute (renderEye) or runtime pacing+weave
	// (xrWaitFrame / xrEndFrame). Logged every 120 frames next to the fps line.
	auto pf_now = []{ return std::chrono::steady_clock::now(); };
	auto pf_ms = [](auto a, auto b){
		return std::chrono::duration<double, std::milli>(b - a).count(); };
	static double pf_wait = 0, pf_render = 0, pf_end = 0, pf_setup = 0;
	auto pf_t0 = pf_now();

	XrFrameWaitInfo wait_info = {};
	wait_info.type = XR_TYPE_FRAME_WAIT_INFO;
	XrFrameState frame_state = {};
	frame_state.type = XR_TYPE_FRAME_STATE;
	XrResult res = xrWaitFrame(g_session, &wait_info, &frame_state);
	auto pf_t1 = pf_now();
	pf_wait = pf_ms(pf_t0, pf_t1);
	if (res != XR_SUCCESS) {
		log_xr_result("xrWaitFrame", res);
		return false;
	}
	XrFrameBeginInfo begin_info = {};
	begin_info.type = XR_TYPE_FRAME_BEGIN_INFO;
	res = xrBeginFrame(g_session, &begin_info);
	/*
	 * XR_FRAME_DISCARDED is a SUCCESS code (+9), not an error. Testing
	 * `!= XR_SUCCESS` bailed here WITHOUT calling xrEndFrame — and the runtime
	 * clears its `frame_started` flag ONLY in xrEndFrame. So one discarded
	 * frame latched the session permanently: every later xrBeginFrame returned
	 * XR_FRAME_DISCARDED, this branch skipped xrEndFrame again, and the loop
	 * spun at ~375 calls/sec pegging a core with nothing reaching the screen.
	 * Observed on an NP02J as a hard "app froze" with no crash and no error.
	 *
	 * XR_FAILED() tests result < 0, so a discard now falls through and we still
	 * reach xrEndFrame, which is what lets the runtime recover. Rendering is
	 * separately gated on frame_state.shouldRender.
	 */
	if (XR_FAILED(res)) {
		log_xr_result("xrBeginFrame", res);
		return false;
	}

	XrCompositionLayerProjectionView projection_views[kViewCount] = {};
	bool rendered = false;
	// The Library page / the viewer chrome (browser_hud.h): one full-window HUD
	// layer, laid out before the projection (its 3D grid is drawn there, in place
	// of the splats) and submitted last, over everything.
	XrCompositionLayerWindowSpaceDXR browser_layer = {};
	bool browser_drawn = false;
	const bool scene_loaded = g_scene_loaded.load(std::memory_order_relaxed);
	if (frame_state.shouldRender) {
		// The live window, for the HUD and the touch mapping; the view rig's
		// canvas rect refines it below once the views are located.
		if (ANativeWindow *win = g_native_window.load(std::memory_order_relaxed)) {
			const int32_t ww = ANativeWindow_getWidth(win);
			const int32_t wh = ANativeWindow_getHeight(win);
			if (ww > 0 && wh > 0) {
				g_win_px_w.store((uint32_t)ww, std::memory_order_relaxed);
				g_win_px_h.store((uint32_t)wh, std::memory_order_relaxed);
			}
		}
		XrViewState view_state = {};
		view_state.type = XR_TYPE_VIEW_STATE;
		XrViewLocateInfo locate_info = {};
		locate_info.type = XR_TYPE_VIEW_LOCATE_INFO;
		locate_info.viewConfigurationType = g_view_config_type;  // runtime#1486
		locate_info.displayTime = frame_state.predictedDisplayTime;
		locate_info.space = g_app_space;

		// XR_DXR_view_rig (#396 W7): chain the DISPLAY rig so the runtime owns
		// the live-window resolve + off-axis Kooima (server-side over IPC on
		// the OOP path, runtime #510/#513) and returns render-ready
		// XrView{pose, fov}. Identity pose = display plane at the world
		// origin; the recentered splat straddles it. The raw channel reports
		// the DP's display-space eyes (verification/logging only — no HUD).
		// Advance the pivot transition (double-tap focus), easing g_scene_center toward
		// the target. build_splat_model recenters + spins about g_scene_center, so orbit
		// AND the auto-spin pivot around it.
		const float refit_dt = frame_dt_s();
		if (g_pivot_transitioning) {
			g_pivot_t += refit_dt / kPivotMoveS;
			float u = g_pivot_t > 1.0f ? 1.0f : g_pivot_t;
			const float s = u * u * (3.0f - 2.0f * u); // smoothstep
			for (int a = 0; a < 3; a++)
				g_scene_center[a] = g_pivot_from[a] + (g_pivot_to[a] - g_pivot_from[a]) * s;
			if (u >= 1.0f) g_pivot_transitioning = false;
		}
		step_reset_glide(refit_dt);

		// Tablet gestures applied to the rig: pinch → zoom (smaller vH = zoomed in),
		// 2-finger drag → pan (rig position in its view plane), 1-finger drag →
		// orbit (rig orientation). The runtime resolves the off-axis Kooima around
		// this pose (server-side over IPC on the OOP path).
		// Advance the rotation refit, then apply the user's pinch on top: the
		// zoom is RELATIVE to whatever the current base is, so a 2x pinch stays
		// 2x across a rotation instead of the subject changing size.
		refit_update(refit_dt);
		// The move between viewpoints: a camera-rig move unwinds the scene orbit it
		// started from.
		{
			float oy = g_orbit_yaw.load(std::memory_order_relaxed);
			float op = g_orbit_pitch.load(std::memory_order_relaxed);
			const bool cam_now = g_camera_rig_active && g_cam_rig.valid;
			g_viewpoints.Tick(refit_dt, cam_now, oy, op);
			if (g_viewpoints.trans.Moving() && cam_now) {
				g_orbit_yaw.store(oy, std::memory_order_relaxed);
				g_orbit_pitch.store(op, std::memory_order_relaxed);
			}
		}
		const float rig_vh = g_rig_vh.load(std::memory_order_relaxed) /
		                     g_zoom.load(std::memory_order_relaxed);
		const bool cam_rig = g_camera_rig_active && g_cam_rig.valid;
		GsObjectFocus object_focus;  // the display rig's Focus on a photo scene; neutral otherwise
		XrPosef rig_pose = {};
		// The opening rig's pose for the Library's picture (gs_thumbnail.h): no chrome
		// shift, and on the camera rig the pair's head centre with no rest anchor.
		XrPosef thumb_pose = {};
		if (cam_rig) {
			// The HEAD CENTRE, half a baseline right of the block's `rest`
			// (which is the LEFT capture camera) — so at rest the two rendered
			// views land on the two capture cameras. This arm is stereo-fixed
			// (kViewCount = 2), so the mono branch of RigPose can never apply.
			// The drag does NOT come in here: on the camera rig it turns the
			// SCENE (folded into the model matrix below), never the camera,
			// whose eyes are the tracker's.
			float rig_pos[3], rig_rot[4];
			g_cam_rig.RigPose(/*monoView=*/false, rig_pos, rig_rot);
			rig_pose.orientation = {rig_rot[0], rig_rot[1], rig_rot[2], rig_rot[3]};
			thumb_pose.orientation = rig_pose.orientation;
			thumb_pose.position = {rig_pos[0], rig_pos[1], rig_pos[2]};
			// Move the declared camera by MINUS the rest eye offset, expressed
			// in the camera's own frame, so the rest eye lands back on the
			// capture camera. See g_cam_rig_rest_eye_xy.
			if (g_cam_rig_rest_sampled) {
				// q * (vx, vy, 0) — the anchor is a shift in the image plane,
				// so vz is identically zero and drops out of the cross products.
				// The runtime moves the camera by parallaxFactor times the eye's
				// offset, so the rest eye's share shrinks with it.
				const float vx = -g_cam_rig_rest_eye_xy[0] * g_ms_parallax;
				const float vy = -g_cam_rig_rest_eye_xy[1] * g_ms_parallax;
				const float qx = rig_rot[0], qy = rig_rot[1];
				const float qz = rig_rot[2], qw = rig_rot[3];
				const float tX = 2.0f * (-qz * vy);
				const float tY = 2.0f * (qz * vx);
				const float tZ = 2.0f * (qx * vy - qy * vx);
				rig_pos[0] += vx + qw * tX + (qy * tZ - qz * tY);
				rig_pos[1] += vy + qw * tY + (qz * tX - qx * tZ);
				rig_pos[2] += qw * tZ + (qx * tY - qy * tX);
			}
			rig_pose.position = {rig_pos[0], rig_pos[1], rig_pos[2]};
		} else {
			orbit_quat_from_yaw_pitch(g_orbit_yaw.load(std::memory_order_relaxed),
			                          g_orbit_pitch.load(std::memory_order_relaxed),
			                          &rig_pose.orientation);
			rig_pose.position = {0.0f, 0.0f, 0.0f};
			thumb_pose = rig_pose;
			// Centre the scene in the rect the viewer chrome leaves (common/
			// splat_safe_area.h): the content moves by (dx, dy) on the display
			// plane, so the rig moves by minus that along its own right / up axes.
			// z is untouched, and the orbit still turns about the scene centre,
			// which stays on the safe centre. Display rig only: the camera rig's
			// rest view IS the photograph, and shifting it off the capture camera
			// would trade a correct picture for a centred one.
			const float win_w = (float)g_win_px_w.load(std::memory_order_relaxed);
			const float win_h = (float)g_win_px_h.load(std::memory_order_relaxed);
			if (win_w > 0.0f && win_h > 0.0f) {
				const gsdemo::SafeArea &sa = g_safe_glide.Update(g_fit_safe, refit_dt);
				float dx = 0.0f, dy = 0.0f;
				gsdemo::SafeOffset(sa, rig_vh, win_w / win_h, dx, dy);
				if (dx != 0.0f || dy != 0.0f) {
					// q * (-dx, -dy, 0)
					const XrQuaternionf &q = rig_pose.orientation;
					const float vx = -dx, vy = -dy, vz = 0.0f;
					const float tX = 2.0f * (q.y * vz - q.z * vy);
					const float tY = 2.0f * (q.z * vx - q.x * vz);
					const float tZ = 2.0f * (q.x * vy - q.y * vx);
					rig_pose.position.x = vx + q.w * tX + (q.y * tZ - q.z * tY);
					rig_pose.position.y = vy + q.w * tY + (q.z * tX - q.x * tZ);
					rig_pose.position.z = vz + q.w * tZ + (q.x * tY - q.y * tX);
				}
			}
			// Focus (gs_photo_focus.h): the display moves along its own normal and grows
			// with the eye's distance, so the eye stays where it is in the scene.
			if (g_photo_scene && g_object_focus != 0) {
				const dxr_rig_display_info info = view_rig_info();
				object_focus = GsObjectFocusFor(
				    g_object_focus_range, g_object_focus, g_rig_vh.load(std::memory_order_relaxed),
				    g_zoom.load(std::memory_order_relaxed), info.physical_height_m, info.nominal_distance_m);
				// q * (0, 0, -backM)
				const XrQuaternionf &q = rig_pose.orientation;
				rig_pose.position.x -= object_focus.backM * 2.0f * (q.x * q.z + q.w * q.y);
				rig_pose.position.y -= object_focus.backM * 2.0f * (q.y * q.z - q.w * q.x);
				rig_pose.position.z -= object_focus.backM * (1.0f - 2.0f * (q.x * q.x + q.y * q.y));
			}
		}
		XrDisplayRigDXR display_rig = {XR_TYPE_DISPLAY_RIG_DXR};
		XrCameraRigDXR camera_rig = {XR_TYPE_CAMERA_RIG_DXR};
		XrViewDisplayRawDXR view_raw = {XR_TYPE_VIEW_DISPLAY_RAW_DXR};
		float cam_parallax = 1.0f, cam_invd = 0.0f;  // the camera rig's own, before a move's filter
		if (g_has_view_rig && cam_rig) {
			// DECLARE, never compute. The photo's intrinsics become an
			// XR_DXR_view_rig CAMERA descriptor and the runtime returns
			// render-ready XrView{pose, fov}; the app does no Kooima.
			//
			// ipdFactor / parallaxFactor on this rig are ABSOLUTE scales, not
			// the display rig's [0,1] factors, and they stay absolute: the eye
			// separation is the capture baseline in world metres, never
			// normalised against the convergence distance. IpdScale() divides
			// by the MEASURED eye spread because the runtime scales the tracked
			// eyes; metersToVirtual is 1 because a lifted scene is metric.
			// On top of both, by the SAME factor, comes dxr::ModeSwitch's share of
			// this frame: the user's 3D depth (g_photo_depth) while idle in 3D, eased
			// to 0 on the way into 2D and back up after it, as on the display rig.
			// Eye spread and head movement shrink together, so the scene keeps its
			// proportions; the lens, the pose and the convergence do not change.
			// The convergence is the scene's own, moved by the user's Focus steps
			// (gs_photo_focus.h); a viewpoint move glides from and to it below.
			//
			// Canvas aspect the runtime derives the horizontal FOV from. Same
			// priority the auto-fit uses and for the same reason: the live window
			// is the only source that tracks ORIENTATION (display_info reports the
			// NATIVE landscape panel whichever way up the tablet is held). Per-view
			// rect last — exact for an isotropically-scaled mode, which both
			// current modes are.
			float canvas_aspect = 1.0f;
			const uint32_t cwin_w = g_win_px_w.load(std::memory_order_relaxed);
			const uint32_t cwin_h = g_win_px_h.load(std::memory_order_relaxed);
			if (cwin_w > 0 && cwin_h > 0) {
				canvas_aspect = (float)cwin_w / (float)cwin_h;
			} else if (g_panel_px_w > 0 && g_panel_px_h > 0) {
				canvas_aspect = (float)g_panel_px_w / (float)g_panel_px_h;
			} else if (g_views[0].height > 0) {
				canvas_aspect = (float)g_views[0].width / (float)g_views[0].height;
			}
			camera_rig.pose = rig_pose;
			camera_rig.ipdFactor = g_cam_rig.IpdScale(g_cam_rig_measured_ipd_m) * g_ms_ipd;
			camera_rig.parallaxFactor = 1.0f * g_ms_parallax;
			camera_rig.convergenceDiopters =
			    g_photo_focus == 0 ? g_cam_rig.ConvergenceDiopters()
			                       : 1.0f / GsPhotoFocusDistance(g_photo_focus_range, g_photo_focus);
			camera_rig.verticalFov = g_cam_rig.VerticalFovRad(canvas_aspect);
			camera_rig.metersToVirtual = 1.0f;
			cam_parallax = camera_rig.parallaxFactor;
			cam_invd = camera_rig.convergenceDiopters;
			locate_info.next = &camera_rig;
			view_state.next = &view_raw;
		} else if (g_has_view_rig) {
			display_rig.pose = rig_pose;
			display_rig.virtualDisplayHeight = rig_vh * object_focus.heightScale;
			display_rig.ipdFactor = g_ms_ipd * g_display_file_ipd; // dxr::ModeSwitch this frame
			                                                       // (g_depth when idle in 3D),
			                                                       // times the view's file factor
			display_rig.parallaxFactor = g_ms_parallax * g_display_file_parallax; // g_depth when idle in 3D
			display_rig.perspectiveFactor = 1.0f;
			locate_info.next = &display_rig;
			view_state.next = &view_raw;
		}
		// A move between viewpoints (gs_viewpoints.h): the descriptor glides from
		// the one submitted last, through the shared interpolator.
		//
		// The interpolation runs in SCENE coordinates, where the camera rig lives
		// (its splat model is the raw scene). This leg's display rig lives in a
		// recentred, spun frame instead (build_splat_model: RotY(spin) * T(-centre)),
		// so its pose goes out to the scene before the filter and comes back after,
		// with whatever centre and spin are current: a step that moves the pivot or
		// stops the turntable then glides instead of jumping, and a display <-> camera
		// move compares like with like.
		float clip_vh = rig_vh * object_focus.heightScale;
		if (g_has_view_rig) {
			const float c0 = g_scene_center[0], c1 = g_scene_center[1], c2 = g_scene_center[2];
			const float ha = 0.5f * g_spin_angle;
			// Rotation of the model about +Y by the spin: q_spin. Scene = c + q_spin^-1 * local.
			const XrQuaternionf q_spin = {0.0f, std::sin(-ha), 0.0f, std::cos(-ha)};
			auto qmul = [](const XrQuaternionf &a, const XrQuaternionf &b) {
				return XrQuaternionf{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
				                     a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
				                     a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
				                     a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
			};
			auto rot = [](const XrQuaternionf &q, float x, float y, float z, float o[3]) {
				const float tx = 2.0f * (q.y * z - q.z * y), ty = 2.0f * (q.z * x - q.x * z),
				            tz = 2.0f * (q.x * y - q.y * x);
				o[0] = x + q.w * tx + (q.y * tz - q.z * ty);
				o[1] = y + q.w * ty + (q.z * tx - q.x * tz);
				o[2] = z + q.w * tz + (q.x * ty - q.y * tx);
			};
			const XrQuaternionf q_inv = {-q_spin.x, -q_spin.y, -q_spin.z, q_spin.w};
			XrDisplayRigDXR display_scene = display_rig;
			if (!cam_rig) {
				// local -> scene: rotate by the inverse spin (the model's RotY(spin)
				// undone), then add the centre.
				float p[3];
				rot(q_spin, rig_pose.position.x, rig_pose.position.y, rig_pose.position.z, p);
				display_scene.pose.position = {p[0] + c0, p[1] + c1, p[2] + c2};
				display_scene.pose.orientation = qmul(q_spin, rig_pose.orientation);
			}
			const dxr_rig live = cam_rig ? GsDxrRigFromCamera(camera_rig) : GsDxrRigFromDisplay(display_scene);
			dxr_rig out;
			if (g_viewpoints.Filter(live, &out)) {
				if (out.type == DXR_RIG_CAMERA) {
					GsDxrRigToCamera(out, camera_rig);
				} else {
					GsDxrRigToDisplay(out, display_rig);
					// scene -> local, with the current centre and spin.
					float p[3];
					rot(q_inv, display_rig.pose.position.x - c0, display_rig.pose.position.y - c1,
					    display_rig.pose.position.z - c2, p);
					display_rig.pose.position = {p[0], p[1], p[2]};
					display_rig.pose.orientation = qmul(q_inv, display_rig.pose.orientation);
					// ...and the clip planes below follow what is submitted.
					rig_pose = display_rig.pose;
					clip_vh = display_rig.virtualDisplayHeight;
				}
			}
		}

		XrView views[kViewCount] = {};
		for (uint32_t i = 0; i < kViewCount; ++i) {
			views[i].type = XR_TYPE_VIEW;
		}
		uint32_t located = 0;
		res = xrLocateViews(g_session, &locate_info, &view_state, kViewCount, &located, views);
		if (res == XR_SUCCESS && located == kViewCount) {
			DXR_HW_DBG_ONCE("first xrLocateViews success");
			// One-shot W7 verification log: raw display-space eyes + tracking.
			static bool logged_rig = false;
			if (!logged_rig && g_has_view_rig) {
				LOGI("W7: rig chained vh=%.2f raw_eyes=%u tracking=%d "
				     "eye0=(%.3f,%.3f,%.3f) view0=(%.2f,%.2f,%.2f) "
				     "fov0=(%.3f,%.3f,%.3f,%.3f)",
				     rig_vh, view_raw.eyeCountOutput, (int)view_raw.isTracking,
				     view_raw.rawEyes[0].x, view_raw.rawEyes[0].y,
				     view_raw.rawEyes[0].z, views[0].pose.position.x,
				     views[0].pose.position.y, views[0].pose.position.z,
				     views[0].fov.angleLeft, views[0].fov.angleRight,
				     views[0].fov.angleUp, views[0].fov.angleDown);
				logged_rig = true;
			}
			// The live window in pixels (tracks rotation): the HUD's size.
			if (g_has_view_rig && view_raw.canvasRectPx.extent.width > 0 &&
			    view_raw.canvasRectPx.extent.height > 0) {
				g_win_px_w.store((uint32_t)view_raw.canvasRectPx.extent.width, std::memory_order_relaxed);
				g_win_px_h.store((uint32_t)view_raw.canvasRectPx.extent.height, std::memory_order_relaxed);
			}

			float cam_shift_u = 0.0f, cam_shift_v = 0.0f;
			if (cam_rig) {
				// The raw channel is the only place the UNSCALED eye spread
				// appears, and the camera rig's absolute ipdFactor multiplies
				// exactly that. Measured once per locate, used on the next —
				// one frame of lag on a number that barely moves, versus a
				// nominal that is simply wrong for whatever face was tracked.
				if (view_raw.eyeCountOutput >= 2) {
					const float dx = view_raw.rawEyes[1].x - view_raw.rawEyes[0].x;
					const float dy = view_raw.rawEyes[1].y - view_raw.rawEyes[0].y;
					const float dz = view_raw.rawEyes[1].z - view_raw.rawEyes[0].z;
					const float sep = std::sqrt(dx * dx + dy * dy + dz * dz);
					if (sep > 1.0e-4f) g_cam_rig_measured_ipd_m = sep;
				}

				// Sample the rest anchor once, on an UNTRACKED frame only:
				// sampling a tracked frame would bake a real head position in
				// as if it were the photograph's viewpoint.
				// Not during a viewpoint move either: the locate then answers the
				// interpolated descriptor, not this rig.
				if (!g_cam_rig_rest_sampled && g_has_view_rig &&
				    view_raw.isTracking != XR_TRUE && !g_viewpoints.trans.Active()) {
					float sx = 0.0f, sy = 0.0f;
					uint32_t n = 0;
					for (uint32_t e = 0; e < view_raw.eyeCountOutput &&
					                     e < XR_VIEW_RIG_MAX_RAW_EYES_DXR; ++e) {
						sx += view_raw.rawEyes[e].x;
						sy += view_raw.rawEyes[e].y;
						++n;
					}
					if (n > 0) {
						g_cam_rig_rest_eye_xy[0] = sx / (float)n;
						g_cam_rig_rest_eye_xy[1] = sy / (float)n;
					}
					const XrFovf &f0 = views[0].fov;
					g_cam_rig_rest_tan[0] =
					    0.5f * (std::tan(f0.angleRight) + std::tan(f0.angleLeft));
					g_cam_rig_rest_tan[1] =
					    0.5f * (std::tan(f0.angleUp) + std::tan(f0.angleDown));
					g_cam_rig_rest_parallax = cam_parallax;
					g_cam_rig_rest_invd = cam_invd;
					g_cam_rig_rest_sampled = true;
					LOGI("Camera rig rest anchor: eye=(%.4f,%.4f) m frustum-tan=(%.5f,%.5f)",
					     g_cam_rig_rest_eye_xy[0], g_cam_rig_rest_eye_xy[1],
					     g_cam_rig_rest_tan[0], g_cam_rig_rest_tan[1]);
				}

				// The ONE intrinsic XrCameraRigDXR cannot carry: an off-centre
				// principal point (it has verticalFov and nothing else about the
				// image plane). Applied on top of the render-ready fov rather
				// than re-derived — it is the ASSET's own calibration — and it
				// is exactly zero for the centred principal point assets have
				// today. The rest frustum centre is cancelled in the same term.
				g_cam_rig.PrincipalShiftTan(cam_shift_u, cam_shift_v);
				// The shear was sampled under one parallax factor and convergence;
				// follow the ones in force, else a depth step would shift the picture.
				float rest_tan[2] = {g_cam_rig_rest_tan[0], g_cam_rig_rest_tan[1]};
				if (g_cam_rig_rest_sampled) {
					for (int a = 0; a < 2; a++)
						rest_tan[a] = GsRestTanAt(g_cam_rig_rest_tan[a], g_cam_rig_rest_eye_xy[a],
						                          g_cam_rig_rest_parallax, g_cam_rig_rest_invd,
						                          cam_parallax, cam_invd);
				}
				cam_shift_u -= rest_tan[0];
				cam_shift_v -= rest_tan[1];
			}

			// Auto-spin idle gate: only advance the turntable after 10 s of no touch
			// (including from startup), so the scene is still until the user has been
			// idle. Seed the timer on the first frame so startup counts as "fresh".
			// Never on the camera rig: a photo-lifted cloud has no support more
			// than ~15 deg off the capture axis, so a turntable shows floaters. Nor on
			// a photo scene the display rig shows (the Object choice), for the same reason.
			{
				int64_t now = now_ms();
				int64_t last = g_last_input_ms.load(std::memory_order_relaxed);
				// Held while the scene is hidden for a load (gs_load_wait.h).
				if (last == 0 || g_gs.sceneHidden()) { last = now; g_last_input_ms.store(now, std::memory_order_relaxed); }
				if (!cam_rig && !g_photo_scene && g_auto_rotate && now - last > 10000) g_spin_angle += g_spin_speed;
			}

			// Double-tap focus: raycast the tapped point against the splat; the hit
			// (in 3D) becomes the new pivot (g_scene_center), so orbit AND the auto-
			// spin rotate about the tapped feature at its true depth — the Android
			// analogue of the desktop double-click focus. Shared CPU picker.
			// Consumed unconditionally (the flag must not latch), acted on only
			// under the display rig: the camera rig's model matrix ignores
			// g_scene_center — a photo lift is framed by the capture camera,
			// not by a pivot the user picked.
			if (g_focus_pending.exchange(false, std::memory_order_acquire) && !cam_rig && scene_loaded) {
				// Center eye = average of the located views' poses + off-axis fovs.
				XrVector3f cpos = {0, 0, 0};
				XrFovf cfov = {0, 0, 0, 0};
				for (uint32_t e = 0; e < kViewCount; ++e) {
					cpos.x += views[e].pose.position.x;
					cpos.y += views[e].pose.position.y;
					cpos.z += views[e].pose.position.z;
					cfov.angleLeft += views[e].fov.angleLeft;
					cfov.angleRight += views[e].fov.angleRight;
					cfov.angleUp += views[e].fov.angleUp;
					cfov.angleDown += views[e].fov.angleDown;
				}
				const float inv = 1.0f / (float)kViewCount;
				cpos.x *= inv; cpos.y *= inv; cpos.z *= inv;
				cfov.angleLeft *= inv; cfov.angleRight *= inv;
				cfov.angleUp *= inv; cfov.angleDown *= inv;
				const XrQuaternionf q = views[0].pose.orientation; // eyes share orientation

				const float ndcX = g_focus_ndc_x.load(std::memory_order_relaxed);
				const float ndcY = g_focus_ndc_y.load(std::memory_order_relaxed);
				// View-space ray dir through the tap (off-axis fov); camera looks −Z.
				const float tl = tanf(cfov.angleLeft), tr = tanf(cfov.angleRight);
				const float tdn = tanf(cfov.angleDown), tup = tanf(cfov.angleUp);
				float vx = tl + (tr - tl) * (ndcX + 1.0f) * 0.5f;
				float vy = tdn + (tup - tdn) * (ndcY + 1.0f) * 0.5f;
				float vz = -1.0f;
				const float vl = sqrtf(vx * vx + vy * vy + vz * vz);
				vx /= vl; vy /= vl; vz /= vl;
				// Rotate the view-space dir into world: d' = v + 2qw(q×v) + 2q×(q×v).
				const float qx = q.x, qy = q.y, qz = q.z, qw = q.w;
				const float tX = 2.0f * (qy * vz - qz * vy);
				const float tY = 2.0f * (qz * vx - qx * vz);
				const float tZ = 2.0f * (qx * vy - qy * vx);
				const float wx = vx + qw * tX + (qy * tZ - qz * tY);
				const float wy = vy + qw * tY + (qz * tX - qx * tZ);
				const float wz = vz + qw * tZ + (qx * tY - qy * tX);

				// Splats render as splat_model * raw (recenter + auto-spin about Y); the
				// picker tests RAW positions, so inverse-transform the ray (undo the spin,
				// add back the recenter pivot) into raw space before picking.
				const float pang = g_spin_angle;
				const float pc = cosf(pang), ps = sinf(pang);
				float rayOrigin[3] = {pc * cpos.x - ps * cpos.z + g_scene_center[0],
				                      cpos.y + g_scene_center[1],
				                      ps * cpos.x + pc * cpos.z + g_scene_center[2]};
				float rayDir[3] = {pc * wx - ps * wz, wy, ps * wx + pc * wz};
				{ float l = sqrtf(rayDir[0]*rayDir[0] + rayDir[1]*rayDir[1] + rayDir[2]*rayDir[2]); if (l > 1e-6f) { rayDir[0] /= l; rayDir[1] /= l; rayDir[2] /= l; } }
				float hit[3];
				if (g_gs.pickGaussian(rayOrigin, rayDir, hit, 100.0f)) {
					stop_reset_glide();  // it moves the pivot too
					g_pivot_from[0] = g_scene_center[0];
					g_pivot_from[1] = g_scene_center[1];
					g_pivot_from[2] = g_scene_center[2]; g_pivot_to[0] = hit[0];
					g_pivot_to[1] = hit[1]; g_pivot_to[2] = hit[2];
					g_pivot_t = 0.0f;
					g_pivot_transitioning = true;
					LOGI("focus: hit (%.3f,%.3f,%.3f) → recenter", hit[0], hit[1], hit[2]);
				} else {
					LOGI("focus: ray missed the splat (ndc %.2f,%.2f)", ndcX, ndcY);
				}
			}

			// Splat model (recenter + spin) — same for both eyes.
			//
			// On the CAMERA rig this same slot carries the SCENE ORBIT instead:
			// a rotation about the pivot, pre-multiplied into the view (`view *
			// scene`) rather than moving the camera, because the eyes are the
			// tracker's and displacing them would fight it. The 1-finger drag
			// feeds it with the sign FLIPPED — the display rig's drag orbits
			// the camera, the camera rig's turntable convention moves the scene
			// with the finger — and ClampOrbit holds it inside the comfort cone
			// (beyond ~15 deg a photo lift has grain, not parallax). Recenter
			// and turntable are both absent here by construction: the splat's
			// origin IS the capture camera, so there is nothing to recenter on.
			Mat4 splat_model{};
			if (cam_rig) {
				float orbit_yaw = -g_orbit_yaw.load(std::memory_order_relaxed);
				float orbit_pitch = -g_orbit_pitch.load(std::memory_order_relaxed);
				g_cam_rig.ClampOrbit(orbit_yaw, orbit_pitch);
				g_cam_rig.SceneOrbitMatrix(orbit_yaw, orbit_pitch, splat_model.m);
			} else {
				splat_model = build_splat_model(g_spin_angle);
			}
			// The Library's picture of a just-opened user scene: the rig of its first
			// frame, the opening one, with this frame's splat model (gs_thumbnail.h).
			if (g_has_view_rig && g_thumb.wantsRig()) {
				GsThumbnailRig tr;
				if (cam_rig) {
					// The photo as authored, whatever the 3D depth, Focus or a 2D ramp make of it now.
					XrCameraRigDXR c = camera_rig;
					c.pose = thumb_pose;
					c.ipdFactor = g_cam_rig.IpdScale(g_cam_rig_measured_ipd_m);
					c.parallaxFactor = 1.0f;
					c.convergenceDiopters = g_cam_rig.ConvergenceDiopters();
					tr.rig = GsDxrRigFromCamera(c);
				} else {
					XrDisplayRigDXR d = display_rig;
					d.pose = thumb_pose;
					d.virtualDisplayHeight = rig_vh;
					tr.rig = GsDxrRigFromDisplay(d);
				}
				tr.canvasWidthM = view_raw.canvasSizeMeters.width;
				tr.canvasHeightM = view_raw.canvasSizeMeters.height;
				tr.nominalZ = g_nominal_z > 0.0f ? g_nominal_z : 0.5f;
				tr.cameraNearM = kGsCameraRigNearM;
				tr.cameraFarM = kGsCameraRigFarM;
				std::memcpy(g_thumb_model, splat_model.m, sizeof(g_thumb_model));
				g_thumb.offerRig(tr);
			}
			auto pf_r0 = pf_now();
			pf_setup = pf_ms(pf_t1, pf_r0);  // xrBeginFrame + xrLocateViews (IPC for view_rig)
			// INV-4.10 / runtime#1917: acquire every view's image first, then
			// record ALL views into ONE command buffer of the renderer's frame
			// ring (one vkQueueSubmit per frame, never waited), submit, and only
			// then release. The old shape — acquire/render/submit/release per
			// view, each submit waiting a ring slot from a view or two ago —
			// serialised frames and let the Adreno governor park the GPU.
			// The HUD at the live window size, with the chrome's state; its
			// presses are serviced at once (this thread owns the renderer).
			{
				const uint32_t hw = g_win_px_w.load(std::memory_order_relaxed);
				const uint32_t hh = g_win_px_h.load(std::memory_order_relaxed);
				const gsbrowser::ViewerState viewer = build_viewer_state((float)hw, (float)hh);
				std::vector<gsbrowser::ViewerPress> presses;
				browser_drawn = gsbrowser::render(&browser_layer, hw, hh, 0.0f, &viewer, &presses);
				for (const gsbrowser::ViewerPress &press : presses) handle_viewer_press(press);
			}
			// INV-4.10 / runtime#1917: acquire the atlas image, record ALL views
			// into ONE command buffer of the renderer's frame ring (one
			// vkQueueSubmit per frame, never waited), submit, and only then
			// release.
			bool drew = false;
			if (scene_loaded || browser_drawn) {
				uint32_t img_idx = 0;
				XrSwapchainImageAcquireInfo acq = {};
				acq.type = XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO;
				res = xrAcquireSwapchainImage(g_atlas_swapchain, &acq, &img_idx);
				bool acquired = false;
				if (res == XR_SUCCESS) {
					acquired = true;
					XrSwapchainImageWaitInfo wait_img = {};
					wait_img.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO;
					wait_img.timeout = XR_INFINITE_DURATION;
					res = xrWaitSwapchainImage(g_atlas_swapchain, &wait_img);
					if (res != XR_SUCCESS) log_xr_result("xrWaitSwapchainImage", res);
				} else {
					log_xr_result("xrAcquireSwapchainImage", res);
				}
				if (res == XR_SUCCESS) {
					const VkImage atlas = g_atlas_images[img_idx].image;
					// The Library's 3D grid, when it is on, fills the atlas
					// instead of the splats (browser_hud.h).
					const bool grid_3d =
					    browser_drawn && gsbrowser::render_grid_3d(atlas, g_swapchain_format, g_atlas_w, g_atlas_h,
					                                               g_views[0].width, g_views[0].height, kViewCount,
					                                               kViewCount);
					const bool splats = !grid_3d && scene_loaded;
					// The backdrop wall behind an object scene (gs_backdrop.h): the display rig only; a
					// photo-lifted scene the camera rig frames fills the frame itself. Off in see-through
					// mode (renderEye's transparentBg).
					{
						const float bw = g_viewpoints.BackdropWeight(!g_camera_rig_active);
						g_gs.setBackdrop(bw > 0.0f);
						g_gs.setBackdropStrength(bw);
					}
					// A scene that has just landed assembles from its dots (gs_reveal.h): the
					// orbit pivot on the display rig, the convergence point on the camera
					// rig. The Library covers the scene: the reveal waits for it to go.
					if (splats) {
						// The matrices the loop below makes (the clip planes play no part here).
						Mat4 rv_view[kViewCount], rv_proj[kViewCount];
						GsRevealView rv[kViewCount] = {};
						const uint32_t rv_count = g_loads.Revealing() ? kViewCount : 0;
						for (uint32_t i = 0; i < rv_count; ++i) {
							XrFovf fov = views[i].fov;
							if (cam_rig) {
								fov.angleLeft = std::atan(std::tan(fov.angleLeft) + cam_shift_u);
								fov.angleRight = std::atan(std::tan(fov.angleRight) + cam_shift_u);
								fov.angleUp = std::atan(std::tan(fov.angleUp) + cam_shift_v);
								fov.angleDown = std::atan(std::tan(fov.angleDown) + cam_shift_v);
							}
							rv_view[i] = mat4_mul(view_matrix_from_pose(views[i].pose), splat_model);
							rv_proj[i] = mat4_from_xr_fov(fov, 0.01f, 100.0f);
							rv[i] = {rv_view[i].m, rv_proj[i].m};
						}
						const GsRevealFocus focus =
						    cam_rig ? GsRevealFocus::Ahead(cam_invd > 0.0f ? 1.0f / cam_invd : g_cam_rig.pivotM)
						            : GsRevealFocus::At(g_scene_center[0], g_scene_center[1], g_scene_center[2]);
						g_loads.UpdateReveal(g_gs, rv, (int)rv_count, focus, !gsbrowser::showing(),
						                     gsbrowser::reduced_motion());
					}
					if (splats) g_gs.beginFrame();
					for (uint32_t i = 0; i < kViewCount; ++i) {
						const uint32_t tile_x = i * g_views[0].width;
						// W7 clip policy: near = ez - vH, far = ez + 1000·vH (opaque),
						// where ez = rig-local eye Z. The splat shader culls
						// geometrically on p_view.z (it ignores ndc.z), so these flow
						// into renderEye's explicit view-space culls.
						float near_z, far_z;
						XrFovf fov = views[i].fov;
						if (cam_rig) {
							// Tangent-space window shift for the asset's own principal
							// point, minus the cancelled rest frustum centre.
							if (cam_shift_u != 0.0f) {
								fov.angleLeft = std::atan(std::tan(fov.angleLeft) + cam_shift_u);
								fov.angleRight = std::atan(std::tan(fov.angleRight) + cam_shift_u);
							}
							if (cam_shift_v != 0.0f) {
								fov.angleUp = std::atan(std::tan(fov.angleUp) + cam_shift_v);
								fov.angleDown = std::atan(std::tan(fov.angleDown) + cam_shift_v);
							}
							// Scene-absolute planes, not vH-relative: on this rig there
							// is no virtual display to anchor them to. FAR is
							// deliberately far past any content (a deconverged lift puts
							// the sky at the depth worker's cap) and a splat rasteriser
							// sorts rather than depth-tests, so the huge near:far ratio
							// costs no precision. This arm never renders transparent, so
							// there is no ZDP-clipped variant to choose.
							near_z = g_viewpoints.CameraNear(kGsCameraRigNearM);
							far_z = kGsCameraRigFarM;
						} else {
							const float ez = rig_local_eye_z(rig_pose, views[i].pose.position);
							const float near_off = clip_vh * object_focus.nearShare;
							near_z = (ez - near_off > 1.0e-4f) ? (ez - near_off) : 1.0e-4f;
							far_z = ez + 1000.0f * clip_vh;
						}
						if (far_z < near_z + 1.0e-4f) {
							far_z = near_z + 1.0e-4f;
						}
						if (splats) {
							Mat4 viewM = view_matrix_from_pose(views[i].pose);
							Mat4 evM = mat4_mul(viewM, splat_model);  // apply splat model
							Mat4 projM = mat4_from_xr_fov(fov, near_z, far_z);
							g_gs.renderEye(
							    atlas, g_swapchain_format,
							    g_atlas_w, g_atlas_h,
							    tile_x, 0, g_views[i].width, g_views[i].height,
							    evM.m, projM.m,
							    /*transparentBg=*/false, near_z, far_z,
							    /*clipFadeFrac=*/0.15f);
						}

						projection_views[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
						projection_views[i].pose = views[i].pose;
						// `fov` is the located one everywhere except the camera rig,
						// where it also carries the principal-point shift — submit what
						// was actually projected with.
						projection_views[i].fov = fov;
						projection_views[i].subImage.swapchain = g_atlas_swapchain;
						projection_views[i].subImage.imageRect.offset = {(int32_t)tile_x, 0};
						projection_views[i].subImage.imageRect.extent = {
						    (int32_t)g_views[i].width, (int32_t)g_views[i].height};
						projection_views[i].subImage.imageArrayIndex = 0;
					}
					// ONE submit for every view — BEFORE the release: the runtime
					// composes on the same VkQueue, so this work must be queued
					// ahead of it.
					if (splats) g_gs.endFrame();
					drew = grid_3d || splats;
				}
				if (acquired) {
					XrSwapchainImageReleaseInfo rel = {};
					rel.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO;
					const XrResult rr = xrReleaseSwapchainImage(g_atlas_swapchain, &rel);
					if (rr != XR_SUCCESS) {
						log_xr_result("xrReleaseSwapchainImage", rr);
						if (res == XR_SUCCESS) res = rr;
					}
				}
			}
			rendered = drew && (res == XR_SUCCESS);
			pf_render = pf_ms(pf_r0, pf_now());
		} else {
			log_xr_result("xrLocateViews", res);
		}
	}

	XrCompositionLayerProjection projection_layer = {};
	projection_layer.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
	projection_layer.space = g_app_space;
	projection_layer.viewCount = kViewCount;
	projection_layer.views = projection_views;
	// The HUD (Library page / viewer chrome) goes last, over the projection.
	const XrCompositionLayerBaseHeader *layers[2] = {};
	uint32_t layer_count = 0;
	if (rendered) layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&projection_layer);
	if (browser_drawn) layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&browser_layer);

	XrFrameEndInfo end_info = {};
	end_info.type = XR_TYPE_FRAME_END_INFO;
	end_info.displayTime = frame_state.predictedDisplayTime;
	end_info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	end_info.layerCount = layer_count;
	end_info.layers = layer_count > 0 ? layers : nullptr;
	auto pf_e0 = pf_now();
	res = xrEndFrame(g_session, &end_info);
	if (res == XR_ERROR_LAYER_INVALID && browser_drawn) {
		// The runtime's window-space gate does not accept this session (an old
		// runtime). Turn the HUD (Library + chrome) off for this run and resubmit
		// the frame without it, so frame discipline holds.
		gsbrowser::disable();
		LOGW("window-space layer rejected by the runtime: the Library and the chrome are off this session");
		end_info.layerCount = rendered ? 1 : 0;
		end_info.layers = rendered ? layers : nullptr;
		res = xrEndFrame(g_session, &end_info);
	}
	pf_end = pf_ms(pf_e0, pf_now());
	if (res != XR_SUCCESS) {
		log_xr_result("xrEndFrame", res);
		return false;
	}
	// Auto render quality: measure this frame, unless a load, the Library over the scene,
	// or the scene's dots on their way home decide the frame rate.
	if (g_loads.Busy() || g_loads.Revealing() || gsbrowser::showing()) {
		g_quality.hold();
	} else if (rendered) {
		std::string line;
		if (g_quality.frame(g_gs, (double)frame_state.predictedDisplayPeriod / 1.0e6, line)) LOGI("%s", line.c_str());
	}
	// The Library's picture of a just-opened user scene, once it has settled: two views
	// offscreen, opaque, with the backdrop on the display rig.
	if (g_scene_loaded.load(std::memory_order_relaxed)) {
		g_thumb.tick([](const GsThumbnailTarget &t) {
			const GsShowSceneScope<GsAdrenoRenderer> show(g_gs);  // another scene may be loading
			Mat4 model{};
			std::memcpy(model.m, g_thumb_model, sizeof(model.m));
			g_gs.setBackdrop(t.displayRig && g_viewpoints.wall);
			g_gs.setBackdropStrength(t.displayRig && g_viewpoints.wall ? 1.0f : 0.0f);
			const RenderQualitySetting::FullQuality full(g_gs);  // the setting is the screen's, not the picture's
			g_gs.beginFrame();
			for (uint32_t v = 0; v < 2; v++) {
				Mat4 view{};
				std::memcpy(view.m, t.views[v].view, sizeof(view.m));
				const Mat4 ev = mat4_mul(view, model);
				g_gs.renderEye(t.image, t.format, t.width, t.height, v * t.viewSize, 0, t.viewSize, t.viewSize,
				               ev.m, t.views[v].proj, /*transparentBg=*/false, t.views[v].clipNear,
				               t.views[v].clipFar, /*clipFadeFrac=*/0.15f);
			}
			g_gs.endFrame();
		});
	}

	g_frame_count++;
	if ((g_frame_count % 120) == 0) {
		static auto last = std::chrono::steady_clock::now();
		auto now = std::chrono::steady_clock::now();
		double ms = std::chrono::duration<double, std::milli>(now - last).count() / 120.0;
		last = now;
		g_avg_frame_ms = (float)ms;
		LOGI("frame %llu  ~%.1f ms/frame (%.1f fps) | PHASE wait=%.1f setup=%.1f render=%.1f end=%.1f ms | "
		     "predDisplayPeriod=%.1f ms | quality=%s scale=%.2f cap=%.2f",
		     (unsigned long long)g_frame_count,
		     ms, ms > 0.0 ? 1000.0 / ms : 0.0, pf_wait, pf_setup, pf_render, pf_end,
		     (double)frame_state.predictedDisplayPeriod / 1.0e6, g_quality.label(), g_gs.lastRenderScale(),
		     g_gs.maxRadiusFrac());
	}
	return true;
}

void
destroy_all()
{
	// A load still being read is dropped, not waited for (gs_load_queue.h): the worker
	// owns only its own copy, and frees it when the parse lets it stop. An upload in
	// flight goes with the renderer (cleanup).
	if (g_gs_ready) g_loads.Cancel(g_gs);
	g_loads.Shutdown(100);
	if (g_vk_device != VK_NULL_HANDLE) {
		vkDeviceWaitIdle(g_vk_device);
	}
	g_thumb.shutdown();  // finishes a pending write; its Vulkan objects, while the device lives
	if (g_gs_ready) {
		g_gs.cleanup();
		g_gs_ready = false;
	}
	// The HUD's swapchain and Vulkan objects, while the session and device live.
	gsbrowser::hud_destroy();
	// The atlas swapchain before its session (it used to be destroyed after,
	// which a runtime may already have torn down with the session).
	if (g_atlas_swapchain != XR_NULL_HANDLE) {
		xrDestroySwapchain(g_atlas_swapchain);
		g_atlas_swapchain = XR_NULL_HANDLE;
	}
	if (g_session != XR_NULL_HANDLE) {
		xrDestroySession(g_session);
		g_session = XR_NULL_HANDLE;
	}
	if (g_app_space != XR_NULL_HANDLE) {
		xrDestroySpace(g_app_space);
		g_app_space = XR_NULL_HANDLE;
	}
	if (g_vk_device != VK_NULL_HANDLE) {
		vkDestroyDevice(g_vk_device, nullptr);
		g_vk_device = VK_NULL_HANDLE;
	}
	if (g_vk_instance != VK_NULL_HANDLE) {
		vkDestroyInstance(g_vk_instance, nullptr);
		g_vk_instance = VK_NULL_HANDLE;
	}
	if (g_instance != XR_NULL_HANDLE) {
		xrDestroyInstance(g_instance);
		g_instance = XR_NULL_HANDLE;
	}
}

void
handle_cmd(struct android_app *app, int32_t cmd)
{
	switch (cmd) {
	case APP_CMD_INIT_WINDOW:
		LOGI("APP_CMD_INIT_WINDOW (window=%p)", app->window);
		g_native_window.store(app->window, std::memory_order_relaxed);
		if (g_instance == XR_NULL_HANDLE) {
			bool ok =
			    create_instance(app) &&
			    query_system_and_graphics_reqs() &&
			    create_vulkan_instance() &&
			    pick_physical_device() &&
			    create_vulkan_device() &&
			    create_session() &&
			    enumerate_rendering_modes() &&
			    create_swapchains() &&
			    create_reference_space() &&
			    gs_init();
			if (ok) {
				LOGI("%s", g_quality.init(g_gs, app->activity->internalDataPath != nullptr
				                                    ? app->activity->internalDataPath : "").c_str());
				// The Library and the viewer chrome (non-fatal: without them the
				// scene shows with its gestures alone and Open is the system
				// picker). Made before the first load so the load-time fit frames
				// clear of the chrome. debug.dxr.gs.browser=0 turns them off,
				// =scene skips the Library at start (captures, demos).
				// The user scenes' pictures (gs_thumbnail.h), beside the Library's state.
				if (app->activity->internalDataPath != nullptr)
					g_thumbs_dir = std::string(app->activity->internalDataPath) + "/thumbs";
				char prop[PROP_VALUE_MAX] = {0};
				const bool has_prop = __system_property_get("debug.dxr.gs.browser", prop) > 0;
				if (has_prop && prop[0] == '0') {
					LOGI("Library off (debug.dxr.gs.browser=0)");
				} else {
					gsbrowser::HudInit bi;
					bi.session = g_session;
					bi.instance = g_vk_instance;
					bi.physical_device = g_vk_phys_device;
					bi.device = g_vk_device;
					bi.queue = g_vk_queue;
					bi.queue_family = g_vk_queue_family;
					bi.width = (uint32_t)std::max<int32_t>(0, ANativeWindow_getWidth(app->window));
					bi.height = (uint32_t)std::max<int32_t>(0, ANativeWindow_getHeight(app->window));
					bi.touch = true;
					// The density: dpi / 240 keeps the size the HUD was tuned at on a
					// 320 dpi tablet; the chrome's dp are dpi / 160.
					const int32_t dpi = AConfiguration_getDensity(app->config);
					bi.ui_scale = dpi > 0 ? (float)dpi / 240.0f : 0.0f;
					bi.px_per_dp = dpi > 0 ? (float)dpi / 160.0f : 0.0f;
					bi.io = std::make_shared<gsbrowser::AssetSplatIo>(app->activity->assetManager);
					// Samples, Recent and the added folders. Listed on the provider's own
					// thread: a folder is scanned through the document provider each time the
					// Library opens. The activity object (NativeActivity's own reference)
					// lives as long as this app does.
					JavaVM *vm = app->activity->vm;
					jobject activity = app->activity->clazz;
					bi.catalog = gsbrowser::AndroidPlacesCatalog(vm, activity, g_thumbs_dir);
					bi.async = true;
					bi.remove_folder = [vm, activity](size_t index) {
						gsbrowser::CallActivityIntMethod(vm, activity, "libraryRemoveFolder", (int)index);
					};
					bi.state_dir = app->activity->internalDataPath != nullptr ? app->activity->internalDataPath : "";
					if (gsbrowser::hud_init(bi)) {
						g_chrome_px_per_dp.store(bi.px_per_dp > 0.0f ? bi.px_per_dp : 1.5f,
						                         std::memory_order_relaxed);
						// The Library is the home screen; the bundled sample loads
						// behind it, so Back shows a scene at once.
						if (!(has_prop && std::strcmp(prop, "scene") == 0)) gsbrowser::request_show();
					}
				}
				// Non-fatal: a failed load leaves the Library up.
				load_asset_scene(app, gsbrowser::kSampleSplats[0].file);
			}
			LOGI(ok ? "Bring-up complete." : "Bring-up failed; see logs.");
		}
		break;
	case APP_CMD_RESUME:
		g_quality.hold();  // the first frames back say nothing about the render cost
		break;
	case APP_CMD_TERM_WINDOW:
		// Stop polling a window that is going away.
		LOGI("APP_CMD_TERM_WINDOW");
		g_native_window.store(nullptr, std::memory_order_relaxed);
		break;
	case APP_CMD_DESTROY:
		LOGI("APP_CMD_DESTROY");
		g_native_window.store(nullptr, std::memory_order_relaxed);
		destroy_all();
		break;
	default:
		break;
	}
}

// Swipe-orbit input. gauss owns its NativeActivity window, but the runtime client's
// MonadoView display surface sits above it, so the native InputQueue
// (app->onInputEvent) is NOT fed (runtime#499) — touch arrives via
// MainActivity.dispatchTouchEvent → nativeOnTouch JNI instead (the same path the
// cube + model-viewer demos use). A one-finger drag rotates the virtual display
// (yaw/pitch), a double-tap re-centers; the values feed the DISPLAY rig pose at
// xrLocateViews. action uses MotionEvent.ACTION_* (0=DOWN, 1=UP, 2=MOVE), time_ms is
// the event time (for double-tap timing). Single-pointer (pointer 0).
void
process_touch_event(int32_t action, int32_t count, float x0, float y0, float x1, float y1)
{
	mark_user_input(); // any touch holds the auto-spin idle timer
	// Any touch on the scene shows the chrome again (in 3D it fades after 4 s
	// without one). Touches on the chrome or the Library never get here.
	gsbrowser::chrome_poke();
	static float last_x = 0.0f, last_y = 0.0f;            // 1-finger orbit anchor
	static float pinch_last = 0.0f;                        // last 2-finger distance
	static bool two_finger = false;                        // a 2-finger gesture is active
	static bool drag_valid = false;                        // a clean 1-finger drag

	std::lock_guard<std::mutex> lk(g_orbit_mutex);  // against the reset glide
	g_touch_down.store(action != AMOTION_EVENT_ACTION_UP && action != AMOTION_EVENT_ACTION_CANCEL,
	                   std::memory_order_relaxed);
	if (count >= 2) {
		// ── two fingers: pinch-to-zoom ── (suppresses orbit). Two-finger pan was
		// intentionally dropped — it competed with the pinch; lateral navigation is
		// via double-tap focus instead.
		drag_valid = false;
		/*
		 * Exactly two pointers, please. This panel delivers PHANTOM contacts
		 * during an ordinary one-finger swipe — measured on an NP02J, with
		 * count reported as 2 AND 3 while the user used one finger, p0 frozen
		 * at ~(1171,1319) and p1 jumping 629 -> 949 -> 320 -> 285 between
		 * samples. With count >= 3 the "second finger" at index 1 is whichever
		 * phantom the platform happened to order there, so there is no pinch to
		 * measure and we must not guess one.
		 */
		if (count != 2) {
			two_finger = false;
			pinch_last = 0.0f;
			return;
		}
		const float ex = x0 - x1, ey = y0 - y1;
		const float dist = sqrtf(ex * ex + ey * ey);
		/*
		 * A pinch STARTS on ACTION_POINTER_DOWN and only then. It used to start
		 * on any count >= 2 event including a MOVE, so a phantom contact
		 * appearing mid-swipe opened a pinch against a distance that was never
		 * a real finger separation.
		 */
		if (action == AMOTION_EVENT_ACTION_POINTER_DOWN) {
			pinch_last = dist;
			two_finger = true;
			g_orbit_motion.stop();  // the fingers take over from a reset glide
			return;
		}
		if (two_finger && pinch_last > 1.0f) {
			/*
			 * Clamp the PER-EVENT ratio. Real fingers change separation
			 * smoothly at touch-sample rate; the erratic samples above produced
			 * ratios like 998/370 = 2.7x in a single event, which is what made
			 * the model lurch in saccades. The 0.2x-8x clamp below only bounds
			 * the ACCUMULATED zoom, so it never caught this.
			 */
			float ratio = dist / pinch_last;
			if (ratio < 0.9f) ratio = 0.9f;
			if (ratio > 1.111f) ratio = 1.111f;
			float z = g_zoom.load(std::memory_order_relaxed) * ratio;
			if (z < 0.2f) z = 0.2f;
			if (z > 8.0f) z = 8.0f;
			g_zoom.store(z, std::memory_order_relaxed);
		}
		pinch_last = dist;
		return;
	}

	// ── fewer than two fingers ──
	pinch_last = 0.0f;
	switch (action) {
	case AMOTION_EVENT_ACTION_DOWN:
		last_x = x0;
		last_y = y0;
		drag_valid = true;
		two_finger = false;
		// A new touch takes over from a reset glide, wherever it is.
		g_reset_pending.store(false, std::memory_order_relaxed);
		g_orbit_motion.cancelDrag();  // also one whose release never came
		g_orbit_motion.beginDrag(gsorbit::OrbitSource::Touch, (double)now_ms() * 1e-3,
		                         g_orbit_yaw.load(std::memory_order_relaxed),
		                         g_orbit_pitch.load(std::memory_order_relaxed));
		break;
	case AMOTION_EVENT_ACTION_MOVE:
		// Suppress orbit while/after a 2-finger gesture (until all fingers lift) so
		// lifting one finger of a pinch doesn't snap the orbit.
		if (drag_valid && !two_finger) {
			const float dx = x0 - last_x;
			const float dy = y0 - last_y;
			last_x = x0;
			last_y = y0;
			// The finger of the long-press that started the glide: not until it is back.
			if (g_orbit_motion.inputSuppressed()) break;
			// macOS/Windows gauss: 0.005 rad/px, sign-flipped so the display tracks
			// the finger; pitch clamped to the scene's range.
			//
			// A photo scene only turns inside a small cone, so the same rate would
			// reach its edge after a few millimetres. There the drag is a share of
			// the window: half its width (or height) takes the scene to the edge,
			// and the angle stops at the edge so the way back starts at once.
			float gx = 0.005f, gy = 0.005f;
			const bool photo = orbit_in_cone();
			if (photo) {
				const uint32_t ww = g_win_px_w.load(std::memory_order_relaxed);
				const uint32_t wh = g_win_px_h.load(std::memory_order_relaxed);
				if (ww > 0 && wh > 0) {
					gx = GsPhotoCone::DragRadPerPx((float)ww);
					gy = GsPhotoCone::DragRadPerPx((float)wh);
				}
			}
			float yaw = g_orbit_yaw.load(std::memory_order_relaxed) - dx * gx;
			float pitch =
			    g_pitch_range.clamp(g_orbit_pitch.load(std::memory_order_relaxed) - dy * gy);
			if (photo) photo_cone().Clamp(yaw, pitch);
			g_orbit_yaw.store(yaw, std::memory_order_relaxed);
			g_orbit_pitch.store(pitch, std::memory_order_relaxed);
		}
		break;
	case AMOTION_EVENT_ACTION_UP:
	case AMOTION_EVENT_ACTION_CANCEL:
		drag_valid = false;
		two_finger = false;
		g_orbit_motion.cancelDrag();
		break;
	default:
		break;
	}
}

// Double-tap focus: store the tap NDC; the render loop raycasts it against the
// splat once it has the located views, and flies the rig to the hit (Chunk 2).
void
request_focus(float ndc_x, float ndc_y)
{
	mark_user_input();
	g_focus_ndc_x.store(ndc_x, std::memory_order_relaxed);
	g_focus_ndc_y.store(ndc_y, std::memory_order_relaxed);
	g_focus_pending.store(true, std::memory_order_release);
}

// Long-press, or Reset in the chrome: the render thread glides orbit, zoom and pivot back
// to the opening view (step_reset_glide).
void
reset_view(void)
{
	mark_user_input();
	g_reset_pending.store(true, std::memory_order_release);
	LOGI("gesture: reset view");
}

} // namespace

// ─── JNI bridge to MainActivity ──────────────────────────────────────────
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeSetRotation(
    JNIEnv * /*env*/, jobject /*thiz*/, jint rotation)
{
	g_display_rotation.store(rotation & 3, std::memory_order_relaxed);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeRuntimeUnavailable(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return g_runtime_unavailable.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeXrReady(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return (g_instance != XR_NULL_HANDLE) ? JNI_TRUE : JNI_FALSE;
}

// Gesture bridge: MainActivity.dispatchTouchEvent forwards multitouch here (the
// native InputQueue is not fed under the runtime overlay, runtime#499). count is
// the pointer count; (x1,y1) are valid only when count>=2.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeOnTouch(
    JNIEnv * /*env*/, jobject /*thiz*/, jint action, jint count, jfloat x0, jfloat y0, jfloat x1,
    jfloat y1)
{
	process_touch_event(action, count, x0, y0, x1, y1);
}

// Double-tap focus (from the Java GestureDetector). ndc_x/ndc_y are the tap in
// normalized device coords (+Y up); resolved against the splat in the render loop.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeFocusAt(
    JNIEnv * /*env*/, jobject /*thiz*/, jfloat ndc_x, jfloat ndc_y)
{
	request_focus(ndc_x, ndc_y);
}

// Long-press reset (from the Java GestureDetector).
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeResetView(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	reset_view();
	gsbrowser::chrome_note_reset();  // the kit's "View reset" chip (thread-safe)
}

// Kotlin polls this; true means the chrome's Open (or the Library's "Other
// files...") was tapped and the system document picker should be launched
// (native code can't start an Intent).
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeConsumeOpenRequest(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return g_open_picker_request.exchange(false, std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

// A picked document, already copied by Kotlin into app-private storage (the
// scene loaders need a filesystem path). Loaded on the android_main thread.
// `juri`, `size`, `mtime`: the document it was copied from (its URI, its size in bytes,
// its last-modified time in ms; -1 / 0 when unknown), the key of its thumbnail
// (library_cache.h), so the picture follows the document and not the copy.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeOpenScenePath(
    JNIEnv *env, jobject /*thiz*/, jstring jpath, jstring juri, jlong size, jlong mtime)
{
	const char *chars = env->GetStringUTFChars(jpath, nullptr);
	if (chars == nullptr) return;
	std::string uri;
	if (juri != nullptr) {
		const char *u = env->GetStringUTFChars(juri, nullptr);
		if (u != nullptr) {
			uri = u;
			env->ReleaseStringUTFChars(juri, u);
		}
	}
	// No thumbnail without a dir, or for a document whose size is unknown (its key could
	// not tell a replaced file from the old one).
	std::string thumb;
	if (!g_thumbs_dir.empty() && !uri.empty() && size >= 0)
		thumb = g_thumbs_dir + "/" + dxr::library::ThumbnailFileName(dxr::library::ThumbnailKey(uri, (int64_t)size, (int64_t)mtime));
	{
		std::lock_guard<std::mutex> lock(g_picked_path_mutex);
		g_picked_path = chars;
		g_picked_thumb = thumb;
		g_picked_uri = uri;
	}
	env->ReleaseStringUTFChars(jpath, chars);
	g_picked_pending.store(true, std::memory_order_release);
}

// A Library pick that could not be opened before any load (its document can no longer
// be read, or its copy failed): the Library comes back saying so, instead of closing on
// nothing. Any thread (the activity's copy thread).
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeOpenFailed(JNIEnv *env, jobject /*thiz*/, jstring jname)
{
	std::string name;
	if (jname != nullptr) {
		if (const char *n = env->GetStringUTFChars(jname, nullptr)) {
			name = n;
			env->ReleaseStringUTFChars(jname, n);
		}
	}
	gsbrowser::show_notice(name.empty() ? std::string("Could not open the scene") : "Could not open " + name);
	gsbrowser::request_show();
}

// ── The Library's places (SceneLibrary.kt, android_places.h) ─────────────────

extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeConsumeAddFolderRequest(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return g_add_folder_request.exchange(false, std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeConsumeOpenUri(
    JNIEnv *env, jobject /*thiz*/)
{
	std::string uri;
	{
		std::lock_guard<std::mutex> lock(g_open_uri_mutex);
		uri.swap(g_open_uri);
	}
	return env->NewStringUTF(uri.c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeLibraryChanged(
    JNIEnv * /*env*/, jobject /*thiz*/, jint folder_index)
{
	gsbrowser::refresh(folder_index >= 0 ? gsbrowser::kSourceFolder + (int)folder_index : -1);
}

extern "C" JNIEXPORT jintArray JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeLibraryLimits(
    JNIEnv *env, jobject /*thiz*/)
{
	const jint v[4] = {(jint)dxr::library::kMaxRecent, (jint)dxr::library::kMaxFolders, (jint)dxr::library::kMaxFolderDepth,
	                   (jint)dxr::library::kMaxFolderFiles};
	jintArray out = env->NewIntArray(4);
	if (out != nullptr) env->SetIntArrayRegion(out, 0, 4, v);
	return out;
}

extern "C" JNIEXPORT jlongArray JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeCopyLimits(
    JNIEnv *env, jobject /*thiz*/)
{
	const jlong v[2] = {(jlong)dxr::library::kMaxCopyBytes, (jlong)dxr::library::kMinFreeBytes};
	jlongArray out = env->NewLongArray(2);
	if (out != nullptr) env->SetLongArrayRegion(out, 0, 2, v);
	return out;
}

namespace {
std::string
JniString(JNIEnv *env, jstring s)
{
	if (s == nullptr) return std::string();
	const char *chars = env->GetStringUTFChars(s, nullptr);
	if (chars == nullptr) return std::string();
	std::string out = chars;
	env->ReleaseStringUTFChars(s, chars);
	return out;
}
} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeSanitizeName(
    JNIEnv *env, jobject /*thiz*/, jstring name)
{
	return env->NewStringUTF(dxr::library::SanitizeDisplayName(JniString(env, name)).c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeThumbnailKey(
    JNIEnv *env, jobject /*thiz*/, jstring uri, jlong size, jlong mtime)
{
	return env->NewStringUTF(dxr::library::ThumbnailKey(JniString(env, uri), (int64_t)size, (int64_t)mtime).c_str());
}

extern "C" JNIEXPORT jintArray JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativePlanCopyEviction(
    JNIEnv *env, jobject /*thiz*/, jobjectArray paths, jlongArray bytes, jlongArray last_used, jlong incoming,
    jlong free_bytes, jlong max_total, jlong min_free, jstring keep)
{
	std::vector<dxr::library::CachedCopy> copies;
	const jsize n = paths != nullptr ? env->GetArrayLength(paths) : 0;
	if (n > 0 && bytes != nullptr && last_used != nullptr && env->GetArrayLength(bytes) == n &&
	    env->GetArrayLength(last_used) == n) {
		std::vector<jlong> b((size_t)n), u((size_t)n);
		env->GetLongArrayRegion(bytes, 0, n, b.data());
		env->GetLongArrayRegion(last_used, 0, n, u.data());
		for (jsize i = 0; i < n; ++i) {
			jstring p = (jstring)env->GetObjectArrayElement(paths, i);
			dxr::library::CachedCopy c;
			c.path = JniString(env, p);
			c.bytes = (int64_t)b[(size_t)i];
			c.lastUsed = (int64_t)u[(size_t)i];
			copies.push_back(std::move(c));
			if (p != nullptr) env->DeleteLocalRef(p);
		}
	}
	const std::vector<size_t> plan = dxr::library::PlanCopyEviction(copies, (int64_t)incoming, (int64_t)free_bytes,
	                                                              (int64_t)max_total, (int64_t)min_free,
	                                                              JniString(env, keep));
	jintArray out = env->NewIntArray((jsize)plan.size());
	if (out != nullptr && !plan.empty()) {
		std::vector<jint> v(plan.begin(), plan.end());
		env->SetIntArrayRegion(out, 0, (jsize)v.size(), v.data());
	}
	return out;
}

// ── The Library and the viewer chrome (browser_hud.h); UI thread ─────────────

// True while the Library page shows: every touch is its own, none reaches the scene.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeBrowserShowing(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return gsbrowser::showing() ? JNI_TRUE : JNI_FALSE;
}

// One touch for the HUD (the Library page or the chrome), window fractions;
// action: 0 down, 1 up, 2 move.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeBrowserTouch(
    JNIEnv * /*env*/, jobject /*thiz*/, jint action, jfloat fx, jfloat fy)
{
	gsbrowser::chrome_poke();
	gsbrowser::push_touch((int)action, (float)fx, (float)fy);
}

// Back: true if it closed a chrome sheet or the Library, false to let the system
// handle it.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeBrowserBack(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	// An open chrome sheet (More, a menu, the gestures sheet) closes first, then the Library.
	if (gsbrowser::chrome_escape()) return JNI_TRUE;
	return gsbrowser::request_back() ? JNI_TRUE : JNI_FALSE;
}

// Does a press at window fraction (fx, fy) land on the chrome (its bars, or
// anywhere while a sheet is open)? True: MainActivity sends the whole gesture to
// nativeBrowserTouch instead of the scene gestures.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeChromeHit(
    JNIEnv * /*env*/, jobject /*thiz*/, jfloat fx, jfloat fy)
{
	const uint32_t w = g_win_px_w.load(std::memory_order_relaxed);
	const uint32_t h = g_win_px_h.load(std::memory_order_relaxed);
	if (w == 0 || h == 0) return JNI_FALSE;
	return gsbrowser::chrome_hit((float)fx * (float)w, (float)fy * (float)h) ? JNI_TRUE : JNI_FALSE;
}

// The system bars' and the display cutout's insets, as fractions of the window
// (left, top, right, bottom): the chrome keeps its controls inside them.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeSetInsets(
    JNIEnv * /*env*/, jobject /*thiz*/, jfloat l, jfloat t, jfloat r, jfloat b)
{
	g_inset_frac[0].store((float)l, std::memory_order_relaxed);
	g_inset_frac[1].store((float)t, std::memory_order_relaxed);
	g_inset_frac[2].store((float)r, std::memory_order_relaxed);
	g_inset_frac[3].store((float)b, std::memory_order_relaxed);
}

// The platform asks for reduced motion (animator duration scale 0): the setting
// chip shows and hides without fades.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_gausssplat_1vk_1android_MainActivity_nativeSetReducedMotion(
    JNIEnv * /*env*/, jobject /*thiz*/, jboolean reduced)
{
	gsbrowser::chrome_reduced_motion(reduced == JNI_TRUE);
}

extern "C" void
android_main(struct android_app *app)
{
	LOGI("gausssplat_vk_android: android_main entered");
	app->onAppCmd = handle_cmd;
	// Swipe-orbit touch arrives via MainActivity.dispatchTouchEvent → nativeOnTouch
	// (runtime#499: the native InputQueue is not fed under the runtime's overlay),
	// not via app->onInputEvent.

	if (!initialize_loader(app)) {
		LOGE("OpenXR loader init failed");
	}

	while (true) {
		const int poll_timeout_ms = g_session_running ? 0 : 250;
		int events;
		struct android_poll_source *source;
		while (ALooper_pollAll(poll_timeout_ms, nullptr, &events, (void **)&source) >= 0) {
			if (source != nullptr) {
				source->process(app, source);
			}
			if (app->destroyRequested != 0) {
				destroy_all();
				return;
			}
		}
		if (g_instance != XR_NULL_HANDLE) {
			poll_xr_events();
			if (g_exit_requested) {
				destroy_all();
				return;
			}
			// A Library pick (an APK asset name) or a document the system picker
			// handed over (staged by Kotlin) loads here, where the Vulkan device
			// is valid; the renderer waits its in-flight frames itself.
			{
				std::string pick;
				if (gsbrowser::take_pick(pick)) {
					if (gsbrowser::IsDocumentUri(pick)) {
						// Recent or an added folder: Kotlin copies it into the cache, then
						// hands it back through nativeOpenScenePath.
						std::lock_guard<std::mutex> lock(g_open_uri_mutex);
						g_open_uri = pick;
					} else {
						load_asset_scene(app, pick.c_str());
					}
				}
				if (gsbrowser::take_add_folder()) {
					g_add_folder_request.store(true, std::memory_order_relaxed);
				}
				if (gsbrowser::take_other_files()) {
					g_open_picker_request.store(true, std::memory_order_relaxed);
				}
				if (g_picked_pending.exchange(false, std::memory_order_acquire)) {
					std::string path, thumb, uri;
					{
						std::lock_guard<std::mutex> lock(g_picked_path_mutex);
						path = g_picked_path;
						thumb = g_picked_thumb;
						uri = g_picked_uri;
					}
					if (!path.empty()) {
						const size_t slash = path.find_last_of('/');
						JavaVM *vm = app->activity->vm;
						jobject activity = app->activity->clazz;
						// The Library closed when the pick was made (a tile and "Other files..."
						// alike), so the load runs behind the viewer. Landing does not close it
						// again: a Library the user opened during the load stays open.
						load_scene_path(path, slash == std::string::npos ? path : path.substr(slash + 1), thumb,
						                [vm, activity, uri](bool ok) {
							                // A document that could not be opened leaves Recent.
							                if (!ok && !uri.empty())
								                gsbrowser::CallActivityStringMethod(vm, activity, "libraryLoadFailed", uri);
						                });
					}
				}
				// A scene loading in the background uploads a piece, or is swapped in (its
				// `done` runs here). Also while the session is not running: the device lives.
				if (g_gs_ready) {
					g_loads.Pump(g_gs);
					// The memory rule freed the old scene for room: nothing to draw until
					// the new one lands (the wait animation shows).
					if (!g_gs.hasScene()) g_scene_loaded.store(false, std::memory_order_relaxed);
				}
				// The Library shows flat (or in 3D, its grid switch on): borrow that
				// mode while it shows, hand the old one back on close.
				int32_t flat = -1, mode3d = -1;
				for (uint32_t i = 0; i < g_rmode_count; i++) {
					if (!g_rmode_requestable[i]) continue;
					if (flat < 0 && !g_rmode_3d[i] && g_rmode_vc[i] == 1) flat = (int32_t)i;
					if (mode3d < 0 && g_rmode_3d[i]) mode3d = (int32_t)i;
				}
				if (g_pfn_request_mode != nullptr) {
					gsbrowser::update_mode_borrow(g_rmode_current.load(std::memory_order_relaxed), flat, mode3d,
					                              [](uint32_t mode) { g_ms_want = (int32_t)mode; });
				}
			}
			// The smooth mode switch: one step per frame, before the rig is built.
			// Idle in 3D it hands the rig in force its 3D depth (g_depth / g_photo_depth).
			{
				static int64_t s_ms_prev_ns = 0;
				struct timespec ts;
				clock_gettime(CLOCK_MONOTONIC, &ts);
				const int64_t now_ns = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
				float ms_dt = s_ms_prev_ns == 0 ? 0.0f : (float)(now_ns - s_ms_prev_ns) * 1e-9f;
				if (ms_dt > 0.1f) ms_dt = 0.1f;
				s_ms_prev_ns = now_ns;
				const bool can_request = g_pfn_request_mode != nullptr && g_session != XR_NULL_HANDLE;
				const float steady = rig_depth();
				if (g_rmode_count == 0) {
					// No mode table (an older runtime, or no display_info): the
					// sequencer would read every mode as 2D; render the steady depth.
					g_ms_ipd = steady;
					g_ms_parallax = steady;
				} else {
					const dxr::ModeSwitchFrame f = g_mode_switch.step(
					    ms_dt, can_request ? g_ms_want : -1, g_rmode_count, g_rmode_vc,
					    g_rmode_current.load(std::memory_order_relaxed), steady, steady);
					g_ms_ipd = f.ipd;
					g_ms_parallax = f.parallax;
					if (f.fire && can_request) g_pfn_request_mode(g_session, f.mode);
				}
				g_ms_want = -1;
			}
			// Drive frames from READY (not SYNCHRONIZED+): a CTS-compliant
			// runtime only advances READY->SYNCHRONIZED on the first
			// xrBeginFrame, so gating on SYNCHRONIZED+ deadlocks at READY ->
			// black (David's #507). render_frame honors shouldRender.
			if (app->window != nullptr && g_session_running) {
				render_frame();
			}
		}
	}
}
