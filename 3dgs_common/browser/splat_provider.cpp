// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "splat_provider.h"

#include "Log.h"

#include "dxr_browser/grid_3d.h"

#include "stb_image.h"  // the implementation is in each leg's stb TU

#include <algorithm>

namespace gsbrowser {

namespace {

// Rows [y, y + h) of columns [x, x + w) of a fullW-wide RGBA picture.
void CopyRegion(const stbi_uc *px, uint32_t fullW, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                std::vector<uint8_t> &out)
{
	out.resize((size_t)w * h * 4);
	for (uint32_t r = 0; r < h; ++r) {
		const stbi_uc *src = px + ((size_t)(y + r) * fullW + x) * 4;
		std::copy(src, src + (size_t)w * 4, out.begin() + (size_t)r * w * 4);
	}
}

} // namespace

bool
IsPairThumbnail(const std::string &uri)
{
	const size_t dot = uri.rfind('.');
	const std::string stem = dot == std::string::npos ? uri : uri.substr(0, dot);
	return stem.size() > 4 && stem.compare(stem.size() - 4, 4, "_2x1") == 0;
}

bool
SplatProvider::TakeSecondView(int64_t id, dxr::browser::Thumbnail &out)
{
	for (auto it = seconds_.begin(); it != seconds_.end(); ++it) {
		if (it->id != id) continue;
		out = std::move(*it);
		seconds_.erase(it);
		return true;
	}
	return false;
}

int64_t
SplatItemId(const SplatEntry &entry)
{
	uint64_t h = 1469598103934665603ull;
	auto mix = [&h](const std::string &s) {
		for (unsigned char c : s) {
			h ^= c;
			h *= 1099511628211ull;
		}
		h ^= 0xffu;  // a separator, so ("ab","c") and ("a","bc") differ
		h *= 1099511628211ull;
	};
	mix(entry.key);
	mix(entry.uri);
	// A new picture (a thumbnail written since, or a replaced file's) is a new item, so the
	// view loads it instead of keeping the glyph or the old picture it already holds.
	mix(entry.thumb);
	const int64_t id = (int64_t)(h & 0x7fffffffffffffffull);
	return id == 0 ? 1 : id;
}

SplatProvider::SplatProvider(std::shared_ptr<SplatIo> io, Catalog catalog, bool async)
    : io_(std::move(io)), catalog_(std::move(catalog)), async_(async)
{
	if (async_) worker_ = std::thread([this] { Worker(); });
}

SplatProvider::~SplatProvider()
{
	if (worker_.joinable()) {
		{
			std::lock_guard<std::mutex> lock(mutex_);
			stop_ = true;
		}
		wake_.notify_all();
		worker_.join();
	}
}

SplatProvider::Listed
SplatProvider::List()
{
	Listed out;
	if (catalog_) catalog_(out.entries, out.sources);
	out.items.reserve(out.entries.size());
	for (const SplatEntry &e : out.entries) {
		dxr::browser::Item item;
		item.id = SplatItemId(e);
		item.name = e.name;
		item.title = e.title;
		item.uri = e.uri;
		item.kind = dxr::browser::ItemKind::Model;
		item.sources = e.sources;
		item.order = e.order;
		item.modified = e.modified;
		item.dateMs = e.modified * 1000;
		item.bytes = e.bytes >= 0 ? e.bytes : io_ ? io_->Size(e.uri) : -1;
		out.items.push_back(std::move(item));
	}
	return out;
}

void
SplatProvider::Worker()
{
	std::unique_lock<std::mutex> lock(mutex_);
	for (;;) {
		wake_.wait(lock, [this] { return stop_ || refreshWanted_; });
		if (stop_) return;
		refreshWanted_ = false;
		listing_ = true;
		lock.unlock();
		Listed listed = List();
		lock.lock();
		listing_ = refreshWanted_;  // another refresh queued meanwhile: still listing
		pending_ = std::move(listed);
		havePending_ = true;
	}
}

void
SplatProvider::Refresh()
{
	if (!async_) {
		pending_ = List();
		havePending_ = true;
		return;
	}
	{
		std::lock_guard<std::mutex> lock(mutex_);
		refreshWanted_ = true;
		listing_ = true;
	}
	wake_.notify_all();
}

bool
SplatProvider::Listing() const
{
	std::lock_guard<std::mutex> lock(mutex_);
	return listing_ && !havePending_;
}

bool
SplatProvider::TakeSources(std::vector<dxr::browser::Source> &out)
{
	std::lock_guard<std::mutex> lock(mutex_);
	if (!havePending_ || pending_.sources.empty()) return false;
	out = pending_.sources;
	return true;
}

bool
SplatProvider::TakeItems(std::vector<dxr::browser::Item> &out)
{
	Listed listed;
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!havePending_) return false;
		havePending_ = false;
		listed = std::move(pending_);
		pending_ = Listed();
	}
	entries_ = std::move(listed.entries);
	ids_.clear();
	for (const dxr::browser::Item &item : listed.items) ids_.push_back(item.id);
	out = std::move(listed.items);
	return true;
}

