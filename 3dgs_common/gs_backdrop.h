// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief The backdrop wall behind an object scene.
 *
 * An object splat (a scan, a generated asset) has nothing behind it, and black
 * behind a bright object is the high-contrast silhouette step that shows as
 * crosstalk on a 3D display. So, in opaque mode under the display rig, both
 * renderers draw a soft wall a little behind the glass, tinted from the scene:
 * the same wall the Model Viewer draws (its skybox.frag `backdropWall`), so the
 * two viewers' objects stand in the same room. A photo-lifted scene the camera
 * rig frames fills the frame with its own content and gets none; neither does
 * the transparent (see-through) window.
 *
 * The geometry needs nothing from the leg: each view's frustum IS the canvas on
 * the display plane (Kooima, display rig), so the eye's position relative to the
 * canvas comes from the projection matrix the renderer is already given. The
 * shader (shaders/backdrop.glsl) intersects every pixel's view ray with the wall
 * plane, so each view sees it from its own eye: real depth, real head parallax,
 * fixed to the display (it does not turn or zoom with the orbit).
 *
 * Header-only: GsRenderer, GsAdrenoRenderer and the unit-free math share it.
 */
#pragma once

#include "gs_scene_loader.h"  // GsVertex

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

//! The wall, in canvas short sides ("display heights"; the short side keeps a
//! portrait canvas's wall the same physical size).
constexpr float kGsBackdropDepth = 1.08f;     //!< behind the glass
constexpr float kGsBackdropSigma = 0.85f;     //!< the light pool's Gaussian sigma
constexpr float kGsBackdropGrain = 0.05f;     //!< two-octave mottle amplitude
constexpr float kGsBackdropPeriod = 0.6f;     //!< mottle feature size, x depth
constexpr float kGsBackdropTintFloor = 0.23f; //!< smallest channel at least this
constexpr float kGsBackdropTintCap = 0.75f;   //!< brightest channel at most this

//! The 48 bytes both backdrop shaders read from their push constants, after
//! whatever the pass already pushes (std430: four vec4s).
struct GsBackdropPush {
    float tan[4];    //!< the view's frustum tangents: left, right, up, down (+y up)
    float tint[4];   //!< rgb = the tint, display-referred 0..1; a = 1 on, 0 off
    float params[4]; //!< x = depth, y = 1 / (2 sigma^2), z = 1 / mottle period, w = grain
};
static_assert(sizeof(GsBackdropPush) == 48, "GsBackdropPush must be 48 bytes");

namespace gsbackdrop_detail {
inline float SrgbToLinear(float c) {
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}
inline float LinearToSrgb(float c) {
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}
inline float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
} // namespace gsbackdrop_detail

