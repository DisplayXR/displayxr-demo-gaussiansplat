// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// stb_image implementation TU for the Linux leg. The Library's thumbnails
// (3dgs_common/browser/splat_provider.cpp) decode with stbi_*; displayxr-common
// defines the implementation for its Windows and macOS builds only, so the Linux
// leg defines it here once. stb_image.h is displayxr-common's (common/).
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "stb_image.h"
