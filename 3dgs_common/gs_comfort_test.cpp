// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The display rig's comfort rule (gs_comfort.h): synthetic scenes with a
 *         known answer. With scene files as arguments it prints the rule's result
 *         for each scene's opening view instead (no GPU, window or runtime).
 */
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "browser/sample_splats.h"
#include "gs_comfort.h"
#include "gs_scene_fit.h"
#include "gs_scene_loader.h"
#include "gs_sog_loader.h"
#include "gs_spz_loader.h"
#include "gs_viewpoints.h"

namespace {

int g_failed = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); g_failed++; } } while (0)

constexpr float H = 0.194f, N = 0.6f;

//! A wall of gaussians across the picture at `z` (the display is at 0, the eye at +D),
//! between x0 and x1 (in display heights at that depth's own scale).
void Wall(std::vector<GsVertex>& out, float z, float x0, float x1, float alpha, int perUnit, float D,
          bool plain = false) {
    const float k = (D - z) / D, step = 1.0f / (float)perUnit;
    for (float x = x0; x < x1; x += step) {
        for (float y = -0.55f; y < 0.55f; y += step) {
            GsVertex v;
            std::memset(&v, 0, sizeof(v));
            v.position[0] = x * k; v.position[1] = y * k; v.position[2] = z; v.position[3] = 1.0f;
            v.scale_opacity[0] = v.scale_opacity[1] = step * k; v.scale_opacity[2] = 0.01f * step * k;
            v.scale_opacity[3] = alpha;
            v.rotation[0] = 1.0f;
            const bool dark = !plain && ((int)std::floor((x + 10.0f) * 12.0f) & 1) != 0;  // stripes
            for (int k = 0; k < 3; k++) v.sh[k] = dark ? -1.0f : 1.0f;
            out.push_back(v);
        }
    }
}

GsComfortResult Run(const std::vector<GsVertex>& v, float limit = 1.0f, float scale = 1.0f) {
    GsComfortView view;
    view.vHeight = scale;
    view.displayHeightM = H;
    view.nominalDistanceM = N;
    return GsDisplayRigComfort(GsSampleDepth(v), view, limit);
}

int SelfTest() {
    const float D = N / H;
    std::vector<GsVertex> v;
    CHECK(Run(v).factor == 1.0f && !Run(v).valid);
    Wall(v, 0.0f, -1.0f, 1.0f, 0.9f, 60, D);
    CHECK(Run(v).valid && Run(v).factor == 1.0f);  // everything at the display

    // A background ten display heights back: over the limit, brought exactly to it.
    std::vector<GsVertex> far;
    Wall(far, -10.0f, -1.0f, 1.0f, 0.9f, 60, D);
    GsComfortResult r = Run(far);
    const float deg = 0.063f * 10.0f / (D + 10.0f) / N * 57.2957795f;
    CHECK(std::fabs(r.backgroundM - 10.0f) < 0.05f);
    CHECK(std::fabs(r.separationDeg - deg) < 0.02f);
    CHECK(std::fabs(r.factor * r.separationDeg - 1.0f) < 1e-3f);
    CHECK(Run(far, 100.0f).factor == 1.0f);
    CHECK(Run(far, 0.01f).factor == kGsComfortMinFactor);

    // The default limit is the runtime's and the web SDK's Shibata curve.
    CHECK(std::fabs(GsComfortFarDioptres(0.4f) - 0.728f) < 1e-3f);
    CHECK(std::fabs(GsComfortFarDioptres(0.6f) - 0.632f) < 1e-3f);
    CHECK(std::fabs(GsComfortFarDioptres(1.0f) - 0.556f) < 1e-3f);
    CHECK(std::isinf(GsComfortFarDioptres(3.0f)));
    CHECK(GsComfortFarDioptres(0.0f) == GsComfortFarDioptres(0.6f));
    // A background at (nearly) infinity is 1/N away, so the factor there is limit * N.
    for (const float n : {0.6f, 1.0f, 2.0f, 3.0f}) {
        for (const float h : {0.194f, 0.8f}) {
            std::vector<GsVertex> inf;
            Wall(inf, -3000.0f * n / h, -1.0f, 1.0f, 0.9f, 60, n / h);
            GsComfortView view;
            view.vHeight = 1.0f; view.displayHeightM = h; view.nominalDistanceM = n;
            const float want = std::min(1.0f, GsComfortFarDioptres(n) * n);
            CHECK(std::fabs(GsDisplayRigComfort(GsSampleDepth(inf), view).factor - want) < 2e-3f);
        }
    }

    // The same scene in other units: the same factor.
    std::vector<GsVertex> big = far;
    for (GsVertex& g : big) for (int k = 0; k < 3; k++) { g.position[k] *= 50.0f; g.scale_opacity[k] *= 50.0f; }
    CHECK(std::fabs(Run(big, 1.0f, 50.0f).factor - r.factor) < 1e-3f);

    // Hidden behind a full wall, it does not count; seen beside half a wall, it does;
    // in a sliver at the edge, it does not.
    std::vector<GsVertex> hidden = far, half = far, sliver = far;
    Wall(hidden, 0.0f, -1.0f, 1.0f, 0.9f, 60, D);
    Wall(half, 0.0f, -1.0f, 0.0f, 0.9f, 60, D);
    Wall(sliver, 0.0f, -1.0f, 0.86f, 0.9f, 60, D);
    CHECK(Run(hidden).factor == 1.0f);
    CHECK(std::fabs(Run(half).factor - r.factor) < 0.02f);
    CHECK(Run(sliver).factor == 1.0f);

    // A blank background has nothing to see double; blank beside a striped one, the
    // striped one decides.
    std::vector<GsVertex> blank, both;
    Wall(blank, -10.0f, -1.0f, 1.0f, 0.9f, 60, D, true);
    Wall(both, -1.0f, -1.0f, 0.0f, 0.9f, 60, D);
    Wall(both, -10.0f, 0.02f, 1.0f, 0.9f, 60, D, true);
    CHECK(Run(blank).factor == 1.0f);
    CHECK(std::fabs(Run(both).backgroundM - 1.0f) < 0.05f);

    // Thin haze in front of it does not hide it.
    std::vector<GsVertex> haze = far;
    Wall(haze, 0.0f, -1.0f, 1.0f, 0.02f, 60, D);
    CHECK(std::fabs(Run(haze).factor - r.factor) < 0.02f);

    // A wall made of a few large opaque gaussians hides it.
    std::vector<GsVertex> coarse = far;
    Wall(coarse, 0.0f, -1.0f, 1.0f, 0.98f, 8, D);
    CHECK(Run(coarse).factor == 1.0f);

    // More gaussians than the sample holds: the same answer.
    std::vector<GsVertex> dense;
    Wall(dense, -10.0f, -1.0f, 1.0f, 0.5f, 420, D);
    Wall(dense, 0.0f, -1.0f, 0.0f, 0.5f, 300, D);
    CHECK(dense.size() > 300000 && GsSampleDepth(dense).size() <= 100001);
    CHECK(std::fabs(Run(dense).factor - r.factor) < 0.02f);

    std::printf(g_failed ? "gs_comfort_test: %d failed\n" : "gs_comfort_test: all passed\n", g_failed);
    return g_failed ? 1 : 0;
}

