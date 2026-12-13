// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The bundled sample scenes: the in-app Library's "Samples" source on every leg, in this
// order. The list is data: adding a sample is one row here plus its file (and its
// thumbnail) in the places below. butterfly.spz is in git; every other sample is fetched
// at build time (assets/remote_samples.json, scripts/fetch_samples.cmake) into the
// sample cache. Android ships them in its APK assets (android/src/main/assets/ plus the
// cache); desktop copies them next to the executable, their thumbnails in thumbs/ beside
// them (browser.cmake's gs_copy_browser_samples, and the installers / .pkg / .deb).
//
// Opening turn: an object scan is authored facing wherever its tool left it, and some
// open on a side or a heel. `open_yaw_deg` is the display rig's yaw (the orbit's own
// convention: the value a drag accumulates) the sample opens at, and the pose Space
// returns to. Matched by file name, so the installed sample opens the same way from the
// Library, Ctrl+O or a drop. A scene the camera rig frames (a photo-lifted scene) opens
// on its capture camera instead and ignores it.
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
	const char *file;    // e.g. "butterfly.spz"
	const char *title;   // the tile's caption
	float open_yaw_deg;  // the display rig's opening yaw (see above); 0 = as authored
};

inline constexpr SampleSplat kSampleSplats[] = {
    {"butterfly.spz", "Butterfly", 0.0f},
    {"handbag.spz", "Handbag", 55.0f},        // authored side-on: open on a three-quarter view
    {"boot.spz", "Boot", -135.0f},            // authored heel-first
    {"kaws_family.spz", "KAWS Family", -35.0f},  // authored side-on
    {"venus_de_milo.sog", "Venus de Milo", 0.0f},  // photo-lifted: the camera rig frames it
};
inline constexpr int kSampleSplatCount = (int)(sizeof(kSampleSplats) / sizeof(kSampleSplats[0]));

//! The opening yaw, in radians, for a scene by path or file name: the matching sample's
//! open_yaw_deg, else 0 (a scene that is not a sample opens as authored).
inline float SampleOpenYawRad(const char *path) {
	if (path == nullptr) return 0.0f;
	const char *name = path;
	for (const char *p = path; *p; ++p) {
		if (*p == '/' || *p == '\\') name = p + 1;
	}
	for (const SampleSplat &s : kSampleSplats) {
		const char *a = s.file, *b = name;
		while (*a && *a == *b) { ++a; ++b; }
		if (*a == 0 && *b == 0) return s.open_yaw_deg * 0.01745329252f;
	}
	return 0.0f;
}

} // namespace gsbrowser
