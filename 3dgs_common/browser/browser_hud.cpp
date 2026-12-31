// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "browser_hud.h"

#include "../gs_load_wait.h"  // the wait animation's timing

#include "desktop_places.h"
#include "grid_3d_renderer.h"
#include "splat_browser.h"

#include "dxr_browser/grid_3d.h"
#include "dxr_browser/layout.h"

#include "ColorPolicy.h"
#include "Log.h"
#include "dxr_ui/chrome.h"
#include "dxr_ui/icons.h"
#include "dxr_ui/imgui_layer.h"
#include "dxr_ui/mode_switch_control.h"
#include "dxr_ui/style.h"
#include "dxr_ui/theme.h"
#include "dxr_ui/ui_scale.h"

#include "imgui.h"

#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <mutex>
#include <vector>

namespace gsbrowser {

namespace {

// The touch metrics of the media player's Android leg (kTouchUiScale there).
constexpr float kTouchUiScale = 1.6f;
constexpr uint32_t kFramesInFlight = 3;

struct Hud {
	HudInit init;
	XrSwapchain swapchain = XR_NULL_HANDLE;
	uint32_t w = 0, h = 0;
	VkFormat format = VK_FORMAT_UNDEFINED;
	bool mutableHud = false;
	VkCommandPool pool = VK_NULL_HANDLE;
	VkCommandBuffer cmd[kFramesInFlight] = {};
	VkFence fence[kFramesInFlight] = {};
	uint32_t frame = 0;
	dxr::ui::ImGuiLayer imgui;
	std::unique_ptr<SplatProvider> provider;
	SplatBrowser browser;
	bool ready = false;    // the swapchain, ImGui and the view are up
	bool failed = false;   // making them failed: the browser is off
	int failedFrames = 0;  // report_frame

	// The 3D grid's projection pass (render_grid_3d).
	Grid3DRenderer grid;
	VkFormat gridFormat = VK_FORMAT_UNDEFINED;  // what `grid` was made for; UNDEFINED: not made
	bool gridFailed = false;
	VkCommandBuffer gridCmd = VK_NULL_HANDLE;
	VkFence gridFence = VK_NULL_HANDLE;
	bool built = false;       // render() laid the page out this frame, render_grid_3d not run yet
	bool gridDrawn = false;   // the last projection pass drew the grid: the page may be see-through

	// The viewer chrome (render() with a ViewerState, while the page is hidden).
	dxr::ui::Chrome chrome;
	float pxPerDp = 1.0f;
	bool chromeShown = false;  // the last frame drew the chrome (hit tests read it)

