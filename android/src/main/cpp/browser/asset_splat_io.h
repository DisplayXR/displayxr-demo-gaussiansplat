// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The Android side of the in-app Library's content (3dgs_common/browser/): a SplatIo over
// the APK's assets (uris are asset names, "butterfly.spz", "thumbs/butterfly_2x1.png") and
// app storage (an absolute path: a user scene's thumbnail, gs_thumbnail.h), and the catalog
// of the bundled scenes of sample_splats.h, each with its committed thumbnail, a view pair.
// The leg lists them with the user's places (android_places.h).
#pragma once

#include "splat_provider.h"

#include <android/asset_manager.h>

namespace gsbrowser {

class AssetSplatIo : public SplatIo {
public:
	explicit AssetSplatIo(AAssetManager *assets) : assets_(assets) {}
	int64_t Size(const std::string &uri) override;
	bool ReadAt(const std::string &uri, uint64_t offset, size_t n, void *out) override;
	bool ReadAll(const std::string &uri, std::vector<uint8_t> &out) override;

private:
	AAssetManager *assets_ = nullptr;
};

// The Samples catalog: kSampleSplats, in their order, under the library's default source.
Catalog AssetSampleCatalog();

} // namespace gsbrowser