//! The scene's tint (display-referred sRGB, 0..1), computed once at load. The
//! average splat colour weighted by opacity x footprint (the mean of the three
//! cross-sections, capped at the 95th percentile so a few huge background or
//! floater splats cannot take it over), averaged in linear light, back to sRGB,
//! then the Model Viewer's rule: scaled up with its hue kept until the smallest
//! channel reaches 0.23, the brightest capped at 0.75. A scene with no usable
//! splat gets 0.5 grey. Splat colours are display-referred (0.5 + C0 * SH0).
inline void GsBackdropTint(const GsVertex* v, size_t n, float out[3]) {
    using namespace gsbackdrop_detail;
    out[0] = out[1] = out[2] = 0.5f;
    if (v == nullptr || n == 0) return;
    const size_t step = n > 65536 ? n / 65536 : 1;  // a sample is plenty for a mean
    std::vector<float> area;
    area.reserve(n / step + 1);
    for (size_t i = 0; i < n; i += step) {
        const float* s = v[i].scale_opacity;
        area.push_back((s[0] * s[1] + s[1] * s[2] + s[0] * s[2]) / 3.0f);
    }
    std::vector<float> sorted = area;
    const size_t k = (sorted.size() * 95) / 100;
    std::nth_element(sorted.begin(), sorted.begin() + (ptrdiff_t)std::min(k, sorted.size() - 1), sorted.end());
    const float cap = sorted[std::min(k, sorted.size() - 1)];
    constexpr float kC0 = 0.28209479177387814f;
    double acc[3] = {0.0, 0.0, 0.0}, wsum = 0.0;
    size_t j = 0;
    for (size_t i = 0; i < n; i += step, ++j) {
        const float w = v[i].scale_opacity[3] * std::min(area[j], cap);
        if (!(w > 0.0f)) continue;
        for (int c = 0; c < 3; ++c) acc[c] += w * SrgbToLinear(Clamp01(0.5f + kC0 * v[i].sh[c]));
        wsum += w;
    }
    if (!(wsum > 0.0)) return;
    float t[3];
    for (int c = 0; c < 3; ++c) t[c] = LinearToSrgb((float)(acc[c] / wsum));
    const float lo = std::min(t[0], std::min(t[1], t[2]));
    if (lo < kGsBackdropTintFloor) {
        const float hi = std::max(t[0], std::max(t[1], t[2]));
        if (lo > 1e-4f) {
            const float g = kGsBackdropTintFloor / lo;
            for (float& c : t) c *= g;
        } else {
            // A channel at 0 cannot be scaled up: lift every channel instead, keeping the
            // others' lead over it (the hue survives as well as it can).
            for (float& c : t) c = kGsBackdropTintFloor + c * (1.0f - kGsBackdropTintFloor / std::max(hi, 1e-4f));
        }
    }
    const float hi = std::max(t[0], std::max(t[1], t[2]));
    if (hi > kGsBackdropTintCap) {
        const float g = kGsBackdropTintCap / hi;
        for (float& c : t) c *= g;
    }
    for (int c = 0; c < 3; ++c) out[c] = Clamp01(t[c]);
}