	// The page's remembered settings (the 3D grid switch), and their file.
	dxr::browser::ViewPrefs prefs;
	std::string prefsPath;
};

Hud *g_hud = nullptr;  // the render thread only
std::atomic<bool> g_available{false};
std::atomic<bool> g_showing{false};
std::atomic<bool> g_show_request{false};
std::atomic<bool> g_hide_request{false};
std::atomic<bool> g_other_files{false};
std::atomic<bool> g_places_open{false};   // touch: the places sheet is open (Back closes it)
std::atomic<bool> g_places_close{false};
std::atomic<bool> g_add_folder{false};
std::atomic<bool> g_relist{false};         // thumbnails_changed() / refresh(): list again while showing
std::atomic<int> g_select_tag{-1};         // refresh(tag): the source to show once listed
std::atomic<bool> g_grid3d{false};         // the "2D | 3D" switch (remembered, browser_view.txt)
std::atomic<bool> g_mode3d_available{false};  // the panel has a requestable 3D mode
std::atomic<bool> g_chrome_escape{false};     // chrome_escape(), for the render thread
std::atomic<bool> g_chrome_help{false};       // chrome_toggle_help(), for the render thread
std::atomic<bool> g_chrome_live{false};       // the last frame drew the chrome
std::atomic<bool> g_chrome_reset{false};      // chrome_note_reset(): a "View reset" chip
std::atomic<bool> g_reduced_motion{false};    // chrome_reduced_motion()

std::mutex g_mutex;  // the pick, and the desktop input queue
std::string g_pick;
bool g_picked = false;
std::string g_notice;  // show_notice(), for the page's next frame (under g_mutex)

struct InputEvent {
	enum Type { Move, Button, Wheel, Leave, KeyEvent } type;
	float x = 0.0f, y = 0.0f;
	int button = 0;
	bool down = false;
	Key key = Key::Escape;
};
std::vector<InputEvent> g_input;
std::vector<std::string> g_new_folders;  // add_folder(), for the render thread

// The mode borrow (the mode-requesting thread).
dxr::browser::ModeBorrow g_borrow;

double now_s()
{
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

ImGuiKey ImKey(Key k)
{
	switch (k) {
	case Key::Escape: return ImGuiKey_Escape;
	case Key::PageUp: return ImGuiKey_PageUp;
	case Key::PageDown: return ImGuiKey_PageDown;
	case Key::Home: return ImGuiKey_Home;
	case Key::End: return ImGuiKey_End;
	case Key::Up: return ImGuiKey_UpArrow;
	case Key::Down: return ImGuiKey_DownArrow;
	case Key::Left: return ImGuiKey_LeftArrow;
	case Key::Right: return ImGuiKey_RightArrow;
	case Key::Enter: return ImGuiKey_Enter;
	}
	return ImGuiKey_None;
}

// The player's choice of HUD format: R8G8B8A8_SRGB, else _UNORM, else the first the
// runtime offers. On an sRGB HUD ImGuiLayer draws through UNORM views (MUTABLE_FORMAT).
// `mutable_hud` in: try MUTABLE_FORMAT first; out: whether that is what was made.
bool create_swapchain(Hud &hud, std::vector<VkImage> &images, VkFormat &format, bool &mutable_hud)
{
	uint32_t count = 0;
	if (xrEnumerateSwapchainFormats(hud.init.session, 0, &count, nullptr) != XR_SUCCESS || count == 0) return false;
	std::vector<int64_t> formats(count);
	if (xrEnumerateSwapchainFormats(hud.init.session, count, &count, formats.data()) != XR_SUCCESS) return false;
	int64_t fmt = formats[0];
	bool found = false;
	for (int64_t want : {(int64_t)mp::color::kR8G8B8A8_SRGB, (int64_t)mp::color::kR8G8B8A8_UNORM}) {
		for (int64_t f : formats) {
			if (f == want) {
				fmt = f;
				found = true;
				break;
			}
		}
		if (found) break;
	}
	XrSwapchainCreateInfo ci = {};
	ci.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
	                XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
	ci.format = fmt;
	ci.sampleCount = 1;
	ci.width = hud.w;
	ci.height = hud.h;
	ci.faceCount = 1;
	ci.arraySize = 1;
	ci.mipCount = 1;
	const bool try_mutable = mutable_hud;
	mutable_hud = try_mutable && xrCreateSwapchain(hud.init.session, &ci, &hud.swapchain) == XR_SUCCESS;
	if (!mutable_hud) {
		if (try_mutable) LOG_WARN("browser: HUD swapchain with MUTABLE_FORMAT failed, retrying with a staging copy");
		ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
		                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
		if (xrCreateSwapchain(hud.init.session, &ci, &hud.swapchain) != XR_SUCCESS) {
			hud.swapchain = XR_NULL_HANDLE;
			return false;
		}
	}
	uint32_t n = 0;
	xrEnumerateSwapchainImages(hud.swapchain, 0, &n, nullptr);
	std::vector<XrSwapchainImageVulkanKHR> xr_images(n);
	for (auto &im : xr_images) {
		im.type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR;
		im.next = nullptr;
	}
	if (n == 0 || xrEnumerateSwapchainImages(hud.swapchain, n, &n,
	                                         (XrSwapchainImageBaseHeader *)xr_images.data()) != XR_SUCCESS) {
		return false;
	}
	images.clear();
	for (const auto &im : xr_images) images.push_back(im.image);
	format = (VkFormat)fmt;
	LOG_INFO("browser: HUD swapchain %ux%u, %u images, format %lld (%s)", hud.w, hud.h, n, (long long)fmt,
	         mp::color::IsSrgb8(fmt) ? "sRGB" : "UNORM");
	return true;
}

// The page's settings: <dir>/browser_view.txt, dxr::browser::ViewPrefs text (today only
// `grid3d=on`, written while the switch is on; a future settings page reads and writes the
// same file).
void load_prefs(Hud &hud, const std::string &dir)
{
	if (dir.empty()) return;
	hud.prefsPath = (std::filesystem::path(dir) / "browser_view.txt").string();
	std::ifstream in(hud.prefsPath, std::ios::binary);
	if (!in) return;  // a fresh install: 2D
	std::stringstream text;
	text << in.rdbuf();
	hud.prefs = dxr::browser::ParseViewPrefs(text.str(), 0.0f, 1.0e6f);
	g_grid3d.store(hud.prefs.grid3D, std::memory_order_relaxed);
	LOG_INFO("browser: view settings from %s (3D grid %s)", hud.prefsPath.c_str(), hud.prefs.grid3D ? "on" : "off");
}

void save_prefs(Hud &hud)
{
	if (hud.prefsPath.empty()) return;
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(hud.prefsPath).parent_path(), ec);
	std::ofstream out(hud.prefsPath, std::ios::binary | std::ios::trunc);
	out << dxr::browser::FormatViewPrefs(hud.prefs);
	if (!out) LOG_WARN("browser: could not write %s", hud.prefsPath.c_str());
}

bool create_commands(Hud &hud)
{
	VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	pci.queueFamilyIndex = hud.init.queue_family;
	if (vkCreateCommandPool(hud.init.device, &pci, nullptr, &hud.pool) != VK_SUCCESS) return false;
	VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	ai.commandPool = hud.pool;
	ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	ai.commandBufferCount = kFramesInFlight;
	if (vkAllocateCommandBuffers(hud.init.device, &ai, hud.cmd) != VK_SUCCESS) return false;
	VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
	for (uint32_t i = 0; i < kFramesInFlight; ++i) {
		if (vkCreateFence(hud.init.device, &fci, nullptr, &hud.fence[i]) != VK_SUCCESS) return false;
	}
	// The 3D grid's pass: one buffer, waited on before the projection image is released.
	ai.commandBufferCount = 1;
	if (vkAllocateCommandBuffers(hud.init.device, &ai, &hud.gridCmd) != VK_SUCCESS) return false;
	if (vkCreateFence(hud.init.device, &fci, nullptr, &hud.gridFence) != VK_SUCCESS) return false;
	return true;
}

void destroy(Hud &hud)
{
	if (hud.init.device != VK_NULL_HANDLE) vkDeviceWaitIdle(hud.init.device);
	hud.grid.cleanup();
	hud.gridFormat = VK_FORMAT_UNDEFINED;
	hud.browser.Shutdown();
	hud.imgui.Shutdown();
	for (VkFence &f : hud.fence) {
		if (f != VK_NULL_HANDLE) vkDestroyFence(hud.init.device, f, nullptr);
		f = VK_NULL_HANDLE;
	}
	if (hud.gridFence != VK_NULL_HANDLE) vkDestroyFence(hud.init.device, hud.gridFence, nullptr);
	hud.gridFence = VK_NULL_HANDLE;
	hud.gridCmd = VK_NULL_HANDLE;  // freed with the pool
	if (hud.pool != VK_NULL_HANDLE) vkDestroyCommandPool(hud.init.device, hud.pool, nullptr);
	hud.pool = VK_NULL_HANDLE;
	if (hud.swapchain != XR_NULL_HANDLE) xrDestroySwapchain(hud.swapchain);
	hud.swapchain = XR_NULL_HANDLE;
	hud.ready = false;
}

// The swapchain, the command buffers, ImGui and the view, at hud.w x hud.h.
bool bring_up(Hud &hud)
{
	std::vector<VkImage> images;
	hud.mutableHud = true;
	if (!create_swapchain(hud, images, hud.format, hud.mutableHud) || !create_commands(hud)) {
		LOG_WARN("browser: HUD setup failed; Open goes to the system's file dialog");
		destroy(hud);
		return false;
	}
	hud.imgui.SetMutableHud(hud.mutableHud);
	const float scale = hud.init.ui_scale > 0.0f ? hud.init.ui_scale : 1.0f;
	if (hud.init.touch) {
		// The player's touch setup (its hud_init): metrics for fingers, the UI scale from the
		// density (dpi / 240 keeps the size it was tuned at on a 320 dpi tablet), 2 dp strokes.
		hud.imgui.SetMetricScale(kTouchUiScale);
		if (hud.init.ui_scale > 0.0f) hud.imgui.SetUiScale(hud.init.ui_scale);
		dxr::ui::g_iconStroke = dxr::ui::Dp(2.0f);
	} else {
		// Desktop: the player's desktop metrics (metric scale 1, the desktop type scale) at
		// the window's display scale; strokes a fixed fraction of each glyph's box.
		hud.imgui.SetUiScale(scale);
		dxr::ui::g_iconStroke = 0.0f;
	}
	hud.pxPerDp = hud.init.px_per_dp > 0.0f ? hud.init.px_per_dp
	              : hud.init.touch           ? scale * 1.5f  // density / 240 -> density / 160
	                                         : scale;
	hud.imgui.SetDpScale(hud.pxPerDp);
	if (!hud.imgui.Init(nullptr, hud.init.instance, hud.init.physical_device, hud.init.device, hud.init.queue,
	                    hud.init.queue_family, hud.format, hud.w, hud.h, images, kFramesInFlight)) {
		LOG_WARN("browser: ImGuiLayer init failed; Open goes to the system's file dialog");
		destroy(hud);
		return false;
	}
	if (!hud.browser.Init(hud.init.physical_device, hud.init.device, kFramesInFlight, hud.provider.get(),
	                      hud.init.touch ? SplatBrowser::Look::Touch : SplatBrowser::Look::Desktop)) {
		destroy(hud);
		return false;
	}
	hud.ready = true;
	LOG_INFO("browser: ready (%ux%u HUD, %s)", hud.w, hud.h, hud.init.touch ? "touch" : "desktop");
	return true;
}

// A new window size: a new swapchain at it, the same ImGui context, style and font.
bool resize(Hud &hud, uint32_t w, uint32_t h)
{
	vkDeviceWaitIdle(hud.init.device);
	if (hud.swapchain != XR_NULL_HANDLE) xrDestroySwapchain(hud.swapchain);
	hud.swapchain = XR_NULL_HANDLE;
	hud.w = w;
	hud.h = h;
	std::vector<VkImage> images;
	const bool wanted_mutable = hud.mutableHud;
	bool got_mutable = wanted_mutable;
	VkFormat format = VK_FORMAT_UNDEFINED;
	if (!create_swapchain(hud, images, format, got_mutable) || got_mutable != wanted_mutable ||
	    !hud.imgui.RecreateTarget(format, w, h, images)) {
		LOG_WARN("browser: could not follow the window to %ux%u; the browser is off", w, h);
		return false;
	}
	hud.format = format;
	return true;
}

void apply_desktop_input(Hud &hud)
{
	std::vector<InputEvent> events;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		events.swap(g_input);
	}
	if (events.empty()) return;
	ImGuiIO &io = ImGui::GetIO();
	for (const InputEvent &e : events) {
		switch (e.type) {
		case InputEvent::Move:
			io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
			io.AddMousePosEvent(e.x, e.y);
			break;
		case InputEvent::Button:
			io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
			if (e.button >= 0 && e.button < 3) io.AddMouseButtonEvent(e.button, e.down);
			break;
		case InputEvent::Wheel: io.AddMouseWheelEvent(0.0f, e.y); break;
		case InputEvent::Leave: io.AddMousePosEvent(-FLT_MAX, -FLT_MAX); break;
		case InputEvent::KeyEvent: io.AddKeyEvent(ImKey(e.key), e.down); break;
		}
	}
	(void)hud;
}

// The folders add_folder() was handed: add them to the places, list again, and show the
// last one added once the list arrives. Render thread.
void take_folders(Hud &hud)
{
	std::vector<std::string> paths;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		paths.swap(g_new_folders);
	}
	if (paths.empty() || hud.init.places == nullptr) return;
	int select = -1;
	for (const std::string &path : paths) {
		const size_t before = hud.init.places->Folders().size();
		if (!hud.init.places->AddFolder(path)) {
			LOG_WARN("browser: not added (not a folder, or too many): %s", path.c_str());
			continue;
		}
		// A new folder goes last; one already listed keeps its place (and the view).
		const size_t after = hud.init.places->Folders().size();
		if (after > before) select = kSourceFolder + (int)(after - 1);
	}
	if (select >= 0) hud.browser.SelectTagWhenListed(select);
	hud.provider->Refresh();
}

