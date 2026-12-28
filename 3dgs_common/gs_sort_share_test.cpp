// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//! @file  gs_sort_share.h: the guard, and that an order it lets through really
//!        is back to front for the second view. CPU only; exit 0 = pass.

#include "gs_sort_share.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <numeric>
#include <random>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const char* what)
{
    ++g_checks;
    if (!ok) ++g_failures;
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
}

struct View {
    float m[16];
};

//! The view matrix of a camera at (x, y, z), turned by yaw then pitch, times `scale`.
View MakeView(float x, float y, float z, float yaw = 0.0f, float pitch = 0.0f, float scale = 1.0f)
{
    const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
    const float right[3] = {cy, 0.0f, -sy};
    const float up[3] = {sy * sp, cp, cy * sp};
    const float back[3] = {sy * cp, -sp, cy * cp};
    const float* rows[3] = {right, up, back};
    View v{};
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) v.m[c * 4 + r] = scale * rows[r][c];
        v.m[12 + r] = -scale * (rows[r][0] * x + rows[r][1] * y + rows[r][2] * z);
    }
    v.m[15] = 1.0f;
    return v;
}

float Depth(const View& v, const float p[3])
{
    return -(v.m[2] * p[0] + v.m[6] * p[1] + v.m[10] * p[2] + v.m[14]);
}

//! splat_keys.comp with KEY_ORDER_CULLED: the key comes from depth, culled or not.
uint32_t Key(float depth, float lo, float hi)
{
    return 65535u - (uint32_t)std::clamp((depth - lo) * 65535.0f / (hi - lo), 0.0f, 65535.0f);
}

bool Share(const View& a, const View& b, float lo, float hi, float shift = 0.0f)
{
    return gsCanShareSort(gsSortViewOf(a.m, lo, hi), gsSortViewOf(b.m, lo + shift, hi + shift));
}

}  // namespace

int main()
{
    std::printf("guard\n");
    const View left = MakeView(-0.03f, 0.0f, 0.6f);
    const View right = MakeView(0.03f, 0.0f, 0.6f);
    Check(Share(left, right, 0.3f, 1.5f), "two eyes side by side share");
    Check(Share(left, left, 0.3f, 1.5f), "a view shares with itself");
    Check(Share(MakeView(-0.03f, 0.01f, 0.6f, 0.7f, -0.4f), MakeView(0.03f, -0.01f, 0.6f, 0.7f, -0.4f), 0.3f, 1.5f),
          "a turned pair shares");
    Check(Share(left, MakeView(0.03f, 0.0f, 0.9f), 0.3f, 1.5f, 0.3f),
          "an eye further back shares when its window moves with it");
    Check(!Share(left, MakeView(0.03f, 0.0f, 0.9f), 0.3f, 1.5f),
          "an eye further back does not when its window reaches out of the first one's");
    Check(Share(left, MakeView(0.03f, 0.0f, 0.6f, 1.0e-4f), 0.3f, 1.5f), "a rounding-size turn shares");
    Check(!Share(left, MakeView(0.03f, 0.0f, 0.6f, 0.02f), 0.3f, 1.5f), "a toed-in eye does not (yaw)");
    Check(!Share(left, MakeView(0.03f, 0.0f, 0.6f, 0.0f, 0.02f), 0.3f, 1.5f), "a toed-in eye does not (pitch)");
    Check(!Share(left, MakeView(0.03f, 0.0f, 0.6f, 3.14159265f), 0.3f, 1.5f), "opposite views do not");
    Check(gsCanShareSort(gsSortViewOf(left.m, 0.3f, 1.5f),
                         gsSortViewOf(MakeView(0.03f, 0.0f, 0.6f, 0.0f, 0.0f, 4.0f).m, 1.2f, 6.0f)),
          "a scaled view matrix is measured in the same units");
    View bad{};
    Check(!Share(left, bad, 0.3f, 1.5f), "a degenerate matrix does not");
    bad = left;
    bad.m[14] = NAN;
    Check(!Share(bad, left, 0.3f, 1.5f), "a NaN matrix does not");
    Check(!gsCanShareSort(GsSortView{}, gsSortViewOf(left.m, 0.3f, 1.5f)), "nothing sorted yet: does not");

    std::printf("order\n");
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> u(-0.5f, 0.5f);
    std::vector<float> pts(3 * 20000);
    for (float& f : pts) f = u(rng);
    const size_t n = pts.size() / 3;
    for (int turned = 0; turned < 2; turned++) {
        const float yaw = turned ? 0.6f : 0.0f, pitch = turned ? 0.3f : 0.0f;
        // The second eye is also a little closer to the scene (a turned head).
        const View a = MakeView(-0.03f, 0.0f, 1.2f, yaw, pitch);
        const View b = MakeView(0.03f, 0.005f, turned ? 1.14f : 1.19f, yaw, pitch);
        // A far cut at the same distance from each eye: the closer eye sees past the other's.
        const float farCut = 1.2f;
        Check(Share(a, b, 0.1f, farCut), turned ? "turned pair is let through" : "straight pair is let through");
        float lo = 0.1f, hi = farCut;
        gsPadSortWindow(lo, hi);
        std::vector<uint32_t> order(n);
        std::iota(order.begin(), order.end(), 0u);
        std::stable_sort(order.begin(), order.end(), [&](uint32_t i, uint32_t j) {
            return Key(Depth(a, &pts[3 * i]), lo, hi) < Key(Depth(a, &pts[3 * j]), lo, hi);
        });
        // One key step of the window is the resolution of the per-view sort too.
        const float step = (hi - lo) / 65535.0f;
        float worst = 0.0f, nearest = 1.0e9f;
        for (uint32_t i : order) {
            const float d = Depth(b, &pts[3 * i]);
            if (d > farCut) continue;  // the second eye culls it
            worst = std::max(worst, d - nearest);
            nearest = std::min(nearest, d);
        }
        Check(worst <= 2.0f * step, "the first eye's order is back to front for what the second draws, to a key step");

        // A splat the cut takes from the first eye only must still come before
        // everything nearer when the second draws it.
        bool ok = true;
        size_t between = 0;
        size_t firstNear = n;
        for (size_t r = 0; r < n; r++) {
            const float* p = &pts[3 * order[r]];
            if (firstNear == n && Depth(a, p) < farCut - 0.05f) firstNear = r;
            if (Depth(a, p) > farCut && Depth(b, p) <= farCut) {
                between++;
                ok = ok && firstNear == n;
            }
        }
        Check(between > 0 && ok, "a splat only the first eye culls keeps its place in the order");
    }

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
