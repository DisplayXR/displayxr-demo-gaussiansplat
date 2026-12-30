// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// browser_hud: the in-app splat browser (the Library) as a full-window HUD layer, for every leg. It owns:
//   - a full-window swapchain submitted as an XrCompositionLayerWindowSpaceDXR
//     (x = y = 0, w = h = 1, disparity 0), the media player's HUD recipe;
//   - Dear ImGui through the player's ImGuiLayer (copied verbatim under
//     from_mediaplayer/), with its own command buffers and fences, because the splat
//     renderer records and submits its own;
//   - the browser view (splat_browser.h) over a SplatProvider (splat_provider.h);
//   - the mode borrow: while the browser shows, the panel is asked for its 2D mode so the
//     page reads cleanly, or for its 3D mode while the page's "2D | 3D" switch is on 3D;
//     the mode in force before is handed back on close (or a pick) unless something else
//     changed the mode meanwhile. The switch is remembered between openings and launches
//     (browser_view.txt in HudInit::state_dir); a fresh install starts in 2D;
//   - the 3D grid's projection pass (render_grid_3d): with the switch on 3D, the leg hands
//     the browser its projection image instead of rendering the splats, and the tiles are
//     drawn there, a view pair per tile (splat_browser.h, grid_3d_renderer.h). The panel is
//     never left dark: the projection layer keeps rendering under the page.
//
// Android creates the HUD at bring-up at the window's size (HudInit::width/height) and
// feeds touches; desktop creates it on the first show and follows the window's size
// (render()'s width/height), and feeds the mouse and keys (pointer_*, key()).
//
// Threads: request_show / request_back / showing / push_touch / pointer_* / key are safe
// from any thread (a window's message thread, the Java UI thread). Everything else runs on
// the thread that renders and submits frames.
#pragma once

#ifndef XR_USE_GRAPHICS_API_VULKAN
#define XR_USE_GRAPHICS_API_VULKAN
#endif
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
// XrCompositionLayerWindowSpaceDXR. Every window-binding header declares it; the Win32 one
// does so unguarded, so on Windows it must be the one (the Cocoa one steps aside for it).
#if defined(_WIN32)
#include <openxr/XR_DXR_win32_window_binding.h>
#else
#include <openxr/XR_DXR_cocoa_window_binding.h>
#endif

#include "splat_provider.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace gsbrowser {

class DesktopPlaces;

struct HudInit {
	XrSession session = XR_NULL_HANDLE;
	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice physical_device = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	VkQueue queue = VK_NULL_HANDLE;
	uint32_t queue_family = 0;
	// Touch (Android): create the HUD now, at this size in pixels. Desktop: leave 0; the HUD
	// is made on the first show at render()'s size.
	uint32_t width = 0, height = 0;
	bool touch = false;
	// HUD pixels per design unit (dxr_ui/ui_scale.h): Android's density / 240 (touch), the
	// window's display scale on desktop. 0 = 1.
	float ui_scale = 0.0f;
	// HUD pixels per dp for the viewer chrome (displayxr::ui): Android's density / 160,
	// the backing / DPI scale on desktop. 0 = derive it from ui_scale (x 1.5 on touch).
	float px_per_dp = 0.0f;
	// The content: the scenes' bytes, the list, and whether to list on a worker thread.
	std::shared_ptr<SplatIo> io;
	Catalog catalog;
	bool async = false;
	// Desktop: the recents and folders (Add folder..., the cross on a folder). Not owned.
	DesktopPlaces *places = nullptr;
	// Android: forget the folder at this index (the leg keeps the folders, not DesktopPlaces).
	std::function<void(size_t index)> remove_folder;
	// Where browser_view.txt (the page's remembered settings) lives: the app's data
	// directory on Android. Empty: `places`' directory (desktop), else nothing is kept.
	std::string state_dir;
};

// Bring the browser up. Non-fatal: false leaves the app as it was (Open goes straight to the
// system's file dialog).
bool hud_init(const HudInit &init);
void hud_destroy();
bool available();

// Show the browser. False when it is not available (the caller falls back to its dialog).
bool request_show();
// Back: true if the browser was showing (it closes), false to let the caller handle it.
bool request_back();
bool showing();

// Touch (Android): one pointer event, window fractions (0..1). action: 0 down, 1 up, 2 move.
void push_touch(int action, float fx, float fy);

// Mouse and keyboard (desktop), in the same pixels as render()'s width and height.
void pointer_move(float x, float y);
void pointer_button(int button, bool down);  // 0 left, 1 right, 2 middle
void pointer_wheel(float notches);           // + = away from the user (scrolls up)
void pointer_leave();
enum class Key { Escape, PageUp, PageDown, Home, End, Up, Down, Left, Right, Enter };
void key(Key k, bool down);

// What the user did, for the caller to service. take_pick: the picked scene's uri (a file
// path on desktop, an APK asset name on Android).
bool take_pick(std::string &uri);
bool take_other_files();
bool take_add_folder();