void push_input(const InputEvent &e)
{
	if (!g_available.load(std::memory_order_relaxed)) return;
	std::lock_guard<std::mutex> lock(g_mutex);
	// Bound the queue: a stalled render thread wants the newest events, not a backlog.
	if (g_input.size() > 256) g_input.erase(g_input.begin());
	g_input.push_back(e);
}

} // namespace

bool
hud_init(const HudInit &init)
{
	if (g_hud != nullptr) return false;
	if (init.session == XR_NULL_HANDLE || init.device == VK_NULL_HANDLE || !init.io) return false;
	auto hud = std::make_unique<Hud>();
	hud->init = init;
	hud->provider = std::make_unique<SplatProvider>(init.io, init.catalog, init.async);
	load_prefs(*hud, !init.state_dir.empty() ? init.state_dir
	                 : init.places != nullptr ? init.places->Dir()
	                                          : std::string());
	if (init.width > 0 && init.height > 0) {
		hud->w = init.width;
		hud->h = init.height;
		if (!bring_up(*hud)) return false;
	}
	g_hud = hud.release();
	g_available.store(true, std::memory_order_relaxed);
	LOG_INFO("browser: available (%s)", init.touch ? "touch" : "desktop");
	return true;
}

void
hud_destroy()
{
	g_available.store(false, std::memory_order_relaxed);
	g_showing.store(false, std::memory_order_relaxed);
	if (g_hud == nullptr) return;
	destroy(*g_hud);
	delete g_hud;
	g_hud = nullptr;
}

bool
available()
{
	return g_available.load(std::memory_order_relaxed);
}

bool
request_show()
{
	if (!g_available.load(std::memory_order_relaxed)) return false;
	g_hide_request.store(false, std::memory_order_relaxed);
	g_show_request.store(true, std::memory_order_relaxed);
	return true;
}

bool
request_back()
{
	if (!g_showing.load(std::memory_order_relaxed) && !g_show_request.load(std::memory_order_relaxed)) {
		return false;
	}
	if (g_places_open.load(std::memory_order_relaxed)) {
		g_places_close.store(true, std::memory_order_relaxed);  // Back closes the places sheet first
		return true;
	}
	g_show_request.store(false, std::memory_order_relaxed);
	g_hide_request.store(true, std::memory_order_relaxed);
	return true;
}

bool
showing()
{
	return g_showing.load(std::memory_order_relaxed) || g_show_request.load(std::memory_order_relaxed);
}

void
push_touch(int action, float fx, float fy)
{
	Hud *hud = g_hud;
	if (hud == nullptr || !hud->ready) return;
	hud->imgui.PushPointer(action, fx * (float)hud->w, fy * (float)hud->h);
}

void
pointer_move(float x, float y)
{
	InputEvent e{InputEvent::Move};
	e.x = x;
	e.y = y;
	push_input(e);
}

void
pointer_button(int button, bool down)
{
	InputEvent e{InputEvent::Button};
	e.button = button;
	e.down = down;
	push_input(e);
}

void
pointer_wheel(float notches)
{
	InputEvent e{InputEvent::Wheel};
	e.y = notches;
	push_input(e);
}

void
pointer_leave()
{
	push_input(InputEvent{InputEvent::Leave});
}

void
key(Key k, bool down)
{
	InputEvent e{InputEvent::KeyEvent};
	e.key = k;
	e.down = down;
	push_input(e);
}

bool
take_pick(std::string &uri)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (!g_picked) return false;
	g_picked = false;
	uri = g_pick;
	return true;
}

bool
take_other_files()
{
	return g_other_files.exchange(false, std::memory_order_relaxed);
}

bool
take_add_folder()
{
	return g_add_folder.exchange(false, std::memory_order_relaxed);
}

void
add_folder(const std::string &path)
{
	// Any thread (Windows runs its folder dialog on the window's thread): the render
	// thread adds it (take_folders) and shows it.
	if (path.empty()) return;
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		g_new_folders.push_back(path);
	}
	request_show();
}

void
note_opened(const std::string &path)
{
	Hud *hud = g_hud;
	if (hud == nullptr || hud->init.places == nullptr) return;
	hud->init.places->NoteOpened(path);
}

void
forget_recent(const std::string &path)
{
	Hud *hud = g_hud;
	if (hud == nullptr || hud->init.places == nullptr) return;
	if (hud->init.places->ForgetRecent(path)) g_relist.store(true, std::memory_order_relaxed);
}

