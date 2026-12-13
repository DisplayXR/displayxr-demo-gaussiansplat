// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The bundled sample scenes: the in-app Library's "Samples" source on every leg, in this
// order. The list is data: adding a sample is one row here plus its file (and its
// thumbnail) in the places below. Android ships them in its APK assets
// (android/src/main/assets/); desktop copies them next to the executable, their
// thumbnails in thumbs/ beside them (browser.cmake's gs_copy_browser_samples, and the
// installers / .pkg / .deb).
//
// Thumbnail: `thumbs/<stem>_2x1.png`, a view pair (two 512 px views side by side,
// 1024 x 512, left | right, made for the panel through the viewer's own rig) committed
// under android/src/main/assets/thumbs/. The Library's 2D page shows the left view; its
// 3D grid shows both (splat_browser.h). A sample with no thumbnail shows the plain glyph.
//
// Licences: NOTICE / README "Credits". The Library shows none: it browses whatever is on
// disk, so the bundled samples' attribution lives with the docs, not on that page.
#pragma once

namespace gsbrowser {

struct SampleSplat {
	const char *file;   // e.g. "butterfly.spz"
	const char *title;  // the tile's caption
};

inline constexpr SampleSplat kSampleSplats[] = {
    {"butterfly.spz", "Butterfly"},
};
inline constexpr int kSampleSplatCount = (int)(sizeof(kSampleSplats) / sizeof(kSampleSplats[0]));

} // namespace gsbrowser
