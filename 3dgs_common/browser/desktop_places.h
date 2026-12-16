// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// DesktopPlaces: what the desktop browser lists, and what it remembers between runs.
//
//   Samples   the bundled scenes next to the executable (sample_splats.h),
//             with their committed thumbnails in thumbs/
//   Recent    scenes opened before, newest first (NoteOpened)
//   <folder>  one source per folder the user added ("Add folder..."), its scenes listed
//             flat, a few levels deep
//
// The recents and the folders live in one small per-user text file (StateDir()):
//   %APPDATA%\DisplayXR\GaussianSplat\browser.txt                    (Windows)
//   ~/Library/Application Support/DisplayXR/GaussianSplat/browser.txt (macOS)
//   $XDG_CONFIG_HOME/displayxr/gaussiansplat/browser.txt             (Linux)
// one entry per line, "recent<TAB>path" or "folder<TAB>path".
//
// Thumbnails: the first time a user scene opens, the viewer saves a view pair of its opening
// view at ThumbnailCachePath(path) (gs_thumbnail.h); List() shows it from then on. The key
// is the scene's path, size and modified time (library_cache.h: ThumbnailKey), so a file
// replaced under the same name gets a new picture. At most 500 are kept, oldest out.
//
// Thread-safe: List() runs on the provider's worker; the rest on any thread.
#pragma once

#include "splat_provider.h"

#include <mutex>
#include <string>
#include <vector>

namespace gsbrowser {

// Source::tag values (the view picks an icon and a behaviour from them).
constexpr int kSourceSamples = 1;
constexpr int kSourceRecent = 2;
constexpr int kSourceFolder = 100;  // + the folder's index in Folders()

class DesktopPlaces {
public:
	// `samplesDir`: where the bundled samples and thumbs/ live (the executable's folder).
	// `stateDir`: where browser.txt and the thumbnail cache live ("" = StateDir()).
	void Init(std::string samplesDir, std::string stateDir = std::string());

	// The per-user directory for this app's browser state (created on first save).
	static std::string StateDir();
	// The directory this instance keeps its state in (StateDir() unless one was given).
	const std::string &Dir() const { return stateDir_; }

	// A scene was opened: put it at the top of Recent and save.
	void NoteOpened(const std::string &path);
	// A scene could not be opened: it leaves Recent (saved). False: it was not there.
	bool ForgetRecent(const std::string &path);
	// Add a folder to the list (no-op if it is there already); false if it is not a folder.
	bool AddFolder(const std::string &path);
	void RemoveFolder(size_t index);
	std::vector<std::string> Folders() const;

	// The Catalog (splat_provider.h): Samples, Recent, then each folder.
	void List(std::vector<SplatEntry> &entries, std::vector<dxr::browser::Source> &sources);

	// Where the picture of `scenePath` is (or will be) cached:
	// <stateDir>/thumbs/<ThumbnailKey(absolute path, size, modified time)>_2x1.png, a view
	// pair. The one name both the writer (the legs, after a first open) and List() use.
	// Empty when the file cannot be read (or there is no state dir).
	std::string ThumbnailCachePath(const std::string &scenePath) const;
	// <stateDir>/thumbs ("" when there is no state dir).
	std::string ThumbsDir() const;
	// Is `path` one of the bundled samples (beside the binary)? Those have their own pictures.
	bool IsSample(const std::string &path) const;

	// Whether the viewer opens `path` (by its extension: the desktop formats).
	static bool Opens(const std::string &path);

private:
	void Load();
	void Save() const;  // mutex_ held

	mutable std::mutex mutex_;
	std::string samplesDir_;
	std::string stateDir_;
	std::vector<std::string> recent_;   // newest first
	std::vector<std::string> folders_;  // in the order added
};

// SplatIo over the file system: uris are file paths.
class FileSplatIo : public SplatIo {
public:
	int64_t Size(const std::string &uri) override;
	bool ReadAt(const std::string &uri, uint64_t offset, size_t n, void *out) override;
	bool ReadAll(const std::string &uri, std::vector<uint8_t> &out) override;
};

} // namespace gsbrowser
