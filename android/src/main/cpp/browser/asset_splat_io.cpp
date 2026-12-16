// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "asset_splat_io.h"

#include "sample_splats.h"

#include <cstdio>

namespace gsbrowser {
namespace {

// An absolute path (a user scene's thumbnail in app storage) is a file; anything else an
// APK asset. A document URI ("content://...") is neither: its size comes with the listing.
bool
IsFilePath(const std::string &uri)
{
	return !uri.empty() && uri[0] == '/';
}

} // namespace

int64_t
AssetSplatIo::Size(const std::string &uri)
{
	if (IsFilePath(uri)) {
		FILE *f = std::fopen(uri.c_str(), "rb");
		if (f == nullptr) return -1;
		int64_t n = -1;
		if (std::fseek(f, 0, SEEK_END) == 0) n = (int64_t)std::ftell(f);
		std::fclose(f);
		return n;
	}
	if (uri.rfind("content://", 0) == 0) return -1;
	AAsset *a = AAssetManager_open(assets_, uri.c_str(), AASSET_MODE_UNKNOWN);
	if (a == nullptr) return -1;
	const int64_t n = (int64_t)AAsset_getLength64(a);
	AAsset_close(a);
	return n;
}

bool
AssetSplatIo::ReadAt(const std::string &uri, uint64_t offset, size_t n, void *out)
{
	if (IsFilePath(uri)) {
		FILE *f = std::fopen(uri.c_str(), "rb");
		if (f == nullptr) return false;
		const bool ok = std::fseek(f, (long)offset, SEEK_SET) == 0 && std::fread(out, 1, n, f) == n;
		std::fclose(f);
		return ok;
	}
	if (uri.rfind("content://", 0) == 0) return false;
	AAsset *a = AAssetManager_open(assets_, uri.c_str(), AASSET_MODE_RANDOM);
	if (a == nullptr) return false;
	const bool ok =
	    AAsset_seek64(a, (off64_t)offset, SEEK_SET) == (off64_t)offset && AAsset_read(a, out, n) == (int)n;
	AAsset_close(a);
	return ok;
}

bool
AssetSplatIo::ReadAll(const std::string &uri, std::vector<uint8_t> &out)
{
	if (IsFilePath(uri)) {
		FILE *f = std::fopen(uri.c_str(), "rb");
		if (f == nullptr) return false;
		bool ok = false;
		if (std::fseek(f, 0, SEEK_END) == 0) {
			const long n = std::ftell(f);
			if (n > 0 && std::fseek(f, 0, SEEK_SET) == 0) {
				out.resize((size_t)n);
				ok = std::fread(out.data(), 1, (size_t)n, f) == (size_t)n;
			}
		}
		std::fclose(f);
		return ok;
	}
	if (uri.rfind("content://", 0) == 0) return false;
	AAsset *a = AAssetManager_open(assets_, uri.c_str(), AASSET_MODE_BUFFER);
	if (a == nullptr) return false;
	const off64_t n = AAsset_getLength64(a);
	const void *p = n > 0 ? AAsset_getBuffer(a) : nullptr;
	if (p != nullptr) out.assign((const uint8_t *)p, (const uint8_t *)p + n);
	AAsset_close(a);
	return p != nullptr;
}

Catalog
AssetSampleCatalog()
{
	return [](std::vector<SplatEntry> &entries, std::vector<dxr::browser::Source> &) {
		entries.clear();
		for (int i = 0; i < kSampleSplatCount; ++i) {
			const std::string file = kSampleSplats[i].file;
			const size_t dot = file.rfind('.');
			SplatEntry e;
			e.name = file;
			e.title = kSampleSplats[i].title;
			e.uri = file;  // the APK asset
			e.thumb = "thumbs/" + (dot == std::string::npos ? file : file.substr(0, dot)) + "_2x1.png";  // a view pair
			e.order = i;
			e.key = "samples";
			entries.push_back(std::move(e));
		}
	};
}

} // namespace gsbrowser