// Desktop: a folder the user chose after take_add_folder() returned true; shows it.
void add_folder(const std::string &path);
// Desktop: a scene was opened (any way): it goes to the top of Recent.
void note_opened(const std::string &path);
// Desktop: a scene that could not be opened leaves Recent (if it was there).
void forget_recent(const std::string &path);
// Any thread: a short message on the Library's page (e.g. "Could not open x.ply") the next
// time it shows, for a few seconds. With request_show(), a pick that could not be opened
// brings the page back with the reason instead of closing it.
void show_notice(const std::string &text);

// Any thread: a scene's thumbnail was written (gs_thumbnail.h). The Library, if it shows,
// lists again at once and shows the picture; otherwise it shows it the next time it opens.
void thumbnails_changed();
// Any thread: what the catalog lists changed (Android: a folder added, a copy removed): list
// again if the Library shows; `selectTag` >= 0 shows that source once listed (a folder just
// added: kSourceFolder + its index).
void refresh(int selectTag = -1);

// Render thread, between xrBeginFrame and xrEndFrame, BEFORE the projection is rendered
// (render_grid_3d draws what this call laid out): when showing, draw this frame and fill
// `layer` (returns true). The layer goes last, over the projection and every other layer.
// `width` x `height`: the window's size in pixels (0 x 0 = keep the HUD's size); a change
// remakes the HUD's swapchain. `ui_scale`: as in HudInit (0 = unchanged).
bool render(XrCompositionLayerWindowSpaceDXR *layer, uint32_t width = 0, uint32_t height = 0,
            float ui_scale = 0.0f);

// Render thread, after render() and in place of the splats' render, with the projection
// swapchain image acquired: when the browser shows with its 3D grid on, draw the grid into
// `image` (atlas_width x atlas_height, `format`), views 0..view_count-1 at render_width x
// render_height tiles in `tile_columns` columns, wait for it, and return true; the caller
// then submits the projection as usual and skips the splats. False: nothing was drawn,
// render the frame as usual. One view is fine (the first pictures, flat).
bool render_grid_3d(VkImage image, VkFormat format, uint32_t atlas_width, uint32_t atlas_height,
                    uint32_t render_width, uint32_t render_height, uint32_t tile_columns, uint32_t view_count);

// Every frame, on the thread that requests modes: the mode borrow. `active` is the current
// rendering-mode index, `flat` the requestable 2D mode and `mode3d` the requestable 3D mode
// (-1 when there is none; no 3D mode hides the page's "2D | 3D" switch), `request` asks for
// a mode.
void update_mode_borrow(uint32_t active, int32_t flat, int32_t mode3d,
                        const std::function<void(uint32_t mode)> &request);


// ── The viewer chrome (displayxr::ui) ──────────────────────────────────────
// While the browser page is not showing, render() draws the viewer's own chrome into the
// same HUD: the top bar (Back to Library, the scene's file name, Open, Help, More), the
// dock (2D | 3D, auto-rotate, reset, the Object | Scene rig), More (see-through, 3D depth, focus,
// hands, info, help) and the shortcuts sheet. In see-through nothing is drawn: the window
// is the splats alone. The leg describes its state each frame and services the presses;
// the chrome itself holds no viewer state.

struct ViewerState {
	std::string title;              // the scene's file name; empty: "Splat Viewer"
	bool library = true;            // the top bar's way back to the Library (standalone only)
	bool touch = false;             // finger-sized targets, bottom sheets, no tooltips
	bool mac_keys = false;          // name keys the macOS way (Control+Shift+3)
	// 2D / 3D
	bool have3D = false;            // the display has a 3D mode (false: no switch)
	bool is3D = false;              // the mode in force
	bool mode_locked = false;       // a workspace controller owns the mode: the switch shows disabled
	bool mode_busy = false;         // the app's dxr::ModeSwitch is gliding
	// View
	bool auto_rotate = false;
	bool auto_rotate_available = true;  // false on a photo scene (either rig): no turntable
	// The rig: Object (the display rig, turn the object) or Scene (the camera rig, look
	// into a photo-lifted scene). rig_available: the leg can switch it for this scene.
	bool rig_available = false;
	bool roam_rig = false;          // the Scene choice is roaming, not a photo
	bool scene_rig = false;         // true: the camera rig is in force
	// Background
	bool see_through_available = false;
	bool see_through = false;
	// 3D depth (- / =): "100 %"; empty: no depth row
	std::string depth;
	// False at the end of the range: that button of the row is dimmed.
	bool depth_down = true, depth_up = true;
	// Focus, under 3D depth: the camera rig's convergence, in steps from the scene's own ("0",
	// "+2", "-1"). False (a leg without it, or the display rig): no row.
	bool focus_available = false;
	std::string focus;
	bool focus_near = true, focus_far = true;
	// Render quality: the choice in force ("Auto", "Full"); empty: no row. The detail is
	// shown after it ("70%", the scale Auto picked) and changes without a chip.
	std::string quality;
	std::string quality_detail;
	// Ghost hands (H), where the leg tracks hands
	bool hands_available = false;
	bool hands = false;
	// Stored viewpoints (extras.displayxr.views; 3dgs_common/gs_viewpoints.h): the dock's
	// viewpoint menu, next to the rig. Fewer than two names: no control.
	std::vector<std::string> views;      // the names, in order
	std::vector<std::string> view_rigs;  // per view: "Display rig" / "Camera rig"
	int view_current = -1;               // the view in force (or being moved to)
	std::string view_detail;             // "2 of 3"
	std::string view_rig_now;            // the rig in force, for the Info panel
	// Info (Tab)
	bool info = false;
	std::vector<std::string> info_lines;
	// A transient message, drawn by the kit in the setting chip's slot (legs that draw their
	// own pass empty). Setting changes need none: the kit's chip names them by itself.
	std::string toast;
	float toast_alpha = 0.0f;
	// The wait animation in the middle of the canvas, 0..1 (0 = none): what
	// GsLoadQueue::UpdateWait() returned this frame. Drawn while the rest of the chrome is
	// faded out or hidden too, since the scene is not drawn meanwhile.
	float loading = 0.0f;
	// Safe-area insets, HUD pixels (left, top, right, bottom): status / navigation bars and
	// cutouts on Android, 0 on desktop.
	float insets[4] = {0, 0, 0, 0};
	bool visible = true;            // false: draw nothing this frame
};