void
show_notice(const std::string &text)
{
	std::lock_guard<std::mutex> lock(g_mutex);
	g_notice = text;
}

void
thumbnails_changed()
{
	g_relist.store(true, std::memory_order_relaxed);
}

void
refresh(int selectTag)
{
	if (selectTag >= 0) g_select_tag.store(selectTag, std::memory_order_relaxed);
	g_relist.store(true, std::memory_order_relaxed);
}

void
disable()
{
	LOG_WARN("browser: the runtime rejected the HUD layer; the browser is off this session");
	g_available.store(false, std::memory_order_relaxed);
	g_showing.store(false, std::memory_order_relaxed);
	g_show_request.store(false, std::memory_order_relaxed);
}

void
report_frame(bool submitted_ok)
{
	Hud *hud = g_hud;
	if (hud == nullptr) return;
	hud->failedFrames = submitted_ok ? 0 : hud->failedFrames + 1;
	if (hud->failedFrames >= 3) {
		hud->failedFrames = 0;
		disable();
	}
}

namespace {

// ── The viewer chrome: the leg's ViewerState as the kit's controls ───────────

dxr::ui::Control MakeControl(const char *id, dxr::ui::Glyph icon, const std::string &label, const std::string &key,
                             int priority, dxr::ui::ControlKind kind = dxr::ui::ControlKind::Button)
{
	dxr::ui::Control c;
	c.id = id;
	c.icon = icon;
	c.label = label;
	c.keyHint = key;
	c.priority = priority;
	c.kind = kind;
	return c;
}

std::vector<dxr::ui::HelpRow> HelpRows(const ViewerState &v)
{
	if (v.touch) {
		return {
		    {"", "Gestures"},
		    {"Drag", "Orbit the splats"},
		    {"Pinch", "Zoom"},
		    {"Double-tap", "Focus on the point you tapped"},
		    {"Long-press", "Reset the view"},
		    {"Tap", "Show the controls"},
		    {"Back", "Close a sheet, then the Library"},
		};
	}
	const std::string ctrl = v.mac_keys ? "Control" : "Ctrl";
	std::vector<dxr::ui::HelpRow> r = {
	    {"", "View"},
	    {"Drag", "Orbit the splats"},
	    {"Scroll", "Zoom"},
	    {"Double-click", "Focus on the splat under the pointer"},
	    {"Space", "Reset the view"},
	    {"M", "Auto-rotate on / off"},
	    {"W A S D  Q E", "Move the virtual display"},
	    {"-  =", "3D depth down / up"},
	};
	if (v.views.size() >= 2) {  // the scene's stored viewpoints
		r.push_back({"PageDown  ]", "Next viewpoint"});
		r.push_back({"PageUp  [", "Previous viewpoint"});
		r.push_back({"Home", "Opening viewpoint"});
	}
	r.push_back({"", "Display"});
	r.push_back({ctrl + "+Shift+3", "2D / 3D"});
	r.push_back({ctrl + "+Shift+2 / 1", "2D / 3D, directly"});
	if (v.mac_keys) r.push_back({"0-4", "Pick a display mode"});
	r.push_back({ctrl + "+T", "See-through background"});
	r.push_back({"F11", "Full screen"});
	r.push_back({"R", "Render quality: Full / Balanced / Performance"});
	r.push_back({"Tab", "Info"});
	if (v.hands_available) r.push_back({"H", "Show / hide the hands"});
	r.push_back({"", "Files"});
	r.push_back({ctrl + "+O", v.library ? "Library" : "Open a scene"});
	r.push_back({"Drop a file", "Open a .ply, .spz or .sog"});
	r.push_back({"F1  ?", "This sheet"});
	return r;
}

dxr::ui::ChromeFrame ViewerFrame(const ViewerState &v, float width, float height, float pxPerDp, double now,
                                 bool have3D)
{
	using namespace dxr::ui;
	ChromeFrame f;
	ChromeSpec &s = f.spec;
	s.width = width;
	s.height = height;
	s.pxPerDp = pxPerDp;
	s.safe = Insets{v.insets[0], v.insets[1], v.insets[2], v.insets[3]};
	s.touch = v.touch;
	s.title = v.title.empty() ? std::string("Splat Viewer") : v.title;
	s.showBack = v.library;
	s.backLabel = "Library";
	const std::string ctrl = v.mac_keys ? "Control" : "Ctrl";

	// Top bar: Open (labelled where it fits), Help.
	Control open = MakeControl("open", Glyph::Open, "Open", ctrl + "+O", 1);
	open.tooltip = v.library ? "Open a scene from your files" : "Open a scene";
	Control help = MakeControl(kHelpId, Glyph::Help, "Help", "F1", 2);
	help.iconOnly = true;
	help.tooltip = v.touch ? "Gestures" : "Keyboard shortcuts";
	s.top = {open, help};

	// Dock: 2D | 3D, auto-rotate, reset, the rig.
	Control mode = ModeSwitchControl(have3D && v.have3D, v.is3D, v.mode_locked, nullptr, ctrl + "+Shift+3");
	mode.busy = v.mode_busy;
	Control rotate = MakeControl("autorotate", Glyph::AutoRotate, "Auto-rotate", "M", 2, ControlKind::Toggle);
	rotate.on = v.auto_rotate && v.auto_rotate_available;
	rotate.enabled = v.auto_rotate_available;
	rotate.tooltip = v.auto_rotate_available ? "" : "No turntable for a photo scene";
	rotate.separatorBefore = true;
	Control reset = MakeControl("reset", Glyph::Reset, "Reset", "Space", 3);
	reset.tooltip = "Reset the view";
	Control rig = MakeControl("rig", Glyph::Rig, "View", "", 5, ControlKind::Menu);
	rig.visible = v.rig_available;
	rig.options = {"Object", "Scene"};
	rig.optionDetails = {"Turn the object", v.roam_rig ? "Walk around in it" : "Look into the photo"};
	rig.selected = v.scene_rig ? 1 : 0;
	rig.value = v.scene_rig ? "Scene" : "Object";
	rig.tooltip = v.scene_rig ? (v.roam_rig ? "Scene: walk around in it" : "Scene: look into the photo") : "Object: turn the object";
	rig.separatorBefore = true;
	// The scene's stored viewpoints (PageUp / PageDown, [ ], Home): value = the view,
	// detail = "2 of 3", one row per view with its rig.
	Control view = MakeControl("viewpoint", Glyph::Camera, "Viewpoint", "PageUp / PageDown", 4, ControlKind::Menu);
	view.visible = v.views.size() >= 2;
	if (view.visible) {
		view.options = v.views;
		view.optionDetails = v.view_rigs;
		view.selected = v.view_current;
		if (v.view_current >= 0 && v.view_current < (int)v.views.size()) view.value = v.views[(size_t)v.view_current];
		view.detail = v.view_detail;
		view.tooltip = "Viewpoint: " + view.value + " (" + v.view_detail + ")";
	}
	s.dock = {mode, rotate, reset, rig, view};

	// More: see-through, 3D depth, focus, render quality, hands, info, help.
	Control see = MakeControl("seethrough", Glyph::SeeThrough, "See-through", ctrl + "+T", 6,
	                          ControlKind::Toggle);
	see.on = v.see_through;
	see.visible = v.see_through_available;
	f.more.push_back(see);
	if (!v.depth.empty()) {
		Control depth = MakeControl("depth", Glyph::None, "3D depth", "-  =", 7, ControlKind::Stepper);
		depth.value = v.depth;
		depth.canDecrease = v.depth_down;
		depth.canIncrease = v.depth_up;
		f.more.push_back(depth);
	}
	if (v.focus_available) {
		Control focus = MakeControl("focus", Glyph::None, "Focus", "", 7, ControlKind::Stepper);
		focus.value = v.focus;
		focus.canDecrease = v.focus_near;
		focus.canIncrease = v.focus_far;
		f.more.push_back(focus);
	}
	if (!v.quality.empty()) {
		// A stepper too: it shows its value, and the sheet stays open while stepping.
		Control quality = MakeControl("quality", Glyph::None, "Render quality", "", 7, ControlKind::Stepper);
		quality.value = v.quality;
		if (!v.quality_detail.empty()) quality.value += " \xC2\xB7 " + v.quality_detail;  // a middle dot
		f.more.push_back(quality);
	}
	if (v.hands_available) {
		Control hands = MakeControl("hands", Glyph::None, "Show hands", "H", 7, ControlKind::Toggle);
		hands.on = v.hands;
		f.more.push_back(hands);
	}
	Control info = MakeControl("info", Glyph::Info, "Info", v.touch ? "" : "Tab", 8, ControlKind::Toggle);
	info.on = v.info;
	f.more.push_back(info);
	Control helpRow = MakeControl(kHelpId, Glyph::Help, "Keyboard shortcuts", "F1", 8);
	if (!v.touch) f.more.push_back(helpRow);
	f.help = HelpRows(v);
	if (v.touch) f.helpTitle = "Gestures";

	f.now = now;
	// In 3D the chrome fades after 4 s idle (never in 2D). DXR_GS_CHROME=pin keeps it up
	// (captures, demos), =hide never draws it.
	static const char *s_chromeEnv = std::getenv("DXR_GS_CHROME");
	const bool pinned = s_chromeEnv != nullptr && (std::strcmp(s_chromeEnv, "pin") == 0 ||
	                                               std::strcmp(s_chromeEnv, "help") == 0 ||
	                                               std::strcmp(s_chromeEnv, "more") == 0);
	const bool hidden = s_chromeEnv != nullptr && std::strcmp(s_chromeEnv, "hide") == 0;
	f.canAutoHide = v.is3D && !pinned;
	f.visible = v.visible && !hidden;

	// See-through: no chrome at all (the window is the splats alone); Ctrl+T or the app's
	// own path brings it back.
	if (v.see_through) f.visible = false;

	f.info = v.info_lines;  // the leg clears them with the panel off (a transient hint may remain)
	if (!f.info.empty() && v.views.size() >= 2 && v.view_current >= 0 && v.view_current < (int)v.views.size())
		f.info.push_back("Viewpoint: " + v.views[(size_t)v.view_current] + " (" + v.view_detail + "), " +
		                 v.view_rig_now);
	f.toast = v.toast;
	f.toastAlpha = v.toast_alpha;
	return f;
}

// The setting chip (dxr_ui/chip.h), derived from the ViewerState itself: whatever changed
// a setting -- a key, a gesture, a dock press, an agent tool -- the leg's next state shows
// it, so every leg gets the same chips with no per-shortcut wiring. Only "View reset" has
// no state to diff (chrome_note_reset()).
struct ChipBaseline {
	bool valid = false;
	std::string title;
	bool is3D = false, autoRotate = false, seeThrough = false, sceneRig = false, hands = false;
	std::string depth, focus, quality;
	int view = -1;
	bool noteOwed = false;  // the new scene's note about a 3D depth that is not 100 %
	double quietUntil = 0.0;
};
ChipBaseline g_chipBase;

void UpdateChip(Hud &hud, const ViewerState &v)
{
	using dxr::ui::Glyph;
	const std::string dot = " \xC2\xB7 ";  // a middle dot
	hud.chrome.SetReducedMotion(g_reduced_motion.load(std::memory_order_relaxed));
	ChipBaseline &b = g_chipBase;
	const double now = now_s();
	const bool reset = g_chrome_reset.exchange(false, std::memory_order_relaxed);
	// A new scene (or the first frame) is a new baseline, not a change -- and the second
	// after it is quiet (a scene's own rig and turntable, a start-up 3D switch).
	if (!b.valid || b.title != v.title) {
		b = ChipBaseline{};
		b.valid = true;
		b.title = v.title;
		b.is3D = v.is3D;
		b.autoRotate = v.auto_rotate;
		b.seeThrough = v.see_through;
		b.sceneRig = v.scene_rig;
		b.hands = v.hands;
		b.depth = v.depth;
		b.focus = v.focus;
		b.quality = v.quality;
		b.view = v.view_current;
		b.noteOwed = !v.title.empty();
		b.quietUntil = now + 1.0;
		return;
	}
	Glyph icon = Glyph::None;
	std::string text;
	auto chip = [&](Glyph g, const std::string &t) {
		icon = g;
		text = t;
	};
	const bool quiet = now < b.quietUntil;
	if (v.see_through != b.seeThrough) {
		// Transparent: no UI at all, so nothing on the way in; a chip only once back
		// on the opaque side.
		if (v.see_through) hud.chrome.ClearChip();
		else chip(Glyph::Window, "Transparent off");
	}
	if (v.is3D != b.is3D && !v.mode_busy) chip(Glyph::Rig, v.is3D ? "3D on" : "3D off");
	if (v.auto_rotate != b.autoRotate && v.auto_rotate_available)
		chip(Glyph::AutoRotate, v.auto_rotate ? "Auto-rotate on" : "Auto-rotate off");
	if (v.scene_rig != b.sceneRig) chip(Glyph::Rig, std::string("View") + dot + (v.scene_rig ? "Scene" : "Object"));
	// Each rig has its own value: a switch between them shows another one, not a change.
	const bool sameRig = v.scene_rig == b.sceneRig;
	if (sameRig && v.depth != b.depth && !v.depth.empty()) chip(Glyph::None, "3D depth" + dot + v.depth);
	if (sameRig && v.focus != b.focus && v.focus_available) chip(Glyph::None, "Focus" + dot + v.focus);
	if (v.quality != b.quality && !v.quality.empty()) chip(Glyph::None, "Render quality" + dot + v.quality);
	if (v.hands != b.hands && v.hands_available) chip(Glyph::None, v.hands ? "Hands shown" : "Hands hidden");
	if (v.view_current != b.view && v.views.size() >= 2 && v.view_current >= 0 &&
	    v.view_current < (int)v.views.size())
		chip(Glyph::Camera, "Viewpoint" + dot + v.views[(size_t)v.view_current]);
	if (reset) chip(Glyph::Reset, "View reset");
	// The depth is remembered: a scene that opens below 100 % says so once it is on screen
	// in 3D, or a shared device looks as if its 3D were weak.
	if (b.noteOwed && text.empty() && !quiet && v.is3D && !v.mode_busy && v.loading <= 0.0f && !v.see_through) {
		b.noteOwed = false;
		if (!v.depth.empty() && v.depth != "100%") chip(Glyph::None, "3D depth" + dot + v.depth);
	}
	if (!text.empty() && !v.see_through && (!quiet || reset)) {
		b.noteOwed = false;
		hud.chrome.ShowChip(icon, text);
	}
	if (!v.mode_busy) b.is3D = v.is3D;
	b.autoRotate = v.auto_rotate;
	b.seeThrough = v.see_through;
	b.sceneRig = v.scene_rig;
	b.hands = v.hands;
	b.depth = v.depth;
	b.focus = v.focus;
	b.quality = v.quality;
	b.view = v.view_current;
}

// The wait animation while a scene loads: a ring of dots with a bright head running round
// it and "Loading" under it, on the kit's glass so it reads over any backdrop. Drawn in the
// HUD like the rest of the chrome, so it sits on the glass plane. Behind an open sheet.
void DrawLoading(const Hud &hud, float alpha)
{
	using namespace dxr::ui;
	const Theme &t = DefaultTheme();
	auto col = [](const Color &c, float a) { return ImGui::GetColorU32(ImVec4(c.r, c.g, c.b, c.a * a)); };
	const float dp = hud.pxPerDp > 0.0f ? hud.pxPerDp : 1.0f;
	ImDrawList *dl = ImGui::GetBackgroundDrawList();
	ImFont *font = KitFont(KitText::Label);
	const float px = font != nullptr ? font->FontSize : ImGui::GetFontSize();
	if (font == nullptr) font = ImGui::GetFont();
	const char *text = "Loading";
	const ImVec2 ts = font->CalcTextSizeA(px, FLT_MAX, 0.0f, text);

	const float ring = 18.0f * dp, dot = 3.0f * dp, pad = 20.0f * dp, gap = 14.0f * dp;
	const float w = std::fmax(2.0f * (ring + dot), ts.x) + 2.0f * pad;
	const float h = 2.0f * (ring + dot) + gap + px + 2.0f * pad;
	const float x0 = std::round(((float)hud.w - w) * 0.5f), y0 = std::round(((float)hud.h - h) * 0.5f);
	const ImVec2 tl(x0, y0), br(x0 + w, y0 + h);
	dl->AddRectFilled(tl, br, col(t.glass, alpha), t.radiusDock * dp);
	dl->AddRect(tl, br, col(t.glassStroke, alpha), t.radiusDock * dp, 0, std::fmax(1.0f, std::round(dp)));

	const bool still = g_reduced_motion.load(std::memory_order_relaxed);
	const double now = now_s();
	const float cx = x0 + w * 0.5f, cy = y0 + pad + ring + dot;
	for (int i = 0; i < kGsLoadDots; ++i) {
		const float a = 6.2831853f * (float)i / (float)kGsLoadDots;  // clockwise from the top
		dl->AddCircleFilled(ImVec2(cx + ring * std::sin(a), cy - ring * std::cos(a)), dot,
		                    col(t.text, alpha * GsLoadDotAlpha(i, kGsLoadDots, now, still)));
	}
	dl->AddText(font, px, ImVec2(std::round(cx - ts.x * 0.5f), std::round(y0 + h - pad - px)), col(t.text, alpha), text);
}

void MapPresses(const std::vector<dxr::ui::Press> &in, std::vector<ViewerPress> &out)
{
	for (const dxr::ui::Press &p : in) {
		const std::string &id = p.id;
		if (id == dxr::ui::kBackId) out.push_back({ViewerAction::Back});
		else if (id == "open") out.push_back({ViewerAction::Open});
		else if (id == dxr::ui::kModeSwitchId) {
			const dxr::ui::ModeRequest r = dxr::ui::ModeRequestFor(p);
			if (r == dxr::ui::ModeRequest::To2D) out.push_back({ViewerAction::Mode2D});
			if (r == dxr::ui::ModeRequest::To3D) out.push_back({ViewerAction::Mode3D});
		} else if (id == "autorotate") out.push_back({ViewerAction::AutoRotate});
		else if (id == "reset") out.push_back({ViewerAction::Reset});
		else if (id == "rig") out.push_back({ViewerAction::Rig, p.option});
		else if (id == "seethrough") out.push_back({ViewerAction::SeeThrough});
		else if (id == "depth") out.push_back({p.option < 0 ? ViewerAction::DepthDown : ViewerAction::DepthUp});
		else if (id == "focus") out.push_back({p.option < 0 ? ViewerAction::FocusNear : ViewerAction::FocusFar});
		else if (id == "quality") out.push_back({p.option < 0 ? ViewerAction::QualityPrev : ViewerAction::QualityNext});
		else if (id == "hands") out.push_back({ViewerAction::Hands});
		else if (id == "info") out.push_back({ViewerAction::Info});
		else if (id == "viewpoint" && p.option >= 0) out.push_back({ViewerAction::Viewpoint, p.option});
		// kHelpId: the kit opens its sheet itself.
	}
}

} // namespace

