// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for gs_render_quality.h: the automatic render scale over
 *         window sizes (monotonic, the floor, the 4K full-screen target), the
 *         level names, and the settings text + file. No Vulkan: one console
 *         exe, exit 0 = every case passed.
 */

#include "gs_render_quality.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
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

bool Near(float a, float b, float tol) { return std::fabs(a - b) <= tol; }

std::string Fmt(const char* f, double a, double b = 0, double c = 0)
{
    char buf[160];
    std::snprintf(buf, sizeof(buf), f, a, b, c);
    return buf;
}

const GsRenderQuality kAll[] = {GsRenderQuality::Full, GsRenderQuality::Balanced, GsRenderQuality::Performance};

}  // namespace

int main()
{
    std::printf("Full is always 1\n");
    for (uint32_t w : {1u, 640u, 1920u, 3840u, 7680u, 15360u}) {
        Check(gsRenderQualityScale(GsRenderQuality::Full, w, w * 9 / 16 + 1) == 1.0f, Fmt("Full at %.0f wide = 1", w));
    }

    std::printf("Balanced: windows untouched, 4K full screen ~0.6\n");
    // One view of a windowed 1280x720 / 1920x1080 in a 2-view 3D mode (half by half).
    Check(gsRenderQualityScale(GsRenderQuality::Balanced, 640, 360) == 1.0f, "640x360 view (1280x720 window) = 1");
    Check(gsRenderQualityScale(GsRenderQuality::Balanced, 960, 540) == 1.0f, "960x540 view (1920x1080 window) = 1");
    // One view of a full-screen 3840x2160 panel, the case measured at 0.6.
    const float b4k = gsRenderQualityScale(GsRenderQuality::Balanced, 1920, 1080);
    Check(Near(b4k, 0.60f, 0.011f), Fmt("1920x1080 view (4K full screen) = %.2f, ~0.60", b4k));
    // A 2D (1-view) full-screen 4K: much bigger view, clamps at the floor.
    Check(gsRenderQualityScale(GsRenderQuality::Balanced, 3840, 2160) == gsRenderQualityFloor(GsRenderQuality::Balanced),
          "3840x2160 view (2D 4K) = the floor");
    Check(gsRenderQualityScale(GsRenderQuality::Balanced, 7680, 4320) == 0.60f, "8K view = the 0.60 floor");
    const float b1440 = gsRenderQualityScale(GsRenderQuality::Balanced, 1280, 1440);
    Check(b1440 > 0.6f && b1440 < 1.0f, Fmt("1280x1440 view sits between floor and 1 (%.2f)", b1440));

    std::printf("Performance\n");
    const float p4k = gsRenderQualityScale(GsRenderQuality::Performance, 1920, 1080);
    Check(p4k == 0.50f, Fmt("1920x1080 view = the 0.50 floor (%.2f)", p4k));
    Check(gsRenderQualityScale(GsRenderQuality::Performance, 640, 360) == 1.0f, "640x360 view = 1");

    std::printf("monotonic + floor + ordering over a sweep of view sizes\n");
    for (GsRenderQuality q : kAll) {
        float prev = 2.0f;
        bool mono = true, floorOk = true, range = true;
        const float fl = gsRenderQualityFloor(q);
        for (uint32_t w = 16; w <= 16384; w += 16) {
            const uint32_t h = w * 9 / 16 + 1;
            const float s = gsRenderQualityScale(q, w, h);
            if (s > prev + 1e-6f) mono = false;
            if (s < fl - 1e-6f) floorOk = false;
            if (!(s > 0.0f && s <= 1.0f)) range = false;
            prev = s;
        }
        const std::string n = gsRenderQualityLabel(q);
        Check(mono, n + ": never rises as the view grows");
        Check(floorOk, n + ": never below its floor");
        Check(range, n + ": always in (0, 1]");
    }
    {
        bool ordered = true;
        for (uint32_t w = 16; w <= 16384; w += 16) {
            const uint32_t h = w * 9 / 16 + 1;
            const float f = gsRenderQualityScale(GsRenderQuality::Full, w, h);
            const float b = gsRenderQualityScale(GsRenderQuality::Balanced, w, h);
            const float p = gsRenderQualityScale(GsRenderQuality::Performance, w, h);
            if (!(f >= b && b >= p)) ordered = false;
        }
        Check(ordered, "Full >= Balanced >= Performance at every size");
    }

    std::printf("gsAutoRenderScale directly\n");
    Check(gsAutoRenderScale(1000, 1000, 1.0e6, 0.5f) == 1.0f, "exactly at the budget = 1");
    Check(gsAutoRenderScale(2000, 2000, 1.0e6, 0.1f) == 0.5f, "4x the budget = 0.5");
    Check(gsAutoRenderScale(2000, 2000, 1.0e6, 0.7f) == 0.7f, "floor above the rule wins");
    Check(gsAutoRenderScale(0, 0, 1.0e6, 0.5f) == 1.0f, "empty view = 1");
    {
        // The rendered pixel count lands on the budget (until the floor).
        const float s = gsAutoRenderScale(3000, 2000, 1.5e6, 0.1f);
        const double px = (3000.0 * s) * (2000.0 * s);
        Check(std::fabs(px - 1.5e6) / 1.5e6 < 0.02, Fmt("renders ~the budget (%.0f px of 1.5e6)", px));
    }

    std::printf("names\n");
    for (GsRenderQuality q : kAll) {
        GsRenderQuality back = GsRenderQuality::Full;
        Check(gsParseRenderQuality(gsRenderQualityName(q), back) && back == q,
              std::string("round trip ") + gsRenderQualityName(q));
    }
    GsRenderQuality q = GsRenderQuality::Full;
    Check(gsParseRenderQuality(" Balanced ", q) && q == GsRenderQuality::Balanced, "case + blanks");
    q = GsRenderQuality::Performance;
    Check(!gsParseRenderQuality("ultra", q) && q == GsRenderQuality::Performance, "unknown: false, untouched");
    Check(!gsParseRenderQuality(nullptr, q), "null: false");
    Check(gsNextRenderQuality(GsRenderQuality::Full) == GsRenderQuality::Balanced &&
              gsNextRenderQuality(GsRenderQuality::Balanced) == GsRenderQuality::Performance &&
              gsNextRenderQuality(GsRenderQuality::Performance) == GsRenderQuality::Full,
          "the key cycles Full -> Balanced -> Performance -> Full");

    std::printf("settings text\n");
    std::string v;
    Check(gsSettingsGet("a=1\nrender_quality = balanced \n", "render_quality", v) && v == "balanced", "get, trimmed");
    Check(!gsSettingsGet("# render_quality=full\n", "render_quality", v), "a comment is not a value");
    Check(!gsSettingsGet("render_qualityx=full\n", "render_quality", v), "a longer key is not the key");
    Check(gsSettingsSet("", "render_quality", "full") == "render_quality=full\n", "set into empty text");
    Check(gsSettingsSet("x=1\r\nrender_quality=full\ny=2", "render_quality", "performance") ==
              "x=1\nrender_quality=performance\ny=2\n",
          "set keeps the other lines, in order");
    Check(gsSettingsSet("render_quality=full\nrender_quality=balanced\n", "render_quality", "performance") ==
              "render_quality=performance\n",
          "set drops a later duplicate");

    std::printf("settings file\n");
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "gs_render_quality_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    const std::string path = (dir / "sub" / "viewer.txt").string();
    Check(gsLoadRenderQuality(path, GsRenderQuality::Balanced) == GsRenderQuality::Balanced, "no file: the default");
    {
        std::filesystem::create_directories(dir / "sub", ec);
        std::ofstream(path) << "other=keep\n";
    }
    Check(gsSaveRenderQuality(path, GsRenderQuality::Performance), "save");
    Check(gsLoadRenderQuality(path, GsRenderQuality::Full) == GsRenderQuality::Performance, "load what was saved");
    {
        std::ifstream in(path);
        std::stringstream ss;
        ss << in.rdbuf();
        Check(ss.str() == "other=keep\nrender_quality=performance\n", "an unrelated line survives a save");
    }
    {
        std::ofstream(path) << "render_quality=ultra\n";
    }
    Check(gsLoadRenderQuality(path, GsRenderQuality::Balanced) == GsRenderQuality::Balanced, "a bad value: the default");
    Check(gsSaveRenderQuality((dir / "new" / "deeper" / "viewer.txt").string(), GsRenderQuality::Full),
          "save creates the directory");
    Check(!gsSaveRenderQuality("", GsRenderQuality::Full), "no path: false");
    std::filesystem::remove_all(dir, ec);

    std::printf("cycler\n");
    {
        GsRenderQualityCycler c;
        GsRenderQuality cq = GsRenderQuality::Full;
        std::string line;
        Check(!c.tick(0.0, cq, line) && !c.tick(100.0, cq, line) && cq == GsRenderQuality::Full,
              "unarmed: never fires");
        c.periodS = 2.0;
        bool fired = false;
        int steps = 0;
        for (int f = 0; f <= 60; f++) {  // 60 frames over 2 s = 30 fps
            fired = c.tick(f / 30.0, cq, line);
            if (fired) ++steps;
        }
        Check(steps == 1 && cq == GsRenderQuality::Balanced, "fires once per period and steps the level");
        Check(line.find("Full averaged 30.0 fps") != std::string::npos && line.find("now Balanced") != std::string::npos,
              "the line reports the level it left and its frame rate: " + line);
    }

    std::printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
