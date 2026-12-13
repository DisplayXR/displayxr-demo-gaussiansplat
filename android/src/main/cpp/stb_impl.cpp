// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// stb_image implementation TU. The Library's thumbnails (3dgs_common/browser/
// splat_provider.cpp) decode with stbi_*; on desktop the implementation comes from
// displayxr::common, which the Android leg doesn't link, so it is defined here once.
// stb_image.h is displayxr-common's (common/, on the include path).
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "stb_image.h"
