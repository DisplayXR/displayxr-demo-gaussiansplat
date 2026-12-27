// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0

#include "gs_comfort.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>

#include "gs_scene_loader.h"
#include "gs_viewpoints.h"  // GsQuatFromYawPitch

namespace {

constexpr size_t kBiggest = 40000;    // kept each for itself
constexpr size_t kStrided = 60000;    // standing in for the rest
constexpr int kCols = 96, kRows = 54;
constexpr float kIpdM = 0.063f;
constexpr float kRadToDeg = 57.2957795f;
constexpr float kPi = 3.14159265f;
constexpr float kHalfOpaque = 0.6931f;  // optical depth where half the light is gone
constexpr float kClosed = 3.0f;         // ... and where nothing behind matters
constexpr float kDetailLuma = 0.04f;    // brightness step between neighbouring cells
constexpr float kSameSurface = 0.1f;    // ... whose separations differ less than this (of the eye spacing)

float Sigma(const GsVertex& v) {
    const float a = v.scale_opacity[0], b = v.scale_opacity[1], c = v.scale_opacity[2];
    const float smallest = std::min(a, std::min(b, c));
    if (!(smallest > 0.0f)) return std::max(a, std::max(b, c));
    return std::sqrt(a * b * c / smallest);
}

//! Brightness of the direction-independent colour (SH band 0).
float Luma(const GsVertex& v) {
    const float y = 0.299f * v.sh[0] + 0.587f * v.sh[1] + 0.114f * v.sh[2];
    return std::max(0.0f, std::min(1.0f, 0.5f + 0.2820948f * y));
}

GsDepthSample Sample(const GsVertex& v, float weight) {
    return {{v.position[0], v.position[1], v.position[2]}, Sigma(v), v.scale_opacity[3], weight, Luma(v)};
}

float LimitDeg(float asked, float nominalDistanceM) {
    if (asked > 0.0f) return asked;
    if (const char* e = std::getenv("DXR_GS_COMFORT_DEG")) {
        const float d = (float)std::atof(e);
        if (d > 0.0f) return d;
    }
    return GsComfortFarDioptres(nominalDistanceM) * kIpdM * kRadToDeg;
}

}  // namespace

float GsComfortFarDioptres(float nominalDistanceM) {
    if (!std::isfinite(nominalDistanceM) || nominalDistanceM <= 0.0f) nominalDistanceM = 0.6f;
    const double focus = 1.0 / (double)nominalDistanceM;
    const double far = focus / 1.129 - 0.442;
    return far > 0.0 ? (float)(focus - far) : std::numeric_limits<float>::infinity();
}

std::vector<GsDepthSample> GsSampleDepth(const std::vector<GsVertex>& vertices) {
    std::vector<GsDepthSample> out;
    const size_t n = vertices.size();
    if (n <= kBiggest + kStrided) {
        out.reserve(n);
        for (const GsVertex& v : vertices) out.push_back(Sample(v, 1.0f));
        return out;
    }
    // A few huge gaussians (haze, sky, distant ground) cover much of a picture; a
    // stride would drop most of them and count the rest many times over.
    std::vector<float> cover(n);
    for (size_t i = 0; i < n; i++) {
        const float s = Sigma(vertices[i]);
        const float c = s * s * vertices[i].scale_opacity[3];
        cover[i] = std::isfinite(c) ? c : 0.0f;
    }
    std::vector<float> order = cover;
    std::nth_element(order.begin(), order.begin() + (ptrdiff_t)(n - kBiggest), order.end());
    const float cut = order[n - kBiggest];
    const size_t stride = (n - kBiggest + kStrided - 1) / kStrided;
    out.reserve(kBiggest + kStrided + 1);
    size_t rest = 0, big = 0;
    for (size_t i = 0; i < n; i++) {
        if (cover[i] >= cut && big < kBiggest) {
            big++;
            out.push_back(Sample(vertices[i], 1.0f));
        } else if (rest++ % stride == 0) {
            out.push_back(Sample(vertices[i], (float)stride));
        }
    }
    return out;
}

