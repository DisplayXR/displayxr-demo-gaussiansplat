// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "splat_browser.h"

#include "desktop_places.h"  // the Source::tag values
#include "splat_provider.h"

#include "Log.h"
#include "dxr_ui/icons.h"
#include "dxr_ui/style.h"
#include "dxr_ui/ui_scale.h"
#include "dxr_ui/text.h"

#include "imgui.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace gsbrowser {

namespace {

using dxr::ui::DeskText;
using dxr::ui::Dp;
using dxr::ui::Glyph;
using dxr::ui::Px;
using dxr::ui::TextStyle;

constexpr int kSlots = 16;           // thumbnails kept in the atlas (touch)
constexpr int kDeskSlots = 48;       // ... and on desktop, where more tiles fit
constexpr uint32_t kTile = 512;      // the committed thumbnails' edge, px
constexpr size_t kUploadsPerFrame = 4;
constexpr float kMaxTileDp = 280.0f;  // a few big tiles read better than a row of small ones
constexpr float kFade3D = 3.0f;       // dp / design px: the 3D tiles' border, faded to the page

// The player's browser palette (MediaBrowser.cpp), opaque page.
const ImU32 kPage = IM_COL32(13, 15, 20, 255);
const ImU32 kTileBg = IM_COL32(41, 44, 51, 255);
const ImU32 kPressed = IM_COL32(255, 255, 255, 40);
const ImU32 kText = IM_COL32(235, 240, 247, 255);
const ImU32 kDim = IM_COL32(150, 158, 170, 255);
const ImU32 kPill = IM_COL32(255, 255, 255, 20);
const ImU32 kPillPressed = IM_COL32(51, 166, 255, 90);

// The player's desktop palette (MediaBrowserDesktop.cpp).
const ImU32 kPanel = IM_COL32(23, 26, 33, 255);
const ImU32 kSurface = IM_COL32(28, 32, 41, 255);
const ImU32 kHoverFill = IM_COL32(255, 255, 255, 15);
const ImU32 kPressFill = IM_COL32(255, 255, 255, 26);
const ImU32 kLine = IM_COL32(255, 255, 255, 20);
const ImU32 kTextDim = IM_COL32(170, 176, 186, 255);
const ImU32 kTextFaint = IM_COL32(110, 117, 129, 255);
const ImU32 kAccent = IM_COL32(51, 166, 255, 255);
const ImU32 kAccentWeak = IM_COL32(51, 166, 255, 41);

struct FontScope {
	explicit FontScope(TextStyle style) { ImGui::PushFont(dxr::ui::StyleFont(style)); }
	~FontScope() { ImGui::PopFont(); }
	FontScope(const FontScope &) = delete;
	FontScope &operator=(const FontScope &) = delete;
};

// A desktop type size while it lives (the UI font where the scale is not built).
struct DeskFont {
	explicit DeskFont(DeskText style) { ImGui::PushFont(dxr::ui::DeskFont(style)); }
	~DeskFont() { ImGui::PopFont(); }
	DeskFont(const DeskFont &) = delete;
	DeskFont &operator=(const DeskFont &) = delete;
};

float Round(float v) { return std::floor(v + 0.5f); }

bool Inside(float x, float y, ImVec2 a, ImVec2 b) { return x >= a.x && y >= a.y && x < b.x && y < b.y; }

// An ImGui texture id as the opaque 64-bit handle Grid3DFrame carries (the Vulkan backend's
// ids are descriptor sets).
uint64_t TextureKey(ImTextureID id)
{
	static_assert(sizeof(ImTextureID) <= sizeof(uint64_t), "ImTextureID wider than 64 bits");
	uint64_t v = 0;
	std::memcpy(&v, &id, sizeof(id));
	return v;
}

// The "2D | 3D" switch: a pill of two segments at `a`, each `segW` x `h`. `pressed`: the
// segment held (0, 1, or -1), `hovered` likewise. The player's segmented chips
// (MediaBrowser.cpp's ChipRow): an outline, the chosen segment filled and in the accent.
void DrawModeSwitch(ImDrawList *dl, ImVec2 a, float segW, float h, bool on3D, int pressed, int hovered,
                    float stroke)
{
	const ImU32 kOutline = IM_COL32(255, 255, 255, 110);
	const ImU32 kChosen = IM_COL32(51, 166, 255, 64);
	const float r = h * 0.5f;
	const ImVec2 b(a.x + 2.0f * segW, a.y + h);
	const int chosen = on3D ? 1 : 0;
	for (int k = 0; k < 2; ++k) {
		const ImVec2 sa(a.x + segW * (float)k, a.y), sb(sa.x + segW, b.y);
		const ImDrawFlags corners = k == 0 ? ImDrawFlags_RoundCornersLeft : ImDrawFlags_RoundCornersRight;
		if (k == chosen) dl->AddRectFilled(sa, sb, kChosen, r, corners);
		else if (k == pressed) dl->AddRectFilled(sa, sb, kPressed, r, corners);
		else if (k == hovered) dl->AddRectFilled(sa, sb, kHoverFill, r, corners);
		const char *label = k == 0 ? "2D" : "3D";
		const ImVec2 size = ImGui::CalcTextSize(label);
		dl->AddText(ImVec2(std::round(sa.x + (segW - size.x) * 0.5f), std::round(sa.y + (h - size.y) * 0.5f)),
		            k == chosen ? kAccent : kText, label);
	}
	dl->AddRect(a, b, kOutline, r, 0, stroke);
	dl->AddLine(ImVec2(a.x + segW, a.y), ImVec2(a.x + segW, b.y), kOutline, stroke);
}

// The formats the Android leg loads: .ply, .spz and .sog, any case (gs_scene_loader.cpp).
bool OpensOnTouch(const dxr::browser::Item &item)
{
	const size_t dot = item.name.rfind('.');
	if (dot == std::string::npos) return false;
	std::string ext = item.name.substr(dot + 1);
	for (char &c : ext) c = (char)std::tolower((unsigned char)c);
	return ext == "ply" || ext == "spz" || ext == "sog";
}

// The plain glyph for a scene with no thumbnail: a cube seen from above a corner,
// outlined. `box` is the glyph's height.
void DrawSceneGlyph(ImDrawList *dl, ImVec2 c, float box, ImU32 color)
{
	const float r = box * 0.5f;
	const float dx = r * 0.866f, dy = r * 0.5f;
	const ImVec2 top(c.x, c.y - r), ur(c.x + dx, c.y - dy), lr(c.x + dx, c.y + dy);
	const ImVec2 bot(c.x, c.y + r), ll(c.x - dx, c.y + dy), ul(c.x - dx, c.y - dy);
	const float t = std::max(1.0f, box * 0.06f);
	const ImVec2 hex[6] = {top, ur, lr, bot, ll, ul};
	dl->AddPolyline(hex, 6, color, ImDrawFlags_Closed, t);
	dl->AddLine(ul, c, color, t);
	dl->AddLine(ur, c, color, t);
	dl->AddLine(c, bot, color, t);
}

} // namespace