bool
render(XrCompositionLayerWindowSpaceDXR *layer, uint32_t width, uint32_t height, float ui_scale)
{
	return render(layer, width, height, ui_scale, nullptr, nullptr);
}

bool
render(XrCompositionLayerWindowSpaceDXR *layer, uint32_t width, uint32_t height, float ui_scale,
       const ViewerState *viewer, std::vector<ViewerPress> *presses)
{
	if (presses != nullptr) presses->clear();
	Hud *hud = g_hud;
	if (hud == nullptr || hud->failed || !g_available.load(std::memory_order_relaxed)) {
		g_chrome_live.store(false, std::memory_order_relaxed);
		return false;
	}
	if (g_hide_request.exchange(false, std::memory_order_relaxed)) {
		g_showing.store(false, std::memory_order_relaxed);
		g_places_open.store(false, std::memory_order_relaxed);
	}
	const bool show = g_show_request.exchange(false, std::memory_order_relaxed);
	const bool page = g_showing.load(std::memory_order_relaxed) || show;
	if (!page && (viewer == nullptr || (!viewer->visible && viewer->loading <= 0.0f))) {
		// Nothing to draw: drop what arrived, so an old click cannot fire on the next show.
		std::lock_guard<std::mutex> lock(g_mutex);
		g_input.clear();
		g_chrome_live.store(false, std::memory_order_relaxed);
		return false;
	}

	// Desktop: make the HUD on the first show, and follow the window.
	if (width > 0 && height > 0) {
		if (!hud->ready) {
			hud->w = width;
			hud->h = height;
			if (ui_scale > 0.0f) hud->init.ui_scale = ui_scale;
			if (!bring_up(*hud)) {
				hud->failed = true;
				disable();
				return false;
			}
		} else if (width != hud->w || height != hud->h) {
			if (!resize(*hud, width, height)) {
				hud->failed = true;
				disable();
				return false;
			}
		}
		if (ui_scale > 0.0f && !hud->init.touch && ui_scale != dxr::ui::g_uiScale) {
			hud->imgui.SetUiScale(ui_scale);  // the window moved to a display with another scale
			if (hud->init.px_per_dp <= 0.0f) {
				hud->pxPerDp = ui_scale;
				hud->imgui.SetDpScale(ui_scale);
			}
		}
	}
	if (!hud->ready) return false;

	if (show && !g_showing.load(std::memory_order_relaxed)) {
		g_relist.store(false, std::memory_order_relaxed);  // Reset lists anyway
		hud->browser.Reset();
		hud->gridDrawn = false;  // the page starts opaque; see-through once the grid is drawn
		g_showing.store(true, std::memory_order_relaxed);
	}
	if (page) take_folders(*hud);  // after Reset, so the folder it selects survives the show
	// A thumbnail was written (or the places changed) while the page shows: list again, in
	// place (no scroll reset); a new picture is a new item id, so it loads.
	if (page && g_relist.exchange(false, std::memory_order_relaxed)) {
		const int tag = g_select_tag.exchange(-1, std::memory_order_relaxed);
		if (tag >= 0) hud->browser.SelectTagWhenListed(tag);
		hud->provider->Refresh();
	}
	if (page && g_places_close.exchange(false, std::memory_order_relaxed)) hud->browser.ClosePlaces();
	if (page) {
		std::string notice;
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			notice.swap(g_notice);
		}
		if (!notice.empty()) hud->browser.ShowNotice(notice);
	}

	const uint32_t f = hud->frame;
	hud->frame = (hud->frame + 1) % kFramesInFlight;
	vkWaitForFences(hud->init.device, 1, &hud->fence[f], VK_TRUE, UINT64_MAX);

	uint32_t index = 0;
	XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
	if (xrAcquireSwapchainImage(hud->swapchain, &acq, &index) != XR_SUCCESS) return false;
	XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
	wait.timeout = XR_INFINITE_DURATION;
	if (xrWaitSwapchainImage(hud->swapchain, &wait) != XR_SUCCESS) {
		XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
		xrReleaseSwapchainImage(hud->swapchain, &rel);
		return false;
	}

	if (!hud->init.touch) apply_desktop_input(*hud);
	hud->imgui.BeginFrame((float)hud->w, (float)hud->h, 0.0f, 0.0f, 1.0f, 1.0f);
	const bool have3D = g_mode3d_available.load(std::memory_order_relaxed);
	SplatBrowser::Action action = SplatBrowser::Action::None;
	bool drew = true;  // false: the chrome drew nothing (hidden, see-through) -- no layer
	if (page) {
		// The 3D grid: the switch shows when the panel has a 3D mode; the page lets the grid
		// through only where the last projection pass drew it (never a hole onto nothing).
		hud->browser.SetGrid3D(have3D, have3D && g_grid3d.load(std::memory_order_relaxed), hud->gridDrawn);
		hud->gridDrawn = false;
		action = hud->browser.Build((float)hud->w, (float)hud->h, now_s());
		g_places_open.store(hud->browser.PlacesOpen(), std::memory_order_relaxed);
		hud->built = true;
		// The chrome is off while the page shows: no sheet left open, no hit rects.
		dxr::ui::ChromeFrame off;
		off.visible = false;
		hud->chrome.Build(off);
		g_chrome_live.store(false, std::memory_order_relaxed);
	} else {
		if (g_chrome_escape.exchange(false, std::memory_order_relaxed)) hud->chrome.Escape();
		if (g_chrome_help.exchange(false, std::memory_order_relaxed)) hud->chrome.ShowHelp(!hud->chrome.HelpOpen());
		// DXR_GS_CHROME=help|more opens that sheet once the bars are laid out
		// (captures: a sheet cannot be clicked open from a script).
		static int s_sheetFrames = 0;
		if (++s_sheetFrames == 30) {
			static const char *s_sheetEnv = std::getenv("DXR_GS_CHROME");
			if (s_sheetEnv != nullptr && std::strcmp(s_sheetEnv, "help") == 0) hud->chrome.ShowHelp(true);
			if (s_sheetEnv != nullptr && std::strcmp(s_sheetEnv, "more") == 0) hud->chrome.ShowMore(true);
		}
		UpdateChip(*hud, *viewer);
		const dxr::ui::ChromeFrame frame = ViewerFrame(*viewer, (float)hud->w, (float)hud->h, hud->pxPerDp, now_s(), have3D);
		const dxr::ui::ChromeResult res = hud->chrome.Build(frame);
		if (presses != nullptr) MapPresses(res.presses, *presses);
		g_chrome_live.store(true, std::memory_order_relaxed);
		drew = res.drew;
		if (viewer->loading > 0.0f) {
			DrawLoading(*hud, viewer->loading);
			drew = true;
		}
	}

	VkCommandBuffer cmd = hud->cmd[f];
	vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cmd, &bi);
	if (page) hud->browser.RecordUploads(cmd);
	hud->imgui.RenderToHud(index, cmd);
	vkEndCommandBuffer(cmd);
	vkResetFences(hud->init.device, 1, &hud->fence[f]);
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	si.commandBufferCount = 1;
	si.pCommandBuffers = &cmd;
	const VkResult vr = vkQueueSubmit(hud->init.queue, 1, &si, hud->fence[f]);

	XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
	xrReleaseSwapchainImage(hud->swapchain, &rel);
	if (vr != VK_SUCCESS) {
		LOG_ERROR("browser: vkQueueSubmit failed (%d)", (int)vr);
		return false;
	}

	switch (action) {
	case SplatBrowser::Action::Picked: {
		std::string uri;
		if (hud->provider->TakePick(uri)) {
			std::lock_guard<std::mutex> lock(g_mutex);
			g_pick = uri;
			g_picked = true;
			LOG_INFO("browser: picked %s", uri.c_str());
		}
		g_hide_request.store(true, std::memory_order_relaxed);
		break;
	}
	case SplatBrowser::Action::OtherFiles:
		LOG_INFO("browser: other files (the system dialog)");
		g_other_files.store(true, std::memory_order_relaxed);
		g_hide_request.store(true, std::memory_order_relaxed);
		break;
	case SplatBrowser::Action::AddFolder:
		// The page stays up behind the folder dialog; add_folder() shows the new place.
		g_add_folder.store(true, std::memory_order_relaxed);
		break;
	case SplatBrowser::Action::RemoveFolder:
		if (hud->init.places != nullptr && hud->browser.RemovedFolder() >= 0) {
			hud->init.places->RemoveFolder((size_t)hud->browser.RemovedFolder());
			hud->provider->Refresh();
		} else if (hud->init.remove_folder && hud->browser.RemovedFolder() >= 0) {
			hud->init.remove_folder((size_t)hud->browser.RemovedFolder());  // Android: the leg forgets it
			hud->provider->Refresh();
		}
		break;
	case SplatBrowser::Action::Close: g_hide_request.store(true, std::memory_order_relaxed); break;
	case SplatBrowser::Action::Toggle3D: {
		const bool on = !g_grid3d.load(std::memory_order_relaxed);
		g_grid3d.store(on, std::memory_order_relaxed);  // the mode borrow follows (update_mode_borrow)
		hud->prefs.grid3D = on;
		save_prefs(*hud);
		LOG_INFO("browser: 3D grid %s", on ? "on" : "off");
		break;
	}
	case SplatBrowser::Action::None: break;
	}

	// Nothing drawn (see-through, or the chrome faded out): submit no layer at all, so not
	// even a cleared one sits over the splats. The image was still cleared above.
	if (!drew) return false;

	*layer = {};
	layer->type = (XrStructureType)XR_TYPE_COMPOSITION_LAYER_WINDOW_SPACE_DXR;
	layer->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
	layer->subImage.swapchain = hud->swapchain;
	layer->subImage.imageRect.offset = {0, 0};
	layer->subImage.imageRect.extent = {(int32_t)hud->w, (int32_t)hud->h};
	layer->subImage.imageArrayIndex = 0;
	layer->x = 0.0f;
	layer->y = 0.0f;
	layer->width = 1.0f;
	layer->height = 1.0f;
	layer->disparity = 0.0f;
	return true;
}