GsComfortResult GsDisplayRigComfort(const std::vector<GsDepthSample>& samples,
                                    const GsComfortView& view, float limitDeg) {
    GsComfortResult r;
    const float D = GsDisplayEyeDistance(view.vHeight, view.displayHeightM, view.nominalDistanceM);
    if (samples.empty() || !(D > 0.0f) || !(view.aspect > 0.0f)) return r;

    float q[4];
    GsQuatFromYawPitch(view.yaw, view.pitch, q);
    // The rig's axes in the scene: the rows of the inverse rotation.
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float right[3] = {1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y)};
    const float up[3] = {2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x)};
    const float back[3] = {2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y)};

    struct Hit { float dist, u, v, s, alpha, weight, luma; };  // u, v, s in cells
    std::vector<Hit> hits;
    hits.reserve(samples.size() / 2);
    const float cell = view.vHeight / (float)kRows;
    const float cellsX = view.vHeight * view.aspect / cell;
    const float toCol = (float)kCols / cellsX;  // cells are square only at 16:9
    const float nearest = std::max(D - view.vHeight, 1.0e-4f);  // the rig's near plane
    for (const GsDepthSample& p : samples) {
        const float d[3] = {p.position[0] - view.center[0], p.position[1] - view.center[1],
                            p.position[2] - view.center[2]};
        const float dist = D - (d[0] * back[0] + d[1] * back[1] + d[2] * back[2]);
        if (!(dist > nearest) || !(p.alpha > 0.0f) || !(p.sigma > 0.0f)) continue;
        const float k = D / (dist * cell);
        const float u = ((d[0] * right[0] + d[1] * right[1] + d[2] * right[2]) * k) * toCol + 0.5f * kCols;
        const float v = -(d[0] * up[0] + d[1] * up[1] + d[2] * up[2]) * k + 0.5f * kRows;
        const float s = p.sigma * k;
        const float reach = 1.5f * s;
        if (!(u + reach > 0.0f && u - reach < kCols && v + reach > 0.0f && v - reach < kRows)) continue;
        hits.push_back({dist, u, v, s, p.alpha, p.weight, p.luma});
    }
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.dist < b.dist; });

    // Front to back: the depth where each cell of the picture turns half opaque, and
    // the brightness it shows.
    constexpr size_t kCells = (size_t)kCols * kRows;
    std::vector<float> tau(kCells, 0.0f), light(kCells, 0.0f), depth(kCells, 0.0f);
    size_t open = kCells;
    for (const Hit& h : hits) {
        if (open == 0) break;
        const float reach = 1.5f * h.s;
        const int c0 = std::max(0, (int)std::floor(h.u - reach)), c1 = std::min(kCols - 1, (int)std::floor(h.u + reach));
        const int r0 = std::max(0, (int)std::floor(h.v - reach)), r1 = std::min(kRows - 1, (int)std::floor(h.v + reach));
        // Its light spread evenly over the cells it reaches, those outside included.
        const float cols = std::floor(h.u + reach) - std::floor(h.u - reach) + 1.0f;
        const float rows = std::floor(h.v + reach) - std::floor(h.v - reach) + 1.0f;
        // As optical depth: an opaque gaussian that fills its cells hides what is behind.
        const float hidden = std::min(0.99f, h.alpha * 2.0f * kPi * h.s * h.s / (cols * rows));
        const float t = -std::log(1.0f - hidden) * h.weight;
        const float pass = std::exp(-t);
        for (int j = r0; j <= r1; j++) {
            for (int i = c0; i <= c1; i++) {
                const size_t c = (size_t)(j * kCols + i);
                if (tau[c] >= kClosed) continue;
                light[c] += h.luma * std::exp(-tau[c]) * (1.0f - pass);
                if (tau[c] < kHalfOpaque && tau[c] + t >= kHalfOpaque) depth[c] = h.dist;
                tau[c] += t;
                if (tau[c] >= kClosed) open--;
            }
        }
    }

    // Detail: the brightness changes sideways, on one surface (across an outline the
    // change belongs to the nearer one).
    std::vector<float> surface;
    surface.reserve(kCells);
    for (int j = 0; j < kRows; j++) {
        for (int i = 0; i + 1 < kCols; i++) {
            const size_t a = (size_t)(j * kCols + i), b = a + 1;
            if (!(depth[a] > 0.0f) || !(depth[b] > 0.0f)) continue;
            const float la = light[a] / (1.0f - std::exp(-tau[a])), lb = light[b] / (1.0f - std::exp(-tau[b]));
            if (std::fabs(la - lb) < kDetailLuma) continue;
            if (std::fabs(1.0f / depth[a] - 1.0f / depth[b]) * D > kSameSurface) continue;
            surface.push_back(std::min(depth[a], depth[b]));
        }
    }
    r.detail = (float)surface.size() / (float)kCells;
    if (surface.empty()) return r;

    // The share is of the whole picture, so a scene with little detail is not judged by it.
    size_t skip = (size_t)(kGsComfortFarShare * (float)kCells);
    if (skip >= surface.size()) skip = surface.size() - 1;
    const size_t at = surface.size() - 1 - skip;
    std::nth_element(surface.begin(), surface.begin() + (ptrdiff_t)at, surface.end());
    const float b = surface[at] - D;
    r.valid = true;
    r.backgroundM = b;
    if (!(b > 0.0f)) return r;
    r.separationDeg = kIpdM * b / (D + b) / view.nominalDistanceM * kRadToDeg;
    r.factor = std::max(kGsComfortMinFactor, std::min(1.0f, LimitDeg(limitDeg, view.nominalDistanceM) / r.separationDeg));
    return r;
}

GsComfortResult GsCalmDisplayRig(const std::vector<GsDepthSample>& samples, const float center[3],
                                 float yaw, float pitch, float vHeight, float displayHeightM,
                                 float nominalDistanceM, float& ipdFactor, float& parallaxFactor) {
    GsComfortView view;
    for (int k = 0; k < 3; k++) view.center[k] = center[k];
    view.yaw = yaw;
    view.pitch = pitch;
    view.vHeight = vHeight;
    view.displayHeightM = displayHeightM;
    view.nominalDistanceM = nominalDistanceM;
    const GsComfortResult r = GsDisplayRigComfort(samples, view);
    ipdFactor = std::min(ipdFactor, r.factor);
    parallaxFactor = std::min(parallaxFactor, r.factor);
    return r;
}