bool
SplatBrowser::Init(VkPhysicalDevice physicalDevice, VkDevice device, uint32_t framesInFlight,
                   SplatProvider *provider, Look look)
{
	provider_ = provider;
	look_ = look;
	const int slots = look_ == Look::Desktop ? kDeskSlots : kSlots;
	// Twice the slots: the second half holds the pairs' second views, for the 3D grid.
	if (!atlas_.Initialize(physicalDevice, device, kTile, (uint32_t)slots * 2, framesInFlight)) {
		LOG_ERROR("browser: thumbnail atlas init failed");
		return false;
	}
	slots_ = slots;
	feeder_.Reset(slots);
	second_.Reset(slots);
	library_.SetDefaultSource("Samples", true);  // one source, in the provider's order
	if (look_ == Look::Touch) {
		library_.SetSupported(OpensOnTouch);
		grid_.SetCentered(true);  // a short row (five samples, wide tiles) sits centred
	}
	ready_ = true;  // the first show's Reset() asks for the list
	return true;
}

void
SplatBrowser::Shutdown()
{
	if (!ready_) return;
	atlas_.Shutdown();
	ready_ = false;
}

void
SplatBrowser::Reset()
{
	grid_.Reset();
	pressed_ = Target::None;
	wasDown_ = false;
	havePressTile_ = false;
	placesOpen_ = false;
	pressedRow_ = -1;
	listed_ = false;
	if (provider_ == nullptr) return;
	provider_->Refresh();
	TakeList();
}

void
SplatBrowser::TakeList()
{
	if (provider_ == nullptr) return;
	std::vector<dxr::browser::Source> sources;
	const bool newSources = provider_->TakeSources(sources);
	std::vector<dxr::browser::Item> items;
	if (!provider_->TakeItems(items)) return;
	// Remember the place shown by its tag, so a list that grew or lost a folder keeps it.
	int tag = -1;
	if (source_ < library_.Sources().size()) tag = library_.Sources()[source_].tag;
	if (newSources) library_.SetSources(std::move(sources));
	library_.SetItems(std::move(items));
	if (selectTag_ >= 0) {
		tag = selectTag_;
		selectTag_ = -1;
	}
	source_ = 0;
	for (size_t i = 0; i < library_.Sources().size(); ++i) {
		if (library_.Sources()[i].tag == tag) source_ = i;
	}
	// The ids of the old list stay valid where the same file is listed again, so the
	// thumbnails already in the atlas are kept.
	listed_ = true;
	Query();
}

void
SplatBrowser::Query()
{
	shown_ = library_.Sources().empty() || source_ >= library_.Sources().size()
	             ? std::vector<size_t>()
	             : library_.Query(library_.Sources()[source_], dxr::browser::ViewOptions());
}

SplatBrowser::Action
SplatBrowser::Build(float hudW, float hudH, double now)
{
	if (!ready_) return Action::None;
	TakeList();  // a listing that finished on the provider's worker
	feeder_.NextFrame();
	second_.NextFrame();
	const Action action = look_ == Look::Desktop ? BuildDesktop(hudW, hudH, now) : BuildTouch(hudW, hudH, now);
	DrawNotice(hudW, hudH, now);
	return action;
}

// ShowNotice()'s message: a pill at the bottom centre of the page, over everything,
// fading out over its last 0.25 s.
void
SplatBrowser::DrawNotice(float hudW, float hudH, double now)
{
	if (notice_.empty()) return;
	if (noticeUntil_ < 0.0) noticeUntil_ = now + noticeFor_;
	const double left = noticeUntil_ - now;
	if (left <= 0.0) {
		notice_.clear();
		return;
	}
	const float alpha = left >= 0.25 ? 1.0f : (float)(left / 0.25);
	ImDrawList *dl = ImGui::GetForegroundDrawList();
	const float unit = ImGui::GetFontSize();
	const std::string text = dxr::ui::FitText(notice_, hudW * 0.8f);
	const ImVec2 size = ImGui::CalcTextSize(text.c_str());
	const float padX = unit, padY = unit * 0.55f;
	const ImVec2 a(std::round((hudW - size.x) * 0.5f - padX), std::round(hudH - unit * 4.0f - size.y - 2.0f * padY));
	const ImVec2 b(a.x + size.x + 2.0f * padX, a.y + size.y + 2.0f * padY);
	auto fade = [alpha](ImU32 c) {
		const ImU32 a8 = (ImU32)((float)((c >> IM_COL32_A_SHIFT) & 0xFF) * alpha + 0.5f);
		return (c & ~IM_COL32_A_MASK) | (a8 << IM_COL32_A_SHIFT);
	};
	dl->AddRectFilled(a, b, fade(kSurface), (b.y - a.y) * 0.5f);
	dl->AddRect(a, b, fade(kLine), (b.y - a.y) * 0.5f);
	dl->AddText(ImVec2(a.x + padX, a.y + padY), fade(kText), text.c_str());
}

void
SplatBrowser::PumpThumbnails(size_t uploads)
{
	feeder_.Pump(
	    *provider_, tiles_,
	    [this](size_t position, int64_t &id) {
		    if (position >= shown_.size()) return false;
		    id = library_.Items()[shown_[position]].id;
		    return true;
	    },
	    kTile, uploads,
	    [this](int slot, const dxr::browser::Thumbnail &t) {
		    if (!atlas_.Upload(slot, t.rgba.data(), t.width, t.height)) return false;  // next frame
		    // A pair: keep its second view for the 3D grid (a new first view means a new
		    // second one: the old upload goes).
		    dxr::browser::Thumbnail second;
		    if ((t.flags & kThumbPair) != 0 && provider_->TakeSecondView(t.id, second)) {
			    if (secondData_.size() >= (size_t)slots_ * 2) secondData_.clear();  // bounded; re-read on demand
			    secondData_[t.id] = std::move(second);
			    second_.Remove(t.id);
		    }
		    return true;
	    });
	if (grid3D_) PumpSecondViews();
}