const SplatEntry *
SplatProvider::Entry(int64_t id) const
{
	for (size_t i = 0; i < ids_.size() && i < entries_.size(); ++i) {
		if (ids_[i] == id) return &entries_[i];
	}
	return nullptr;
}

bool
SplatProvider::TakePick(std::string &uri)
{
	if (!picked_) return false;
	picked_ = false;
	uri = pick_;
	return true;
}

void
SplatProvider::WantThumbnails(const std::vector<dxr::browser::ThumbnailRequest> &wanted)
{
	wanted_.clear();
	for (const auto &w : wanted) wanted_.push_back(w.id);
}

bool
SplatProvider::TakeThumbnail(dxr::browser::Thumbnail &out)
{
	if (wanted_.empty()) return false;
	const int64_t id = wanted_.front();
	wanted_.pop_front();
	out = dxr::browser::Thumbnail();
	out.id = id;
	const SplatEntry *e = Entry(id);
	if (e == nullptr || e->thumb.empty() || !io_) return true;  // 0 x 0: the plain glyph
	std::vector<uint8_t> bytes;
	if (!io_->ReadAll(e->thumb, bytes) || bytes.empty()) {
		LOG_WARN("browser: no thumbnail %s", e->thumb.c_str());
		return true;
	}
	int w = 0, h = 0, n = 0;
	stbi_uc *px = stbi_load_from_memory(bytes.data(), (int)bytes.size(), &w, &h, &n, 4);
	if (px == nullptr || w <= 0 || h <= 0) {
		LOG_WARN("browser: could not decode %s", e->thumb.c_str());
		if (px != nullptr) stbi_image_free(px);
		return true;
	}
	// A view pair: the left half is the thumbnail, the right half the second view (the
	// same region of the other half, dxr::browser::OtherViewRegion).
	uint32_t ox = 0, oy = 0;
	const uint32_t half = (uint32_t)w / 2;
	if (IsPairThumbnail(e->thumb) &&
	    dxr::browser::OtherViewRegion(dxr::browser::PairPacking::SideBySide, (uint32_t)w, (uint32_t)h, 0, 0, half,
	                                  (uint32_t)h, ox, oy)) {
		out.width = half;
		out.height = (uint32_t)h;
		out.flags = kThumbPair;
		CopyRegion(px, (uint32_t)w, 0, 0, half, (uint32_t)h, out.rgba);
		dxr::browser::Thumbnail second;
		second.id = id;
		second.width = half;
		second.height = (uint32_t)h;
		CopyRegion(px, (uint32_t)w, ox, oy, half, (uint32_t)h, second.rgba);
		stbi_image_free(px);
		// One waiting second view per item, and only a few: the view takes them the frame
		// it uploads the first.
		for (auto it = seconds_.begin(); it != seconds_.end();) it = it->id == id ? seconds_.erase(it) : it + 1;
		if (seconds_.size() >= 16) seconds_.erase(seconds_.begin());
		seconds_.push_back(std::move(second));
		return true;
	}
	out.width = (uint32_t)w;
	out.height = (uint32_t)h;
	out.rgba.assign(px, px + (size_t)w * (size_t)h * 4);
	stbi_image_free(px);
	return true;
}

void
SplatProvider::Open(int64_t id)
{
	if (const SplatEntry *e = Entry(id)) {
		pick_ = e->uri;
		picked_ = true;
	}
}

} // namespace gsbrowser