bool
chrome_hit(float x, float y)
{
	Hud *hud = g_hud;
	if (hud == nullptr || !g_chrome_live.load(std::memory_order_relaxed)) return false;
	return hud->chrome.Hit(x, y);
}

std::vector<std::array<float, 4>>
chrome_rects()
{
	std::vector<std::array<float, 4>> out;
	Hud *hud = g_hud;
	if (hud == nullptr || !g_chrome_live.load(std::memory_order_relaxed)) return out;
	for (const dxr::ui::Rect &r : hud->chrome.HitRects()) out.push_back({r.x, r.y, r.w, r.h});
	return out;
}

void
chrome_note_reset()
{
	g_chrome_reset.store(true, std::memory_order_relaxed);
}

void
chrome_reduced_motion(bool reduced)
{
	g_reduced_motion.store(reduced, std::memory_order_relaxed);
}

bool
reduced_motion()
{
	return g_reduced_motion.load(std::memory_order_relaxed);
}

bool
chrome_content_area(float width, float height, float px_per_dp, const float insets[4], bool touch,
                    bool chrome_shown, float out[4])
{
	out[0] = 0.0f, out[1] = 0.0f, out[2] = 1.0f, out[3] = 1.0f;
	if (!chrome_shown || !(width > 0.0f) || !(height > 0.0f)) return false;
	static const char *s_chromeEnv = std::getenv("DXR_GS_CHROME");
	if (s_chromeEnv != nullptr && std::strcmp(s_chromeEnv, "hide") == 0) return false;
	ViewerState v;
	v.touch = touch;
	v.have3D = true;
	if (insets != nullptr)
		for (int i = 0; i < 4; ++i) v.insets[i] = insets[i];
	const dxr::ui::ChromeFrame f = ViewerFrame(v, width, height, px_per_dp > 0.0f ? px_per_dp : 1.0f, 0.0, true);
	const dxr::ui::ChromeLayout L = dxr::ui::LayoutChrome(f.spec);
	const dxr::ui::Rect c = L.ContentArea();
	if (!(c.w > 1.0f) || !(c.h > 1.0f)) return false;
	out[0] = c.x / width;
	out[1] = c.y / height;
	out[2] = c.Right() / width;
	out[3] = c.Bottom() / height;
	return true;
}