enum class ViewerAction {
	Back,          // back to the Library
	Open,          // Open (the Library standalone, else the file dialog)
	Mode2D,        // the switch asked for 2D (raise the app's 2D request, mode_keys.h)
	Mode3D,        // ... for 3D
	AutoRotate,    // M
	Reset,         // Space
	Rig,           // option = 0 Object (display rig), 1 Scene (camera rig)
	SeeThrough,    // toggle the see-through background (Ctrl+T)
	DepthDown,     // -
	DepthUp,       // =
	FocusNear,     // the zero-parallax plane a step towards the viewer
	FocusFar,      // ... a step away
	QualityNext,   // the next render quality
	QualityPrev,   // the previous one
	Hands,         // H
	Info,          // toggle the info panel (Tab)
	Viewpoint,     // option = the view picked from the dock's list
};
struct ViewerPress {
	ViewerAction action;
	int option = -1;
};

// render() with the viewer chrome: when the page shows, it draws the page (the chrome is
// hidden); otherwise, with `viewer` set, the chrome. `presses` receives what was pressed
// this frame. Returns true when `layer` was filled (submit it last).
bool render(XrCompositionLayerWindowSpaceDXR *layer, uint32_t width, uint32_t height, float ui_scale,
            const ViewerState *viewer, std::vector<ViewerPress> *presses);

// Any thread: does a pointer-down at HUD pixel (x, y) belong to the chrome (the last frame
// drawn)? True: send the press to the chrome (pointer_* / push_touch), not to the splats.
bool chrome_hit(float x, float y);
// Any thread: the chrome's interactive rects (HUD pixels, x y w h), e.g. for click-through.
std::vector<std::array<float, 4>> chrome_rects();
// Any thread: user input happened (in 3D the chrome fades after 4 s without any).
void chrome_poke();
// Any thread: the view was reset (Space, the dock's Reset, a long press): a "View reset"
// chip. The other setting chips (2D / 3D, auto-rotate, the rig, 3D depth, focus, hands, leaving
// see-through) come from the ViewerState by themselves.
void chrome_note_reset();
// Any thread: the platform asks for reduced motion (the chip shows / hides without fades,
// a scene that landed is there at once).
void chrome_reduced_motion(bool reduced);
// Any thread: ... and whether it does (false until the leg says so).
bool reduced_motion();
// Any thread, no HUD needed: the part of a width x height window (any unit, with
// px_per_dp of them per dp; insets in the same unit: left, top, right, bottom) that the
// viewer chrome leaves to the scene -- below the top bar, above the bottom dock (portrait)
// or left of the right rail (landscape). out = x0, y0, x1, y1 as fractions of the window,
// y down. `chrome_shown` false (see-through: no chrome) or DXR_GS_CHROME=hide:
// the whole window, and false is returned. For framing (common/splat_safe_area.h).
bool chrome_content_area(float width, float height, float px_per_dp, const float insets[4], bool touch,
                         bool chrome_shown, float out[4]);
// Any thread: Esc / Back: close the chrome's open sheet. True when one was open.
bool chrome_escape();
// Any thread: F1 / ?: toggle the shortcuts sheet.
void chrome_toggle_help();

// The runtime rejected the layer: stop showing it this session (Open falls back to the
// caller's dialog).
void disable();
// Desktop legs whose frame submit reports only success: call once a frame the browser layer
// was submitted. Three failures in a row disable the browser.
void report_frame(bool submitted_ok);

} // namespace gsbrowser
