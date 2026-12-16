// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// SplatBrowser: the in-app Library's view, in two looks over one content provider.
// The generic parts come from displayxr-common's shared content browser,
// displayxr::browser (Library, GridView = layout + scroll + hit testing, ThumbnailFeeder
// = the thumbnail slots); what draws them is the media player's, copied under
// from_mediaplayer/ (ThumbnailAtlas, Icons, UiText) and Dear ImGui.
//
// Touch (Android): a trimmed copy of the player's touch grid (src/browser/MediaBrowser.cpp
// in displayxr-demo-mediaplayer): an opaque full-window page, a top bar with Back and the
// source's name, square tiles that scroll and fling under a finger, "Other files..." for
// the system picker.
//
// Desktop (Windows, macOS, Linux): the player's mouse-and-keyboard look
// (src/browser/MediaBrowserDesktop.cpp, its #252) cut down to what a splat viewer needs: a
// header with Back, the place's name and "Other files...", a sidebar of places (Samples,
// Recent, the user's folders, "Add folder..."), tiles with a caption under the picture,
// hover and press highlights, the wheel to scroll, a click to open, and Esc to go back.
//
// Both: the plain scene glyph on a tile with no thumbnail.
//
// The 3D grid (both looks): when the panel has a 3D mode, a "2D | 3D" switch sits in the
// top bar, left of "Other files...". In 3D the tiles whose thumbnail is a view pair are not
// drawn here: Frame3D() lists them (each view's picture, its rect) for the projection layer
// under the page, which draws the first picture into the first view and the second into the
// others (dxr::browser::Grid3DFrame, Grid3DRenderer). The page is see-through over the grid
// band there, and the projection clears to the page's own colour, so the tiles sit in it.
// Everything else (bars, captions, badges, highlights) stays on the page, on the display
// plane. The pairs are authored for the panel (rendered through the viewer's own rig), so no tile is
// shifted (dxr::browser::AuthoredDepth()). No licence footer: the browser shows whatever is on disk, so the bundled
// samples' attribution lives in NOTICE and the README.
//
// Render thread only, between ImGuiLayer::BeginFrame and ImGuiLayer::RenderToHud.
#pragma once