void
SplatBrowser::PumpSecondViews()
{
	for (const dxr::browser::VisibleTile &t : tiles_) {
		if (t.position >= shown_.size()) continue;
		const int64_t id = library_.Items()[shown_[t.position]].id;
		if (second_.Contains(id)) continue;
		auto it = secondData_.find(id);
		if (it == secondData_.end()) continue;
		int slot = -1;
		if (!second_.Assign(id, slot)) break;  // every slot drawn this frame
		const dxr::browser::Thumbnail &v = it->second;
		if (!atlas_.Upload(slots_ + slot, v.rgba.data(), v.width, v.height)) {
			second_.Remove(id);  // this frame's upload budget is spent
			break;
		}
	}
}

void
SplatBrowser::BeginFrame3D(float hudW, float hudH, float x0, float y0, float x1, float y1, float fade)
{
	frame3D_.active = grid3D_;
	frame3D_.uiW = hudW;
	frame3D_.uiH = hudH;
	frame3D_.clip[0] = x0;
	frame3D_.clip[1] = y0;
	frame3D_.clip[2] = x1;
	frame3D_.clip[3] = y1;
	const ImVec4 page = ImGui::ColorConvertU32ToFloat4(kPage);
	frame3D_.background[0] = page.x;
	frame3D_.background[1] = page.y;
	frame3D_.background[2] = page.z;
	frame3D_.fade = fade;
	frame3D_.tiles.clear();
}

bool
SplatBrowser::AddPairTile(const dxr::browser::Item &item, float ax, float ay, float bx, float by)
{
	if (!grid3D_) return false;
	int slot = -1;
	mp::browser::ThumbnailAtlas::Thumb first;
	if (!feeder_.Use(item.id, slot) || !atlas_.Get(slot, first)) return false;
	dxr::browser::PairTile p;
	p.x0 = ax;
	p.y0 = ay;
	p.x1 = bx;
	p.y1 = by;
	p.texture[0] = TextureKey(first.texture);
	p.uv[0] = dxr::browser::UvRect{first.uv0.x, first.uv0.y, first.uv1.x, first.uv1.y};
	// The second view; a single picture (or one not uploaded yet) shows in every view, flat.
	mp::browser::ThumbnailAtlas::Thumb second;
	if (second_.Use(item.id, slot) && atlas_.Get(slots_ + slot, second)) {
		p.texture[1] = TextureKey(second.texture);
		p.uv[1] = dxr::browser::UvRect{second.uv0.x, second.uv0.y, second.uv1.x, second.uv1.y};
	} else {
		p.texture[1] = p.texture[0];
		p.uv[1] = p.uv[0];
	}
	// The pairs are authored for the panel: no shift (dxr::browser::AuthoredDepth()), so the
	// crops stay the slots' own.
	frame3D_.tiles.push_back(p);
	return true;
}

void
SplatBrowser::DrawTilePicture(ImDrawList *dl, const dxr::browser::Item &item, float ax, float ay, float bx, float by,
                              float rounding, bool desktop, bool pictureOnPage)
{
	const ImVec2 a(ax, ay), b(bx, by);
	if (pictureOnPage) dl->AddRectFilled(a, b, desktop ? kSurface : kTileBg, rounding);
	int slot = -1;
	mp::browser::ThumbnailAtlas::Thumb thumb;
	if (!pictureOnPage) {
		// The projection layer draws it (Frame3D()).
	} else if (feeder_.Use(item.id, slot) && atlas_.Get(slot, thumb)) {
		dl->AddImageRounded(thumb.texture, a, b, thumb.uv0, thumb.uv1, IM_COL32_WHITE, rounding);
	} else if (desktop) {
		DrawSceneGlyph(dl, ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f), (bx - ax) * 0.36f, kTextFaint);
	} else {
		dxr::ui::DrawGlyph(dl, Glyph::Files, ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f), (bx - ax) * 0.4f, kDim);
	}
}

// ── Touch ──────────────────────────────────────────────────────────────────────

