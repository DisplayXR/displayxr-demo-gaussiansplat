// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The Library's caches, every leg: the thumbnail key and the thumbnail cache's size, and on
// Android the copies of opened documents (their file names and which ones go when space is
// short). Pure functions over names and numbers (TrimThumbnailCache also lists and removes
// files); no Vulkan, no ImGui. gs_library_cache_test checks them.
//
// A scene's thumbnail lives at <thumbs dir>/<ThumbnailKey(...)>_2x1.png: a view pair, the
// left view on the left. The writer (gs_thumbnail.h, after a user scene first opened) and
// the reader (the catalogs: desktop_places.cpp, the Android catalog) both name the file
// with ThumbnailKey, so a scene replaced by another file of the same name (its size or its
// modified time changed) gets a picture of its own.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gsbrowser {

// The key of a scene's thumbnail: 16 hex digits, a hash of where the scene is (a file path
// on desktop, the document's URI on Android), its size in bytes and its modified time (in
// whatever unit the caller reads it, the same one on both sides).
std::string ThumbnailKey(const std::string &pathOrUri, int64_t size, int64_t mtime);

// The thumbnail's file name in the thumbs dir: "<key>_2x1.png" (a view pair).
std::string ThumbnailFileName(const std::string &key);

// The most thumbnails kept: past it the oldest (by modified time) are removed.
constexpr size_t kMaxThumbnails = 500;

// Keep at most `maxFiles` thumbnails ("*.png") in `dir`: remove the oldest by modified time
// (name breaks a tie). Leftover "*.tmp" files of an interrupted write are removed too.
// Returns how many files were removed. A missing dir is fine (0).
size_t TrimThumbnailCache(const std::string &dir, size_t maxFiles = kMaxThumbnails);

// A document's display name made safe as one file name in a cache dir: no path separators,
// no "." / ".." names, no control or reserved characters (each becomes '_'), at most 120
// bytes (the extension kept). Never empty: "scene" when nothing is left.
std::string SanitizeDisplayName(const std::string &displayName);

// One copy of an opened document in the app's cache (Android).
struct CachedCopy {
	std::string path;
	int64_t bytes = 0;
	int64_t lastUsed = 0;  // when it was last opened (any monotone unit); oldest goes first
};

// Which copies to remove, oldest first, so that after `incomingBytes` more are written
//   - the copies (kept + incoming) total at most `maxTotalBytes`, and
//   - the device keeps at least `minFreeBytes` free (`freeBytes` = free now).
// `keepPath` (the open scene) is never chosen. Returns indices into `copies`. When even
// removing every other copy is not enough, all of them are returned (the caller then
// refuses the new copy if it still does not fit).
std::vector<size_t> PlanCopyEviction(const std::vector<CachedCopy> &copies, int64_t incomingBytes,
                                     int64_t freeBytes, int64_t maxTotalBytes, int64_t minFreeBytes,
                                     const std::string &keepPath);

// The Library's places, the same on every platform: Recent keeps the newest 24 scenes; at
// most 16 folders; a folder is listed 4 levels deep (itself and 3 below), at most 1000
// scenes each.
constexpr size_t kMaxRecent = 24;
constexpr size_t kMaxFolders = 16;
constexpr int kMaxFolderDepth = 4;
constexpr size_t kMaxFolderScenes = 1000;

// The Android limits: 2 GB of copies, and never less than 1 GB free.
constexpr int64_t kMaxCopyBytes = 2ll * 1024 * 1024 * 1024;
constexpr int64_t kMinFreeBytes = 1ll * 1024 * 1024 * 1024;

} // namespace gsbrowser