#include "dxr_browser/grid_3d.h"
#include "dxr_browser/grid_view.h"
#include "dxr_browser/library.h"
#include "dxr_browser/thumbnail_cache.h"
#include "dxr_browser/thumbnail_feeder.h"
#include "browser/ThumbnailAtlas.h"

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace gsbrowser {

class SplatProvider;

class SplatBrowser {
public:
	enum class Look { Touch, Desktop };
	// Toggle3D: the user flipped the "2D | 3D" switch (the HUD keeps the state).
	enum class Action { None, Close, OtherFiles, Picked, AddFolder, RemoveFolder, Toggle3D };

	// After ImGuiLayer::Init (the atlas registers its pages as ImGui textures).
	bool Init(VkPhysicalDevice physicalDevice, VkDevice device, uint32_t framesInFlight,
	          SplatProvider *provider, Look look);
	void Shutdown();

	// The browser is about to show: back to the top, and re-read the sources.
	void Reset();

	// Lay out and draw one frame at `hudW` x `hudH` HUD pixels, reading the pointer and
	// the keys from ImGui's io. `now` in seconds. Returns what the user asked for this
	// frame; on Picked, the provider's TakePick() names the scene; on RemoveFolder,
	// RemovedFolder() names the folder's index.
	Action Build(float hudW, float hudH, double now);

	// Record this frame's thumbnail uploads into `cmd`, before ImGuiLayer::RenderToHud.
	void RecordUploads(VkCommandBuffer cmd) { atlas_.RecordUploads(cmd); }

	// After Action::RemoveFolder: the index of the folder to forget (desktop_places.h).
	int RemovedFolder() const { return removedFolder_; }
	// Show the source whose Source::tag is `tag` once the next list arrives (a folder just added).
	void SelectTagWhenListed(int tag) { selectTag_ = tag; }
	//! Touch: the places sheet under the title (Back closes it before the Library).
	bool PlacesOpen() const { return placesOpen_; }
	void ClosePlaces() { placesOpen_ = false; }

	// Before Build: `available` shows the "2D | 3D" switch (the panel has a 3D mode); `on`
	// is its state, and makes Build() list the pair tiles in Frame3D(); `seeThrough` leaves
	// those tiles' pictures, and the grid band's background, off the page (the projection
	// layer drew the grid last frame, so it is there to be seen).
	void SetGrid3D(bool available, bool on, bool seeThrough)
	{
		toggleShown_ = available;
		grid3D_ = on;
		seeThrough_ = on && seeThrough;
	}
	// The last Build()'s 3D grid; active only when SetGrid3D's `on` was.
	const dxr::browser::Grid3DFrame &Frame3D() const { return frame3D_; }
	// A short message over the page (e.g. "Could not open x.ply"), for `seconds` from the
	// next Build(). A newer one replaces it.
	void ShowNotice(const std::string &text, double seconds = 3.5)
	{
		notice_ = text;
		noticeFor_ = seconds;
		noticeUntil_ = -1.0;
	}

private:
	enum class Target { None, Grid, Back, OtherFiles, Show2D, Show3D, Title, Sheet };

	void TakeList();
	void Query();
	Action BuildTouch(float hudW, float hudH, double now);
	Action BuildDesktop(float hudW, float hudH, double now);
	// Thumbnails for the visible tiles, then the tile at a, b: picture or glyph, badge.
	void PumpThumbnails(size_t uploads);
	// The second views of the pairs on screen, into the atlas's second half (3D only).
	void PumpSecondViews();
	// Starts this frame's Frame3D(): the grid band (UI px) and the fade.
	void BeginFrame3D(float hudW, float hudH, float x0, float y0, float x1, float y1, float fade);
	// In 3D: the tile at a, b goes to Frame3D() if its thumbnail is uploaded. True: it did.
	bool AddPairTile(const dxr::browser::Item &item, float ax, float ay, float bx, float by);
	// `pictureOnPage`: false leaves the picture (and the tile's fill) to the projection layer.
	void DrawTilePicture(ImDrawList *dl, const dxr::browser::Item &item, float ax, float ay, float bx,
	                     float by, float rounding, bool desktop, bool pictureOnPage = true);

	SplatProvider *provider_ = nullptr;
	Look look_ = Look::Touch;
	dxr::browser::Library library_;
	dxr::browser::GridView grid_;
	dxr::browser::ThumbnailFeeder feeder_;
	mp::browser::ThumbnailAtlas atlas_;  // slots [0, slots_) the feeder's, [slots_, 2 slots_) second views
	int slots_ = 0;
	dxr::browser::ThumbnailCache second_;                                 // second views' slots, offset slots_
	std::unordered_map<int64_t, dxr::browser::Thumbnail> secondData_;  // decoded second views, by item id
	bool toggleShown_ = false;
	bool grid3D_ = false;
	bool seeThrough_ = false;
	dxr::browser::Grid3DFrame frame3D_;
	size_t source_ = 0;          // index into library_.Sources()
	std::vector<size_t> shown_;  // the source's items, in order (indices into the library)
	std::vector<dxr::browser::VisibleTile> tiles_;
	bool wasDown_ = false;
	Target pressed_ = Target::None;
	bool havePressTile_ = false;  // desktop: the tile a press started on
	size_t pressTile_ = 0;
	int removedFolder_ = -1;
	int selectTag_ = -1;
	// Touch: the places sheet (the title's menu: each source, a folder's remove button,
	// "Add folder..."), and the row a press went down on (-1: none; `pressedRemove_`: on
	// that row's remove button).
	bool placesOpen_ = false;
	int pressedRow_ = -1;
	bool pressedRemove_ = false;
	float sidebarScroll_ = 0.0f;
	std::string notice_;        // ShowNotice()'s text ("" = none)
	double noticeFor_ = 0.0;    // its duration, started by the next Build()
	double noticeUntil_ = -1.0; // when it goes (-1: not started)
	void DrawNotice(float hudW, float hudH, double now);
	bool listed_ = false;  // a list has arrived since Reset()
	bool ready_ = false;
};

} // namespace gsbrowser