bool EndsWith(const std::string& s, const char* e) {
    const size_t n = std::strlen(e);
    return s.size() >= n && s.compare(s.size() - n, n, e) == 0;
}

int Report(const std::string& path) {
    std::vector<GsVertex> v;
    std::string err;
    SogFileInfo info;
    GsSceneCamera cam;
    bool ok = false;
    if (EndsWith(path, ".sog")) ok = ParseSogFile(path.c_str(), v, &info, &cam);
    else if (EndsWith(path, ".spz")) ok = ParseSpzFile(path.c_str(), v);
    else ok = ParsePlyFile(path.c_str(), v, &err);
    if (!ok || v.empty()) { std::printf("FAIL %s: %s\n", path.c_str(), err.c_str()); return 1; }

    GsComfortView view;
    view.displayHeightM = H;
    view.nominalDistanceM = N;
    GsDisplayViewPose dv;
    const char* how = "auto-fit";
    if (GsDisplayRigPlacement(cam, true, H, N, dv)) {
        how = "own view";
        for (int k = 0; k < 3; k++) view.center[k] = dv.center[k];
        view.yaw = dv.yaw; view.pitch = dv.pitch; view.vHeight = dv.vHeight;
    } else {
        const GsFitBounds b = GsResolveFitBounds(v.data(), v.size(), 64u);
        for (int k = 0; k < 3; k++) view.center[k] = b.center[k];
        // A bundled sample may open turned, which changes what lies behind it.
        view.yaw = gsbrowser::SampleOpenYawRad(path.substr(path.find_last_of("/\\") + 1).c_str());
        view.vHeight = GsFitFrameEx(b, 1280.0f, 720.0f, 0.88f, view.yaw, 0.0f, GsFitComfort()).vHeightFlat;  // the viewer's default
    }
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<GsDepthSample> s = GsSampleDepth(v);
    const auto t1 = std::chrono::steady_clock::now();
    const GsComfortResult r = GsDisplayRigComfort(s, view, 1.0f);
    const auto t2 = std::chrono::steady_clock::now();
    const auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    std::printf("%s (%s): vHeight %.2f, background %.2f behind, %.2f deg, detail %.0f%% -> factor "
                "%.2f at 1.0, %.2f at 1.5 deg, %.2f by the rule; sample %.0f ms, rule %.0f ms\n",
                path.c_str(), how, view.vHeight, r.backgroundM, r.separationDeg, r.detail * 100.0f, r.factor,
                GsDisplayRigComfort(s, view, 1.5f).factor, GsDisplayRigComfort(s, view).factor,
                ms(t0, t1), ms(t1, t2));
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return SelfTest();
    int failed = 0;
    for (int i = 1; i < argc; i++) failed += Report(argv[i]);
    return failed ? 1 : 0;
}
