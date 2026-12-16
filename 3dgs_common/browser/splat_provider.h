// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// SplatProvider: the Library's content, for every leg. It implements displayxr-common's
// dxr::browser::ContentProvider over a list of splat scenes a host describes (SplatEntry),
// and reads their bytes through a SplatIo the host supplies: APK assets on Android, the
// file system on desktop. What it adds to a plain list: each entry's thumbnail is decoded
// on request. A thumbnail is one picture (a single-view PNG,
// e.g. one cached when the scene was opened) or a view pair (`<stem>_2x1.png`: two views
// side by side, as the bundled samples ship): the left half is the item's thumbnail, the
// one the 2D page shows, and the right half waits in TakeSecondView() for the 3D grid.
//
// The list itself comes from a Catalog callback, run on Refresh(): on the provider's own
// worker thread when `async` (desktop: a user folder can be large), else inline on the
// render thread (Android: the bundled samples). Everything else is render thread only,
// as the ContentProvider contract asks; Open() hands the pick to the host through
// TakePick().
#pragma once

#include "dxr_browser/library.h"
#include "dxr_browser/provider.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gsbrowser {

// Thumbnail::flags this provider sets.
constexpr uint32_t kThumbPair = 1u << 0;  // a view pair: TakeSecondView() has the other view

// A thumbnail file that holds a view pair side by side: its name ends in "_2x1" before the
// extension (the layout suffix, columns x rows).
bool IsPairThumbnail(const std::string &uri);

// Where the scenes' bytes come from. Called on the catalog thread (Size, ReadAt) and the
// render thread (ReadAll, for thumbnails); an implementation must allow both at once.
class SplatIo {
public:
	virtual ~SplatIo() = default;
	// The size of `uri` in bytes, or -1 when it cannot be opened.
	virtual int64_t Size(const std::string &uri) = 0;
	// `n` bytes at `offset` into `out`; false if it cannot.
	virtual bool ReadAt(const std::string &uri, uint64_t offset, size_t n, void *out) = 0;
	// The whole of `uri`; false if it cannot.
	virtual bool ReadAll(const std::string &uri, std::vector<uint8_t> &out) = 0;
};

// One scene the Library lists, as the host's catalog describes it.
struct SplatEntry {
	std::string name;    // file name, e.g. "butterfly.spz"
	std::string title;   // the tile's caption; empty: the name
	std::string uri;     // what SplatIo reads, and what TakePick() hands back
	std::string thumb;   // SplatIo uri of a PNG/JPEG thumbnail; empty: the plain glyph
	uint64_t sources = 0;  // the dxr::browser::Source bits it is listed under (0 = the one default source)
	int order = 0;         // its place in its source (every source here lists in this order)
	std::string key;       // keeps two entries for one file apart (the same scene in Samples and Recent)
	int64_t modified = 0;  // seconds since the epoch, 0 = unknown
	int64_t bytes = -1;    // its size when the catalog knows it; -1: ask the SplatIo
};

// The host's list. Fills `entries`, and `sources` when it declares more than the one
// default source (Library::SetSources); leaving `sources` empty keeps the library's default.
using Catalog = std::function<void(std::vector<SplatEntry> &entries, std::vector<dxr::browser::Source> &sources)>;

class SplatProvider : public dxr::browser::ContentProvider {
public:
	SplatProvider(std::shared_ptr<SplatIo> io, Catalog catalog, bool async);
	~SplatProvider() override;

	// The uri of the scene the user picked since the last call. False: none.
	bool TakePick(std::string &uri);
	// The entry behind an item id of the last list handed out, or null.
	const SplatEntry *Entry(int64_t id) const;
	// True while a listing is running (the view says "Loading...").
	bool Listing() const;
	// The second view of the pair TakeThumbnail() last handed out for `id` (kThumbPair),
	// moved out. False: none waiting.
	bool TakeSecondView(int64_t id, dxr::browser::Thumbnail &out);

	// ContentProvider.
	void Refresh() override;
	bool TakeSources(std::vector<dxr::browser::Source> &out) override;
	bool TakeItems(std::vector<dxr::browser::Item> &out) override;
	void WantThumbnails(const std::vector<dxr::browser::ThumbnailRequest> &wanted) override;
	bool TakeThumbnail(dxr::browser::Thumbnail &out) override;
	void Open(int64_t id) override;

private:
	struct Listed {
		std::vector<SplatEntry> entries;
		std::vector<dxr::browser::Item> items;
		std::vector<dxr::browser::Source> sources;
	};
	Listed List();  // the catalog, and each entry's size
	void Worker();

	std::shared_ptr<SplatIo> io_;
	Catalog catalog_;
	bool async_ = false;

	// Render thread.
	std::vector<SplatEntry> entries_;  // the list last taken, by item index
	std::vector<int64_t> ids_;         // entries_[i]'s item id
	std::deque<int64_t> wanted_;
	std::vector<dxr::browser::Thumbnail> seconds_;  // the pairs' second views, not yet taken
	std::string pick_;
	bool picked_ = false;

	// Shared with the worker.
	mutable std::mutex mutex_;
	std::condition_variable wake_;
	bool refreshWanted_ = false;
	bool listing_ = false;
	bool stop_ = false;
	bool havePending_ = false;
	Listed pending_;
	std::thread worker_;
};

// A stable item id for an entry (FNV-1a over its key, uri and thumbnail), never 0.
int64_t SplatItemId(const SplatEntry &entry);

} // namespace gsbrowser