SplatBrowser::Action
SplatBrowser::BuildTouch(float hudW, float hudH, double now)
{
	ImDrawList *dl = ImGui::GetBackgroundDrawList();
	const ImGuiIO &io = ImGui::GetIO();

	// ── Layout, HUD pixels ──
	const float margin = std::round(Dp(16.0f));
	const float gutter = std::round(Dp(12.0f));
	const float top = dxr::ui::g_systemBarTop;
	const float barH = std::round(Dp(64.0f));
	const float button = std::round(Dp(48.0f));
	const ImVec2 backA(margin, top + (barH - button) * 0.5f);
	const ImVec2 backB(backA.x + button, backA.y + button);

	// The top bar, left to right: Back, the source's name, "2D | 3D", "Other files...".
	// At full size a phone held upright (about 360 dp) has no room for all of it, so the
	// bar gives way in steps until the title fits: "Other files..." becomes its icon alone
	// (a round 48 dp button), then the switch's segments narrow, then the title is cut
	// (FitText). Nothing is ever drawn over anything else.
	const char *kOther = "Other files...";
	const std::vector<dxr::browser::Source> &sources = library_.Sources();
	const char *title = sources.empty() ? "Samples" : sources[std::min(source_, sources.size() - 1)].name.c_str();
	// More than one place (Samples, Recent, the folders): the title opens the places sheet,
	// and shows a chevron to say so.
	const bool places = sources.size() > 1;
	const float chevronW = places ? std::round(Dp(28.0f)) : 0.0f;
	const float titleX = backB.x + std::round(Dp(12.0f));
	float otherTextW = 0.0f, titleW = 0.0f, switchTextW = 0.0f;
	{
		FontScope f(TextStyle::Row);
		otherTextW = ImGui::CalcTextSize(kOther).x;
		switchTextW = std::max(ImGui::CalcTextSize("2D").x, ImGui::CalcTextSize("3D").x);
	}
	{
		FontScope f(TextStyle::Title);
		titleW = ImGui::CalcTextSize(title).x;
	}
	const float pillH = button;
	const float fullPillW = std::round(Dp(16.0f) + Dp(24.0f) + Dp(8.0f) + otherTextW + Dp(16.0f));
	const float gap = std::round(Dp(12.0f));
	// A segment never narrower than its label plus 8 dp a side (a large font setting).
	const float segMin = std::round(switchTextW + Dp(16.0f));
	float segW = std::max(segMin, std::round(Dp(56.0f)));
	bool otherCompact = false;
	auto rightW = [&](float pillW) { return pillW + (toggleShown_ ? gap + 2.0f * segW : 0.0f); };
	auto titleRoom = [&](float pillW) { return hudW - margin - rightW(pillW) - gap - titleX - chevronW; };
	if (titleRoom(fullPillW) < titleW) {
		otherCompact = true;
		if (titleRoom(button) < titleW) segW = std::max(segMin, std::round(Dp(44.0f)));
	}
	const float pillW = otherCompact ? button : fullPillW;
	const float titleMaxW = std::max(0.0f, titleRoom(pillW));
	const ImVec2 otherA(hudW - margin - pillW, top + (barH - pillH) * 0.5f);
	const ImVec2 otherB(hudW - margin, otherA.y + pillH);

	// "2D | 3D", left of it: 36 dp tall, hit 48 dp (the player's chip metrics).
	const float switchH = std::round(Dp(36.0f));
	const ImVec2 switchA(otherA.x - gap - 2.0f * segW, top + std::round((barH - switchH) * 0.5f));
	const float hitPad = std::round((button - switchH) * 0.5f);
	auto switchSegment = [&](float x, float y) {
		if (!toggleShown_ || y < switchA.y - hitPad || y >= switchA.y + switchH + hitPad) return -1;
		if (x < switchA.x || x >= switchA.x + 2.0f * segW) return -1;
		return x < switchA.x + segW ? 0 : 1;
	};

	const float gridTop = top + barH;
	const float gridBottom = hudH - dxr::ui::g_systemBarBottom;
	const float viewH = std::max(0.0f, gridBottom - gridTop);

	// The title's hit area (it opens the places sheet), and the sheet: one row per place,
	// then "Add folder...", under the top bar at the left. A folder's row has a button to
	// remove it from the list. Rows shrink (to 44 dp) before the sheet would run off the page.
	float titleTextW = 0.0f;
	{
		FontScope f(TextStyle::Title);
		titleTextW = std::min(titleMaxW, ImGui::CalcTextSize(title).x);
	}
	const ImVec2 titleA(titleX - std::round(Dp(8.0f)), top);
	const ImVec2 titleB(titleX + titleTextW + chevronW, top + barH);
	const size_t sheetRows = sources.size() + 1;
	const float sheetW = std::min(hudW - 2.0f * margin, std::round(Dp(360.0f)));
	const float sheetPad = std::round(Dp(8.0f));
	float rowH = std::round(Dp(56.0f));
	const float sheetRoom = std::max(0.0f, viewH - margin - 2.0f * sheetPad);
	if (rowH * (float)sheetRows > sheetRoom) rowH = std::max(std::round(Dp(44.0f)), std::floor(sheetRoom / (float)sheetRows));
	const ImVec2 sheetA(margin, gridTop);
	const ImVec2 sheetB(margin + sheetW, gridTop + 2.0f * sheetPad + rowH * (float)sheetRows);
	const float removeW = std::round(Dp(48.0f));
	auto sheetRowAt = [&](float x, float y, bool &onRemove) {
		onRemove = false;
		if (x < sheetA.x || x >= sheetB.x || y < sheetA.y + sheetPad || y >= sheetB.y - sheetPad) return -1;
		const int row = (int)((y - sheetA.y - sheetPad) / rowH);
		if (row < 0 || row >= (int)sheetRows) return -1;
		onRemove = row < (int)sources.size() && sources[row].tag >= kSourceFolder && x >= sheetB.x - removeW;
		return row;
	};

	// The grid: the player's column rule, then capped so a handful of scenes make big tiles.
	const float dp = Dp(1.0f);
	const float widthDp = (hudW - 2.0f * margin) / dp;
	const int columns = dxr::browser::GridColumns(widthDp);
	const float tile = dxr::browser::GridView::TileWidth(hudW - 2.0f * margin, columns, gutter, std::round(Dp(kMaxTileDp)));
	float captionH = 0.0f;
	{
		FontScope f(TextStyle::Row);
		captionH = std::round(ImGui::GetFontSize() + Dp(16.0f));
	}
	grid_.SetViewport(0.0f, gridTop, hudW, viewH);
	grid_.SetPadding(0.0f, std::round(Dp(8.0f)), 0.0f);  // left: ignored, the grid is centred
	grid_.SetSlop(Dp(8.0f));
	grid_.Build({shown_.size()}, false, columns, tile, gutter, 0.0f, tile + captionH);

	// ── Pointer (ImGuiLayer::PushPointer feeds io; one finger) ──
	Action action = Action::None;
	const bool down = io.MouseDown[0];
	const bool valid = ImGui::IsMousePosValid(&io.MousePos);
	const float mx = io.MousePos.x, my = io.MousePos.y;
	if (placesOpen_ && !places) placesOpen_ = false;
	if (placesOpen_) {
		// The sheet takes every touch: a row picks, a press elsewhere closes it.
		if (down && !wasDown_ && valid) {
			bool onRemove = false;
			pressedRow_ = sheetRowAt(mx, my, onRemove);
			pressedRemove_ = onRemove;
			pressed_ = pressedRow_ >= 0 ? Target::Sheet : Target::None;
		} else if (!down && wasDown_) {
			bool onRemove = false;
			const int row = valid ? sheetRowAt(mx, my, onRemove) : pressedRow_;
			if (pressed_ == Target::Sheet && row == pressedRow_ && (!valid || onRemove == pressedRemove_)) {
				if (row == (int)sources.size()) {
					action = Action::AddFolder;
				} else if (pressedRemove_) {
					removedFolder_ = sources[row].tag - kSourceFolder;
					action = Action::RemoveFolder;
				} else if ((size_t)row != source_) {
					source_ = (size_t)row;
					Query();
					grid_.Reset();
				}
				placesOpen_ = false;
			} else if (pressed_ != Target::Sheet) {
				placesOpen_ = false;  // a press outside the sheet
			}
			pressed_ = Target::None;
			pressedRow_ = -1;
		}
	} else if (down && !wasDown_ && valid) {
		if (Inside(mx, my, backA, backB)) {
			pressed_ = Target::Back;
		} else if (places && Inside(mx, my, titleA, titleB)) {
			pressed_ = Target::Title;
		} else if (Inside(mx, my, otherA, otherB)) {
			pressed_ = Target::OtherFiles;
		} else if (switchSegment(mx, my) >= 0) {
			pressed_ = switchSegment(mx, my) == 0 ? Target::Show2D : Target::Show3D;
		} else if (grid_.Press(mx, my, now)) {
			pressed_ = Target::Grid;
		} else {
			pressed_ = Target::None;
		}
	} else if (down && valid && pressed_ == Target::Grid) {
		grid_.Move(mx, my, now);
	} else if (!down && wasDown_) {
		if (pressed_ == Target::Grid) {
			// No long-press menu here: a held tile is just a tap (TakeLongPress is never called).
			size_t p = 0;
			if (grid_.Release(now, p) && p < shown_.size()) {
				provider_->Open(library_.Items()[shown_[p]].id);
				action = Action::Picked;
			}
		} else if (pressed_ == Target::Back && (!valid || Inside(mx, my, backA, backB))) {
			action = Action::Close;
		} else if (pressed_ == Target::Title && (!valid || Inside(mx, my, titleA, titleB))) {
			placesOpen_ = true;
		} else if (pressed_ == Target::OtherFiles && (!valid || Inside(mx, my, otherA, otherB))) {
			action = Action::OtherFiles;
		} else if (pressed_ == Target::Show2D || pressed_ == Target::Show3D) {
			// Released on the segment it went down on (or the finger left the screen).
			const bool want3D = pressed_ == Target::Show3D;
			const bool same = !valid || switchSegment(mx, my) == (want3D ? 1 : 0);
			if (same && want3D != grid3D_) action = Action::Toggle3D;
		}
		pressed_ = Target::None;
	}
	wasDown_ = down;
	grid_.Update(now);

	// ── Draw ──
	// In 3D, once the projection layer shows the grid, the band is left see-through.
	if (!seeThrough_) dl->AddRectFilled(ImVec2(0, 0), ImVec2(hudW, hudH), kPage);
	BeginFrame3D(hudW, hudH, 0.0f, gridTop, hudW, gridBottom, std::round(Dp(kFade3D)));

	// Grid first, clipped to its band, so it scrolls under the bars.
	dl->PushClipRect(ImVec2(0.0f, gridTop), ImVec2(hudW, gridBottom), true);
	grid_.Visible(tiles_);
	PumpThumbnails(kUploadsPerFrame);
	const float rounding = std::round(Dp(12.0f));
	for (const dxr::browser::VisibleTile &t : tiles_) {
		if (t.position >= shown_.size()) continue;
		const ImVec2 a(t.x, t.y);
		const ImVec2 b(a.x + tile, a.y + tile);
		const dxr::browser::Item &item = library_.Items()[shown_[t.position]];
		const bool paired = AddPairTile(item, a.x, a.y, b.x, b.y);
		DrawTilePicture(dl, item, a.x, a.y, b.x, b.y, rounding, false, !(paired && seeThrough_));
		if (t.pressed) dl->AddRectFilled(a, b, kPressed, rounding);
		FontScope f(TextStyle::Row);
		const std::string caption = dxr::ui::FitText(item.Caption(), tile);
		const ImVec2 size = ImGui::CalcTextSize(caption.c_str());
		dl->AddText(ImVec2(std::round(a.x + (tile - size.x) * 0.5f), std::round(b.y + (captionH - size.y) * 0.5f)),
		            kText, caption.c_str());
	}
	dl->PopClipRect();

	// Top bar: Back, the source's name, Other files...
	dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(hudW, gridTop), kPage);
	if (pressed_ == Target::Back) dl->AddRectFilled(backA, backB, kPillPressed, button * 0.5f);
	dxr::ui::DrawGlyph(dl, Glyph::Back, ImVec2((backA.x + backB.x) * 0.5f, (backA.y + backB.y) * 0.5f), button, kText);
	if (pressed_ == Target::Title || placesOpen_) {
		dl->AddRectFilled(ImVec2(titleA.x, titleA.y + (barH - button) * 0.5f),
		                  ImVec2(titleB.x, titleA.y + (barH + button) * 0.5f), kPill, std::round(Dp(8.0f)));
	}
	{
		FontScope f(TextStyle::Title);
		const std::string fitted = dxr::ui::FitText(title, titleMaxW);
		const float h = ImGui::GetFontSize();
		dl->AddText(ImVec2(titleX, std::round(top + (barH - h) * 0.5f)), kText, fitted.c_str());
	}
	if (places) {
		dxr::ui::DrawGlyph(dl, Glyph::ChevronDown, ImVec2(titleX + titleTextW + chevronW * 0.5f, top + barH * 0.5f),
		                  Dp(24.0f), kTextDim);
	}
	dl->AddRectFilled(otherA, otherB, pressed_ == Target::OtherFiles ? kPillPressed : kPill, pillH * 0.5f);
	if (otherCompact) {
		dxr::ui::DrawGlyph(dl, Glyph::Files, ImVec2((otherA.x + otherB.x) * 0.5f, (otherA.y + otherB.y) * 0.5f),
		                  Dp(32.0f), kText);
	} else {
		dxr::ui::DrawGlyph(dl, Glyph::Files, ImVec2(otherA.x + Dp(16.0f) + Dp(12.0f), (otherA.y + otherB.y) * 0.5f),
		                  Dp(32.0f), kText);
		FontScope f(TextStyle::Row);
		const float h = ImGui::GetFontSize();
		dl->AddText(ImVec2(std::round(otherA.x + Dp(16.0f) + Dp(24.0f) + Dp(8.0f)), std::round(otherA.y + (pillH - h) * 0.5f)),
		            kText, kOther);
	}
	if (toggleShown_) {
		FontScope f(TextStyle::Row);
		const int held = pressed_ == Target::Show2D ? 0 : pressed_ == Target::Show3D ? 1 : -1;
		DrawModeSwitch(dl, switchA, segW, switchH, grid3D_, held, -1, std::max(1.0f, std::round(Dp(1.0f))));
	}

	// Under the system bar: the page, not the grid.
	dl->AddRectFilled(ImVec2(0.0f, gridBottom), ImVec2(hudW, hudH), kPage);

	// The places sheet, over everything.
	if (placesOpen_) {
		const float rounding = std::round(Dp(12.0f));
		dl->AddRectFilled(sheetA, sheetB, kSurface, rounding);
		dl->AddRect(sheetA, sheetB, kLine, rounding);
		const float icon = std::round(Dp(24.0f));
		for (size_t k = 0; k < sheetRows; ++k) {
			const bool add = k == sources.size();
			const ImVec2 a(sheetA.x + sheetPad, sheetA.y + sheetPad + rowH * (float)k);
			const ImVec2 b(sheetB.x - sheetPad, a.y + rowH);
			const int tag = add ? 0 : sources[k].tag;
			const bool folder = !add && tag >= kSourceFolder;
			const bool on = !add && k == source_;
			if (on) dl->AddRectFilled(a, b, kAccentWeak, std::round(Dp(8.0f)));
			if (pressed_ == Target::Sheet && pressedRow_ == (int)k && !pressedRemove_)
				dl->AddRectFilled(a, b, kPressFill, std::round(Dp(8.0f)));
			const Glyph glyph = add ? Glyph::Folder
			                    : tag == kSourceRecent ? Glyph::Recent
			                    : folder               ? Glyph::Pin
			                                           : Glyph::AllMedia;
			const float cy = a.y + rowH * 0.5f;
			dxr::ui::DrawGlyph(dl, glyph, ImVec2(a.x + Dp(12.0f) + icon * 0.5f, cy), icon * 1.4f, on ? kAccent : kTextDim, on);
			const float textX = a.x + Dp(12.0f) + icon + Dp(16.0f);
			float right = b.x - Dp(12.0f);
			FontScope f(TextStyle::Row);
			const float h = ImGui::GetFontSize();
			if (folder) {
				// Remove it from the list (the folder itself is not touched).
				const ImVec2 ra(b.x - removeW, a.y + (rowH - removeW) * 0.5f);
				const ImVec2 rb(b.x, ra.y + removeW);
				if (pressed_ == Target::Sheet && pressedRow_ == (int)k && pressedRemove_)
					dl->AddRectFilled(ra, rb, kPressFill, removeW * 0.5f);
				dxr::ui::DrawGlyph(dl, Glyph::Close, ImVec2((ra.x + rb.x) * 0.5f, cy), Dp(20.0f), kTextDim);
				right = ra.x - Dp(4.0f);
			} else if (!add) {
				char count[16];
				std::snprintf(count, sizeof(count), "%d", sources[k].count);
				right -= ImGui::CalcTextSize(count).x;
				dl->AddText(ImVec2(std::round(right), std::round(cy - h * 0.5f)), kTextFaint, count);
				right -= Dp(12.0f);
			}
			const std::string label = add ? std::string("Add folder...") : sources[k].name;
			dl->AddText(ImVec2(std::round(textX), std::round(cy - h * 0.5f)), on ? kText : kTextDim,
			            dxr::ui::FitText(label, std::max(0.0f, right - textX)).c_str());
		}
	}
	return action;
}

