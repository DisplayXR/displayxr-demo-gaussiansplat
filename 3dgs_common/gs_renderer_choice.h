// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The splat-renderer decision as a pure function: which of the two
 *         renderers a GPU gets, given its vendor, the DXR_GS_RENDERER override
 *         and whether it has what the graphics renderer needs.
 *
 * No Vulkan here, so gs_renderer_choice_test can check every rule without a
 * device. GsAutoRenderer (gs_auto_renderer.cpp) queries the device and calls
 * gsChooseRendererKindFor().
 *
 * The rules, in order:
 *   1. DXR_GS_RENDERER=compute               -> compute
 *   2. DXR_GS_RENDERER=graphics              -> graphics, unless the GPU lacks
 *                                               something it needs (-> compute)
 *   3. the GPU lacks something graphics needs -> compute
 *   4. anything else                          -> graphics
 *
 * Rule 4 used to be "tile-based vendor -> graphics, anything else -> compute".
 * Measured on a desktop GPU (an immediate-mode one), the graphics renderer
 * holds the frame cap in a window where the compute one does not, and matches
 * or beats it full screen on the large scenes, with the same pictures. So the
 * graphics renderer is the default for every vendor now; the compute one stays
 * one variable away (DXR_GS_RENDERER=compute) for A/B and as the fallback.
 * The reason string still names a tile-based vendor, so a log says which GPU
 * class it was.
 */
#pragma once

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>

enum class GsRendererKind { Compute, Graphics };

//! "compute" / "graphics".
inline const char* gsRendererKindName(GsRendererKind kind)
{
    return kind == GsRendererKind::Graphics ? "graphics" : "compute";
}

//! The tile-based (deferred) GPU vendors' names, nullptr for any other id.
inline const char* gsTileBasedVendorName(uint32_t vendorID)
{
    switch (vendorID) {
    case 0x5143: return "Qualcomm";
    case 0x106B: return "Apple";
    case 0x13B5: return "ARM";
    case 0x1010: return "Imagination";
    default:     return nullptr;
    }
}

//! True for the GPU vendors whose hardware is tile-based (deferred) rendering.
inline bool gsIsTileBasedGpuVendor(uint32_t vendorID)
{
    return gsTileBasedVendorName(vendorID) != nullptr;
}

namespace gsdetail {
inline bool equalsNoCase(const char* a, const char* b)
{
    for (; *a && *b; ++a, ++b) {
        if (std::tolower((unsigned char)*a) != std::tolower((unsigned char)*b)) return false;
    }
    return *a == *b;
}
}  // namespace gsdetail

/*!
 * Pick the renderer.
 *
 * @param vendorID          VkPhysicalDeviceProperties::vendorID.
 * @param gpu               a short description of the device for the reason
 *                          string ("GPU 'name', vendor 0x10DE"); may be empty.
 * @param envOverride       DXR_GS_RENDERER (nullptr / empty / unrecognised =
 *                          no override).
 * @param graphicsMissing   the first thing this device lacks that the graphics
 *                          renderer needs, or nullptr when it has everything.
 * @param outWhy            one human-readable line: the rule that decided.
 */
inline GsRendererKind gsChooseRendererKindFor(uint32_t vendorID,
                                              const std::string& gpu,
                                              const char* envOverride,
                                              const char* graphicsMissing,
                                              std::string& outWhy)
{
    const char* tb = gsTileBasedVendorName(vendorID);
    const std::string dev = gpu + (tb ? std::string(" (tile-based: ") + tb + ")" : std::string());

    outWhy.clear();
    if (envOverride && *envOverride) {
        const bool wantGraphics = gsdetail::equalsNoCase(envOverride, "graphics");
        if (wantGraphics || gsdetail::equalsNoCase(envOverride, "compute")) {
            if (wantGraphics && graphicsMissing) {
                outWhy = std::string("DXR_GS_RENDERER=") + envOverride +
                         " override refused: the graphics renderer needs " + graphicsMissing +
                         ", which this GPU lacks; " + dev;
                return GsRendererKind::Compute;
            }
            outWhy = std::string("DXR_GS_RENDERER=") + envOverride + " override; " + dev;
            return wantGraphics ? GsRendererKind::Graphics : GsRendererKind::Compute;
        }
        // Unrecognised: fall through to the GPU rules, and say so.
        outWhy = std::string("DXR_GS_RENDERER='") + envOverride +
                 "' not recognised (compute|graphics), ignored; ";
    }

    if (graphicsMissing) {
        outWhy += std::string("the graphics renderer needs ") + graphicsMissing +
                  ", which this GPU lacks; " + dev;
        return GsRendererKind::Compute;
    }
    outWhy += std::string("default; DXR_GS_RENDERER=compute selects the compute renderer; ") + dev;
    return GsRendererKind::Graphics;
}
