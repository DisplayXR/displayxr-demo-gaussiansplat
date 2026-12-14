// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for gs_renderer_choice.h: which splat renderer a GPU gets
 *         from its vendor, DXR_GS_RENDERER and a missing capability. No
 *         Vulkan: one console exe, exit 0 = every case passed.
 */

#include "gs_renderer_choice.h"

#include <cstdio>
#include <string>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const std::string& what)
{
    ++g_checks;
    std::printf("  %s  %s\n", cond ? "ok  " : "FAIL", what.c_str());
    if (!cond) ++g_failures;
}

bool Has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

GsRendererKind Pick(uint32_t vendor, const char* env, const char* missing, std::string* why = nullptr)
{
    std::string w;
    const GsRendererKind k = gsChooseRendererKindFor(vendor, "GPU 'test'", env, missing, w);
    if (why) *why = w;
    return k;
}

constexpr uint32_t kDesktop10DE = 0x10DE, kDesktop1002 = 0x1002, kDesktop8086 = 0x8086, kTile5143 = 0x5143,
                   kTile106B = 0x106B, kTile13B5 = 0x13B5, kTile1010 = 0x1010, kSoftware10005 = 0x10005, kUnknown = 0;

}  // namespace

int main()
{
    std::printf("default (no override, nothing missing): graphics on every vendor\n");
    for (uint32_t v : {kDesktop10DE, kDesktop1002, kDesktop8086, kTile5143, kTile106B, kTile13B5, kTile1010, kSoftware10005, kUnknown}) {
        char what[96];
        std::snprintf(what, sizeof(what), "vendor 0x%04X -> graphics", v);
        Check(Pick(v, nullptr, nullptr) == GsRendererKind::Graphics, what);
    }
    Check(Pick(kDesktop10DE, "", nullptr) == GsRendererKind::Graphics, "empty override = no override");

    std::printf("override\n");
    Check(Pick(kDesktop10DE, "compute", nullptr) == GsRendererKind::Compute, "DXR_GS_RENDERER=compute on a desktop GPU");
    Check(Pick(kTile5143, "compute", nullptr) == GsRendererKind::Compute, "DXR_GS_RENDERER=compute on a tile-based GPU");
    Check(Pick(kDesktop10DE, "COMPUTE", nullptr) == GsRendererKind::Compute, "override is case-insensitive");
    Check(Pick(kDesktop10DE, "graphics", nullptr) == GsRendererKind::Graphics, "DXR_GS_RENDERER=graphics");
    Check(Pick(kDesktop8086, "Graphics", nullptr) == GsRendererKind::Graphics, "DXR_GS_RENDERER=Graphics");
    std::string why;
    Check(Pick(kDesktop10DE, "fast", nullptr, &why) == GsRendererKind::Graphics, "unrecognised override -> the default");
    Check(Has(why, "not recognised"), "  ...and the reason says it was ignored");
    Check(Pick(kDesktop10DE, "computer", nullptr) == GsRendererKind::Graphics, "a prefix of nothing is no match");

    std::printf("capability fallback\n");
    Check(Pick(kDesktop8086, nullptr, "blending into R8G8B8A8_UNORM", &why) == GsRendererKind::Compute,
          "missing capability -> compute");
    Check(Has(why, "blending into R8G8B8A8_UNORM") && Has(why, "lacks"), "  ...and the reason names it");
    Check(Pick(kTile5143, nullptr, "x") == GsRendererKind::Compute, "missing capability beats a tile-based vendor");
    Check(Pick(kDesktop1002, "graphics", "x", &why) == GsRendererKind::Compute,
          "missing capability refuses DXR_GS_RENDERER=graphics");
    Check(Has(why, "refused"), "  ...and the reason says the override was refused");
    Check(Pick(kDesktop1002, "compute", "x") == GsRendererKind::Compute, "missing capability + compute override -> compute");
    Check(Pick(kDesktop1002, "junk", "x") == GsRendererKind::Compute, "missing capability + junk override -> compute");

    std::printf("reason strings\n");
    Pick(kTile5143, nullptr, nullptr, &why);
    Check(Has(why, "tile-based") && Has(why, "Qualcomm"), "a tile-based vendor is named");
    Pick(kDesktop10DE, nullptr, nullptr, &why);
    Check(!Has(why, "tile-based") && Has(why, "GPU 'test'"), "a desktop GPU is described, not called tile-based");
    Pick(kDesktop10DE, "compute", nullptr, &why);
    Check(Has(why, "DXR_GS_RENDERER=compute override"), "the override is named");

    std::printf("helpers\n");
    Check(gsIsTileBasedGpuVendor(kTile106B) && gsIsTileBasedGpuVendor(kTile13B5) && gsIsTileBasedGpuVendor(kTile1010) &&
              gsIsTileBasedGpuVendor(kTile5143),
          "the four tile-based vendors");
    Check(!gsIsTileBasedGpuVendor(kDesktop10DE) && !gsIsTileBasedGpuVendor(kDesktop1002) && !gsIsTileBasedGpuVendor(kDesktop8086),
          "desktop vendors are not tile-based");
    Check(std::string(gsRendererKindName(GsRendererKind::Graphics)) == "graphics" &&
              std::string(gsRendererKindName(GsRendererKind::Compute)) == "compute",
          "kind names");

    std::printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