// ── Desktop ────────────────────────────────────────────────────────────────────

SplatBrowser::Action
SplatBrowser::BuildDesktop(float hudW, float hudH, double now)
{
	(void)now;
	const ImGuiIO &io = ImGui::GetIO();
	Action action = Action::None;
	removedFolder_ = -1;

	// One borderless window over the whole HUD, so ImGui's own hover, press and tooltips
	// work for the buttons; the grid is hit-tested through the GridView.
	ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
	ImGui::SetNextWindowSize(ImVec2(hudW, hudH));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	// In 3D, once the projection layer shows the grid, the window is see-through behind the
	// grid (the header and the sidebar paint their own panels).
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(seeThrough_ ? IM_COL32(0, 0, 0, 0) : kPage));
	ImGui::Begin("##splat_browser", nullptr,
	             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
	                 ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav |
	                 ImGuiWindowFlags_NoBringToFrontOnFocus);
	ImDrawList *dl = ImGui::GetWindowDrawList();

	// ── Layout, HUD pixels (design units through Px) ──
	const float pad = Round(Px(12.0f));
	const float headerH = Round(Px(52.0f));
	const float sidebarW = hudW >= Px(560.0f) ? Round(Px(208.0f)) : 0.0f;
	const float gutter = Round(Px(14.0f));
	const float rounding = Px(6.0f);

	const float bodyTop = headerH;
	const float bodyBottom = std::max(bodyTop, hudH);
	const float gridX = sidebarW;
	const float gridW = std::max(0.0f, hudW - sidebarW);
	const float viewH = std::max(0.0f, bodyBottom - bodyTop);

	// Tiles near 176 design px, as many as fit, never wider than 260.
	const float innerW = std::max(0.0f, gridW - 2.0f * pad);
	int columns = (int)std::floor((innerW + gutter) / (Px(176.0f) + gutter));
	columns = std::max(1, columns);
	const float tile = dxr::browser::GridView::TileWidth(innerW, columns, gutter, Round(Px(260.0f)));
	float captionH = 0.0f;
	{
		DeskFont f(DeskText::Body);
		captionH = Round(ImGui::GetFontSize() + Px(16.0f));
	}
	grid_.SetViewport(gridX, bodyTop, gridW, viewH);
	grid_.SetPadding(pad, pad, pad);
	grid_.SetSlop(Px(4.0f));
	grid_.Build({shown_.size()}, false, columns, tile, gutter, 0.0f, tile + captionH);

	// ── Keys ──
	if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) action = Action::Close;
	if (ImGui::IsKeyPressed(ImGuiKey_PageDown)) grid_.SetOffset(std::min(grid_.Limit(), grid_.Offset() + viewH * 0.9f));
	if (ImGui::IsKeyPressed(ImGuiKey_PageUp)) grid_.SetOffset(std::max(0.0f, grid_.Offset() - viewH * 0.9f));
	if (ImGui::IsKeyPressed(ImGuiKey_Home, false)) grid_.SetOffset(0.0f);
	if (ImGui::IsKeyPressed(ImGuiKey_End, false)) grid_.SetOffset(grid_.Limit());

	// ── Header: Back, the place's name, Other files... ──
	dl->AddRectFilled(ImVec2(0.0f, 0.0f), ImVec2(hudW, headerH), kPanel);
	dl->AddLine(ImVec2(0.0f, headerH - 0.5f), ImVec2(hudW, headerH - 0.5f), kLine, Px(1.0f));
	const float btn = Round(Px(32.0f));
	{
		const ImVec2 a(pad, Round((headerH - btn) * 0.5f));
		ImGui::SetCursorScreenPos(a);
		const bool clicked = ImGui::InvisibleButton("##back", ImVec2(btn, btn));
		const bool hovered = ImGui::IsItemHovered();
		const ImVec2 b(a.x + btn, a.y + btn);
		if (ImGui::IsItemActive()) dl->AddRectFilled(a, b, kPressFill, rounding);
		else if (hovered) dl->AddRectFilled(a, b, kHoverFill, rounding);
		dxr::ui::DrawGlyph(dl, Glyph::Back, ImVec2(a.x + btn * 0.5f, a.y + btn * 0.5f), btn * 0.95f,
		                  hovered ? kText : kTextDim);
		if (hovered) ImGui::SetTooltip("Back to the scene (Esc)");
		if (clicked) action = Action::Close;
	}
	float otherX = hudW - pad;
	const float titleX = pad + btn + Round(Px(10.0f));
	const float segW = Round(Px(44.0f));
	{
		const char *kOther = "Other files...";
		const float icon = Round(Px(16.0f));
		float textW = 0.0f, titleW = 0.0f;
		{
			DeskFont f(DeskText::Body);
			textW = ImGui::CalcTextSize(kOther).x;
		}
		{
			const dxr::browser::Source *s =
			    source_ < library_.Sources().size() ? &library_.Sources()[source_] : nullptr;
			DeskFont f(DeskText::Title);
			titleW = ImGui::CalcTextSize(s ? s->name.c_str() : "Samples").x;
		}
		// A narrow window: "Other files..." gives way to its icon alone before the title is
		// cut below about 80 design px, so the buttons never run over Back or each other.
		const float fullW = Round(Px(10.0f) + icon + Px(8.0f) + textW + Px(12.0f));
		const float switchW = toggleShown_ ? Round(Px(10.0f)) + 2.0f * segW : 0.0f;
		const bool compact = hudW - pad - fullW - switchW - Px(12.0f) - titleX < std::min(titleW, Px(80.0f));
		const float w = compact ? btn : fullW;
		const ImVec2 a(hudW - pad - w, Round((headerH - btn) * 0.5f));
		const ImVec2 b(a.x + w, a.y + btn);
		otherX = a.x;
		ImGui::SetCursorScreenPos(a);
		const bool clicked = ImGui::InvisibleButton("##other_files", ImVec2(w, btn));
		const bool hovered = ImGui::IsItemHovered();
		dl->AddRectFilled(a, b, ImGui::IsItemActive() ? kPressFill : hovered ? kPressFill : kHoverFill, rounding);
		if (compact) {
			dxr::ui::DrawGlyph(dl, Glyph::Files, ImVec2(a.x + btn * 0.5f, a.y + btn * 0.5f), icon * 1.6f,
			                  hovered ? kText : kTextDim);
		} else {
			dxr::ui::DrawGlyph(dl, Glyph::Files, ImVec2(a.x + Px(10.0f) + icon * 0.5f, a.y + btn * 0.5f), icon * 1.6f,
			                  hovered ? kText : kTextDim);
			DeskFont f(DeskText::Body);
			dl->AddText(ImVec2(a.x + Px(10.0f) + icon + Px(8.0f), a.y + Round((btn - ImGui::GetFontSize()) * 0.5f)),
			            hovered ? kText : kTextDim, kOther);
		}
		if (hovered) ImGui::SetTooltip(compact ? "Other files... (the system's file dialog)" : "Choose a file with the system's file dialog");
		if (clicked) action = Action::OtherFiles;
	}
	if (toggleShown_) {
		// "2D | 3D", left of Other files...
		DeskFont f(DeskText::Body);
		const ImVec2 a(otherX - Round(Px(10.0f)) - 2.0f * segW, Round((headerH - btn) * 0.5f));
		int held = -1, over = -1;
		for (int k = 0; k < 2; ++k) {
			ImGui::SetCursorScreenPos(ImVec2(a.x + segW * (float)k, a.y));
			ImGui::PushID(k);
			const bool clicked = ImGui::InvisibleButton("##grid_mode", ImVec2(segW, btn));
			ImGui::PopID();
			if (ImGui::IsItemActive()) held = k;
			if (ImGui::IsItemHovered()) {
				over = k;
				ImGui::SetTooltip("%s", k == 0 ? "Flat thumbnails" : "Thumbnails in 3D");
			}
			if (clicked && (k == 1) != grid3D_) action = Action::Toggle3D;
		}
		DrawModeSwitch(dl, a, segW, btn, grid3D_, held, over, std::max(1.0f, Round(Px(1.0f))));
		otherX = a.x;
	}
	{
		const dxr::browser::Source *s =
		    source_ < library_.Sources().size() ? &library_.Sources()[source_] : nullptr;
		DeskFont f(DeskText::Title);
		const std::string title = dxr::ui::FitText(s ? s->name : std::string("Samples"), std::max(0.0f, otherX - Px(12.0f) - titleX));
		dl->AddText(ImVec2(titleX, Round((headerH - ImGui::GetFontSize()) * 0.5f)), kText, title.c_str());
	}

	// ── Sidebar: the places, then Add folder... ──
	if (sidebarW > 0.0f) {
		const ImVec2 smin(0.0f, bodyTop), smax(sidebarW, bodyBottom);
		dl->AddRectFilled(smin, smax, kPanel);
		dl->AddLine(ImVec2(smax.x - 0.5f, smin.y), ImVec2(smax.x - 0.5f, smax.y), kLine, Px(1.0f));
		const float spad = Round(Px(8.0f)), rowH = Round(Px(32.0f)), icon = Round(Px(16.0f));
		const std::vector<dxr::browser::Source> &sources = library_.Sources();
		const size_t rows = sources.size() + 1;  // + Add folder...
		const float contentH = spad * 2.0f + (float)rows * rowH;
		const float limit = std::max(0.0f, contentH - (smax.y - smin.y));
		if (io.MouseWheel != 0.0f && Inside(io.MousePos.x, io.MousePos.y, smin, smax)) {
			sidebarScroll_ -= io.MouseWheel * rowH * 2.0f;
		}
		sidebarScroll_ = std::clamp(sidebarScroll_, 0.0f, limit);
		dl->PushClipRect(smin, smax, true);
		float y = smin.y + spad - Round(sidebarScroll_);
		for (size_t k = 0; k < rows; ++k, y += rowH) {
			const ImVec2 a(smin.x + spad, y), b(smax.x - spad, y + rowH);
			if (b.y < smin.y || a.y > smax.y) continue;
			const bool add = k == sources.size();
			ImGui::SetCursorScreenPos(a);
			ImGui::PushID((int)k);
			const bool clicked = ImGui::InvisibleButton("##place", ImVec2(b.x - a.x, rowH));
			const bool hovered = ImGui::IsItemHovered() && Inside(io.MousePos.x, io.MousePos.y, smin, smax);
			const bool held = ImGui::IsItemActive();
			ImGui::PopID();
			const bool on = !add && k == source_;
			if (on) {
				dl->AddRectFilled(a, b, kAccentWeak, rounding);
				dl->AddRectFilled(ImVec2(a.x, a.y + Px(8.0f)), ImVec2(a.x + Px(3.0f), b.y - Px(8.0f)), kAccent, Px(2.0f));
			} else if (held) {
				dl->AddRectFilled(a, b, kPressFill, rounding);
			} else if (hovered) {
				dl->AddRectFilled(a, b, kHoverFill, rounding);
			}
			const int tag = add ? 0 : sources[k].tag;
			const bool folder = tag >= kSourceFolder;
			const Glyph glyph = add ? Glyph::Folder
			                    : tag == kSourceRecent ? Glyph::Recent
			                    : folder               ? Glyph::Pin
			                                           : Glyph::AllMedia;
			dxr::ui::DrawGlyph(dl, glyph, ImVec2(a.x + Px(10.0f) + icon * 0.5f, a.y + rowH * 0.5f), icon * 1.6f,
			                  on ? kAccent : hovered ? kText : kTextDim, on);
			const float textX = a.x + Px(10.0f) + icon + Px(10.0f);
			float right = b.x - Px(8.0f);
			// A folder's row: a cross to forget it, on hover.
			const float closeS = Round(Px(20.0f));
			const ImVec2 ca(b.x - Px(6.0f) - closeS, a.y + Round((rowH - closeS) * 0.5f));
			const ImVec2 cb(ca.x + closeS, ca.y + closeS);
			const bool overClose = folder && hovered && Inside(io.MousePos.x, io.MousePos.y, ca, cb);
			if (folder && hovered) {
				if (overClose) dl->AddRectFilled(ca, cb, kPressFill, Px(4.0f));
				dxr::ui::DrawGlyph(dl, Glyph::Close, ImVec2((ca.x + cb.x) * 0.5f, (ca.y + cb.y) * 0.5f), closeS * 0.9f,
				                  overClose ? kText : kTextDim);
				right = ca.x - Px(4.0f);
				if (overClose) {
					ImGui::SetTooltip("Remove this folder from the list");
				} else {
					ImGui::SetTooltip("%s", sources[k].name.c_str());
				}
			} else if (!add) {
				char count[16];
				std::snprintf(count, sizeof(count), "%d", sources[k].count);
				DeskFont m(DeskText::Meta);
				right -= ImGui::CalcTextSize(count).x;
				dl->AddText(ImVec2(right, a.y + Round((rowH - ImGui::GetFontSize()) * 0.5f)), kTextFaint, count);
				right -= Px(8.0f);
			}
			DeskFont f(DeskText::Body);
			const std::string label = add ? std::string("Add folder...") : sources[k].name;
			dl->AddText(ImVec2(textX, a.y + Round((rowH - ImGui::GetFontSize()) * 0.5f)),
			            on || hovered ? kText : kTextDim, dxr::ui::FitText(label, std::max(0.0f, right - textX)).c_str());
			if (add && hovered) ImGui::SetTooltip("Add a folder of scenes to this list");
			if (clicked) {
				if (add) {
					action = Action::AddFolder;
				} else if (overClose) {
					removedFolder_ = tag - kSourceFolder;
					action = Action::RemoveFolder;
				} else if (k != source_) {
					source_ = k;
					Query();
					grid_.Reset();
				}
			}
		}
		dl->PopClipRect();
	}

	// ── Grid: hover, wheel, click ──
	const ImVec2 gmin(gridX, bodyTop), gmax(gridX + gridW, bodyBottom);
	const bool valid = ImGui::IsMousePosValid(&io.MousePos);
	const bool overGrid = valid && Inside(io.MousePos.x, io.MousePos.y, gmin, gmax);
	if (overGrid && io.MouseWheel != 0.0f) grid_.Wheel(-io.MouseWheel * Round(Px(90.0f)));
	size_t hoverTile = 0;
	bool haveHover = overGrid && grid_.TileAt(io.MousePos.x, io.MousePos.y, hoverTile) && hoverTile < shown_.size();
	if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
		havePressTile_ = haveHover;
		pressTile_ = hoverTile;
	}
	if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
		if (havePressTile_ && haveHover && hoverTile == pressTile_ && provider_ != nullptr) {
			provider_->Open(library_.Items()[shown_[hoverTile]].id);
			action = Action::Picked;
		}
		havePressTile_ = false;
	}
	grid_.Update(now);

	dl->PushClipRect(gmin, gmax, true);
	BeginFrame3D(hudW, hudH, gmin.x, gmin.y, gmax.x, gmax.y, Round(Px(kFade3D)));
	grid_.Visible(tiles_);
	PumpThumbnails(kUploadsPerFrame);
	for (const dxr::browser::VisibleTile &t : tiles_) {
		if (t.position >= shown_.size()) continue;
		const ImVec2 a(t.x, t.y);
		const ImVec2 b(a.x + tile, a.y + tile);
		const dxr::browser::Item &item = library_.Items()[shown_[t.position]];
		const bool paired = AddPairTile(item, a.x, a.y, b.x, b.y);
		DrawTilePicture(dl, item, a.x, a.y, b.x, b.y, rounding, true, !(paired && seeThrough_));
		const bool hovered = haveHover && hoverTile == t.position;
		const bool pressed = hovered && havePressTile_ && pressTile_ == t.position && io.MouseDown[0];
		if (pressed) {
			dl->AddRectFilled(a, b, kPressFill, rounding);
		} else if (hovered) {
			dl->AddRectFilled(a, b, kHoverFill, rounding);
		}
		if (hovered) dl->AddRect(a, b, kAccent, rounding, 0, Px(2.0f));
		DeskFont f(DeskText::Body);
		const std::string caption = dxr::ui::FitText(item.Caption(), tile);
		const ImVec2 size = ImGui::CalcTextSize(caption.c_str());
		dl->AddText(ImVec2(Round(a.x + (tile - size.x) * 0.5f), Round(b.y + (captionH - size.y) * 0.5f)),
		            hovered ? kText : kTextDim, caption.c_str());
		if (hovered && caption != item.Caption()) ImGui::SetTooltip("%s", item.Caption().c_str());
	}
	// Empty states.
	if (shown_.empty()) {
		const dxr::browser::Source *s = source_ < library_.Sources().size() ? &library_.Sources()[source_] : nullptr;
		const char *msg = !listed_ || provider_->Listing() ? "Loading..."
		                  : s == nullptr                   ? "Nothing to show."
		                  : s->tag == kSourceRecent        ? "Scenes you open show up here."
		                  : s->tag >= kSourceFolder        ? "No scenes in this folder."
		                                                   : "No samples found next to the viewer.";
		DeskFont f(DeskText::Body);
		const ImVec2 size = ImGui::CalcTextSize(msg);
		dl->AddText(ImVec2(Round(gmin.x + (gridW - size.x) * 0.5f), Round(gmin.y + Px(48.0f))), kTextFaint, msg);
	}
	dl->PopClipRect();

	ImGui::End();
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(3);
	return action;
}

} // namespace gsbrowser