void
chrome_poke()
{
	Hud *hud = g_hud;
	if (hud != nullptr) hud->chrome.Poke(now_s());
}

bool
chrome_escape()
{
	Hud *hud = g_hud;
	if (hud == nullptr || !g_chrome_live.load(std::memory_order_relaxed) || !hud->chrome.SheetOpen()) return false;
	g_chrome_escape.store(true, std::memory_order_relaxed);
	return true;
}

void
chrome_toggle_help()
{
	g_chrome_help.store(true, std::memory_order_relaxed);
}

bool
render_grid_3d(VkImage image, VkFormat format, uint32_t atlas_width, uint32_t atlas_height, uint32_t render_width,
               uint32_t render_height, uint32_t tile_columns, uint32_t view_count)
{
	Hud *hud = g_hud;
	if (hud == nullptr || !hud->ready || !hud->built) return false;
	hud->built = false;  // one pass per laid-out page
	if (!g_showing.load(std::memory_order_relaxed) || image == VK_NULL_HANDLE) return false;
	const dxr::browser::Grid3DFrame &frame = hud->browser.Frame3D();
	if (!frame.active) return false;
	if (hud->gridFormat != format) {
		if (hud->gridFailed) return false;
		vkDeviceWaitIdle(hud->init.device);
		hud->grid.cleanup();
		hud->gridFormat = VK_FORMAT_UNDEFINED;
		if (!hud->grid.init(hud->init.physical_device, hud->init.device, format, kFramesInFlight)) {
			LOG_WARN("browser: the 3D grid is off this session (its pass could not be made)");
			hud->grid.cleanup();
			hud->gridFailed = true;
			return false;
		}
		hud->gridFormat = format;
	}
	vkWaitForFences(hud->init.device, 1, &hud->gridFence, VK_TRUE, UINT64_MAX);
	VkCommandBuffer cmd = hud->gridCmd;
	vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(cmd, &bi);
	const bool drew = hud->grid.draw(cmd, image, atlas_width, atlas_height, render_width, render_height, tile_columns,
	                                 view_count, frame);
	vkEndCommandBuffer(cmd);
	if (!drew) return false;  // nothing recorded: the caller renders as usual
	vkResetFences(hud->init.device, 1, &hud->gridFence);
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	si.commandBufferCount = 1;
	si.pCommandBuffers = &cmd;
	if (vkQueueSubmit(hud->init.queue, 1, &si, hud->gridFence) != VK_SUCCESS) {
		LOG_ERROR("browser: 3D grid submit failed");
		return false;
	}
	// Done before the caller releases the image (the splat renderer waits the same way).
	vkWaitForFences(hud->init.device, 1, &hud->gridFence, VK_TRUE, UINT64_MAX);
	hud->gridDrawn = true;
	return true;
}

void
update_mode_borrow(uint32_t active, int32_t flat, int32_t mode3d, const std::function<void(uint32_t mode)> &request)
{
	g_mode3d_available.store(mode3d >= 0, std::memory_order_relaxed);
	int32_t ask = -1;
	if (showing()) {
		// The page shows flat (the 2D mode) unless its 3D grid is on: then the 3D mode.
		const int32_t want = dxr::browser::BrowserMode(g_grid3d.load(std::memory_order_relaxed), flat, mode3d);
		const bool first = !g_borrow.Borrowing();
		ask = g_borrow.Borrow(want, (int32_t)active);
		if (first && want >= 0) LOG_INFO("browser: borrowing mode %d (was %u)", want, active);
	} else if (g_borrow.Borrowing()) {
		ask = g_borrow.Return((int32_t)active);
		if (ask >= 0) LOG_INFO("browser: handing back mode %d", ask);
	}
	if (ask >= 0 && request) request((uint32_t)ask);
}

} // namespace gsbrowser