//! The frustum tangents (left, right, up, down; +y up, view looks down -z) of a
//! column-major perspective projection. Unprojects the NDC corners through the
//! inverse, so it holds for any depth range or handedness the leg built it with.
//! False for a matrix that does not invert.
inline bool GsBackdropTangents(const float p[16], float out[4]) {
    // 4x4 inverse (cofactors), column-major.
    float inv[16];
    inv[0] = p[5]*p[10]*p[15] - p[5]*p[11]*p[14] - p[9]*p[6]*p[15] + p[9]*p[7]*p[14] + p[13]*p[6]*p[11] - p[13]*p[7]*p[10];
    inv[4] = -p[4]*p[10]*p[15] + p[4]*p[11]*p[14] + p[8]*p[6]*p[15] - p[8]*p[7]*p[14] - p[12]*p[6]*p[11] + p[12]*p[7]*p[10];
    inv[8] = p[4]*p[9]*p[15] - p[4]*p[11]*p[13] - p[8]*p[5]*p[15] + p[8]*p[7]*p[13] + p[12]*p[5]*p[11] - p[12]*p[7]*p[9];
    inv[12] = -p[4]*p[9]*p[14] + p[4]*p[10]*p[13] + p[8]*p[5]*p[14] - p[8]*p[6]*p[13] - p[12]*p[5]*p[10] + p[12]*p[6]*p[9];
    inv[1] = -p[1]*p[10]*p[15] + p[1]*p[11]*p[14] + p[9]*p[2]*p[15] - p[9]*p[3]*p[14] - p[13]*p[2]*p[11] + p[13]*p[3]*p[10];
    inv[5] = p[0]*p[10]*p[15] - p[0]*p[11]*p[14] - p[8]*p[2]*p[15] + p[8]*p[3]*p[14] + p[12]*p[2]*p[11] - p[12]*p[3]*p[10];
    inv[9] = -p[0]*p[9]*p[15] + p[0]*p[11]*p[13] + p[8]*p[1]*p[15] - p[8]*p[3]*p[13] - p[12]*p[1]*p[11] + p[12]*p[3]*p[9];
    inv[13] = p[0]*p[9]*p[14] - p[0]*p[10]*p[13] - p[8]*p[1]*p[14] + p[8]*p[2]*p[13] + p[12]*p[1]*p[10] - p[12]*p[2]*p[9];
    inv[2] = p[1]*p[6]*p[15] - p[1]*p[7]*p[14] - p[5]*p[2]*p[15] + p[5]*p[3]*p[14] + p[13]*p[2]*p[7] - p[13]*p[3]*p[6];
    inv[6] = -p[0]*p[6]*p[15] + p[0]*p[7]*p[14] + p[4]*p[2]*p[15] - p[4]*p[3]*p[14] - p[12]*p[2]*p[7] + p[12]*p[3]*p[6];
    inv[10] = p[0]*p[5]*p[15] - p[0]*p[7]*p[13] - p[4]*p[1]*p[15] + p[4]*p[3]*p[13] + p[12]*p[1]*p[7] - p[12]*p[3]*p[5];
    inv[14] = -p[0]*p[5]*p[14] + p[0]*p[6]*p[13] + p[4]*p[1]*p[14] - p[4]*p[2]*p[13] - p[12]*p[1]*p[6] + p[12]*p[2]*p[5];
    inv[3] = -p[1]*p[6]*p[11] + p[1]*p[7]*p[10] + p[5]*p[2]*p[11] - p[5]*p[3]*p[10] - p[9]*p[2]*p[7] + p[9]*p[3]*p[6];
    inv[7] = p[0]*p[6]*p[11] - p[0]*p[7]*p[10] - p[4]*p[2]*p[11] + p[4]*p[3]*p[10] + p[8]*p[2]*p[7] - p[8]*p[3]*p[6];
    inv[11] = -p[0]*p[5]*p[11] + p[0]*p[7]*p[9] + p[4]*p[1]*p[11] - p[4]*p[3]*p[9] - p[8]*p[1]*p[7] + p[8]*p[3]*p[5];
    inv[15] = p[0]*p[5]*p[10] - p[0]*p[6]*p[9] - p[4]*p[1]*p[10] + p[4]*p[2]*p[9] + p[8]*p[1]*p[6] - p[8]*p[2]*p[5];
    const float det = p[0]*inv[0] + p[1]*inv[4] + p[2]*inv[8] + p[3]*inv[12];
    if (!(std::fabs(det) > 1e-12f)) return false;
    auto unproject = [&](float nx, float ny, float& tx, float& ty) -> bool {
        const float c[4] = {nx, ny, 0.5f, 1.0f};
        float r[4];
        for (int row = 0; row < 4; ++row)
            r[row] = inv[row] * c[0] + inv[4 + row] * c[1] + inv[8 + row] * c[2] + inv[12 + row] * c[3];
        if (!(std::fabs(r[3]) > 1e-12f)) return false;
        const float x = r[0] / r[3], y = r[1] / r[3], z = r[2] / r[3];
        if (!(z < 0.0f)) return false;  // in front of the eye: -z
        tx = x / -z;
        ty = y / -z;
        return true;
    };
    float l, u, r, d;
    if (!unproject(-1.0f, 1.0f, l, u) || !unproject(1.0f, -1.0f, r, d)) return false;
    if (!(r > l) || !(u > d)) return false;
    out[0] = l; out[1] = r; out[2] = u; out[3] = d;
    return true;
}

//! The push block for one view: off (a = 0) when `on` is false or the matrix is
//! not a usable perspective.
//! `strength` (0..1) fades the wall to black, the colour the camera rig clears to:
//! a viewpoint move between a display-rig view and a camera-rig view crossfades
//! the backdrop with it instead of switching it at one end (gs_viewpoints.h).
inline GsBackdropPush GsBackdropPushFor(bool on, const float tint[3], const float proj[16],
                                        float strength = 1.0f) {
    GsBackdropPush b = {};
    const float depth = kGsBackdropDepth;
    b.params[0] = depth;
    b.params[1] = 1.0f / (2.0f * kGsBackdropSigma * kGsBackdropSigma);
    b.params[2] = 1.0f / (kGsBackdropPeriod * depth);
    b.params[3] = kGsBackdropGrain;
    if (on && GsBackdropTangents(proj, b.tan)) {
        const float s = strength < 0.0f ? 0.0f : (strength > 1.0f ? 1.0f : strength);
        b.tint[0] = tint[0] * s; b.tint[1] = tint[1] * s; b.tint[2] = tint[2] * s;
        b.tint[3] = 1.0f;
    }
    return b;
}
