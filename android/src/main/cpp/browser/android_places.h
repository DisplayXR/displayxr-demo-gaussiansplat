// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The Android Library's places: Samples (the APK's bundled scenes), Recent (scenes the user
// opened, newest first) and the folders the user added with "Add folder..." (document
// trees, ACTION_OPEN_DOCUMENT_TREE). The same sources, tags and limits as the desktop's
// (desktop_places.h); what differs is where they come from: Recent and the folders are kept
// by the Kotlin side (SceneLibrary.kt: persisted URI permissions, the scan of each tree, the
// copies in the app's cache), which this catalog asks for a listing each time the Library
// opens, on the provider's own thread.
//
// A listing is plain text, one line per row, fields split by tabs (names have no tabs or
// line breaks; SceneLibrary takes them out):
//   R <uri> <size> <mtime ms> <name>               a Recent scene
//   F <available 0|1> <name>                       a folder (in the order they were added)
//   S <uri> <size> <mtime ms> <name>               a scene in the last folder
// The uris are document URIs ("content://..."); a pick hands one back, and the leg asks the
// Kotlin side to copy it into the cache and open it. Each scene's thumbnail is looked up by
// ThumbnailKey(uri, size, mtime) (library_cache.h), the key the leg writes it under.
#pragma once

#include "splat_provider.h"

#include <jni.h>

#include <string>
#include <vector>

namespace gsbrowser {

// Parse a listing (the format above) into entries and sources, after the Samples. Pure: no
// JNI, no files but the thumbnails' existence checks in `thumbsDir` ("" = none).
void ParseAndroidListing(const std::string &listing, const std::string &thumbsDir,
                         std::vector<SplatEntry> &entries, std::vector<dxr::browser::Source> &sources);

// The catalog: the Samples, then whatever SceneLibrary.libraryListing() returns. `vm` and
// `activity` (a global reference the caller keeps alive) reach the Kotlin side from the
// provider's thread.
Catalog AndroidPlacesCatalog(JavaVM *vm, jobject activity, std::string thumbsDir);

// Call a void (I) method of the activity from any thread (attaches and detaches when the
// thread was not attached). False if it could not.
bool CallActivityIntMethod(JavaVM *vm, jobject activity, const char *name, int value);
// The same for a void (String) method.
bool CallActivityStringMethod(JavaVM *vm, jobject activity, const char *name, const std::string &value);

// Is `uri` a document URI (a scene the Kotlin side copies before it opens)?
bool IsDocumentUri(const std::string &uri);

} // namespace gsbrowser
