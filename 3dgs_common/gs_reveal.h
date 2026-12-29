// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The reveal of a scene that has just loaded: it assembles from a swarm of dots,
 *         from the focus point outward, as in the DisplayXR Gallery.
 *
 * The port of the web SDK's "assemble" effect with its default options. The motion is
 * computed per gaussian on the GPU (shaders/reveal.glsl, in both renderers' preprocess
 * stage); this file holds the rest: when it runs, the one frame of reference it is taken
 * in, and a C++ mirror of the shader for the unit test.
 *
 * The frame (GsRevealBlock) is taken ONCE, when the clock starts, from the middle of the
 * eyes, in the splats' own space. Nothing in the motion depends on the eye being drawn or
 * on where the viewer is now, so each dot is one point in space for both eyes, and the
 * viewer can look around, orbit and zoom while it plays. Time is wall-clock seconds,
 * never a frame count.
 *
 * GsLoadQueue owns a GsReveal: a scene that lands arms it, LoadNow() (the MCP tool,
 * deterministic captures) does not. The renderers take the block (setReveal) and use a
 * second pipeline while they hold one; without it nothing in a frame is different.
 *
 * Header-only and free of Vulkan and OpenXR; unit test: gs_reveal_test.cpp.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

constexpr double kGsRevealSeconds = 2.6;
constexpr float kGsRevealMaxDisparity = 0.004f;  //!< most extra crossed disparity, in view widths
constexpr float kGsRevealDotSize = 0.0007f;      //!< a dot's size, in view widths
//! Without a pair of eyes (2D): 64 mm at 1.7 m, scaled to the focus distance.
constexpr float kGsRevealNominalSeparation = 0.064f / 1.7f;

// The look; the same numbers as RV_* in shaders/reveal.glsl.
constexpr float kGsRevealStagger = 0.6f;
constexpr float kGsRevealJitter = 0.3f;
constexpr float kGsRevealGrow = 0.8f;
constexpr float kGsRevealSpread = 0.6f;
constexpr float kGsRevealSwirl = 1.2f;
constexpr float kGsRevealTurbulence = 0.1f;
constexpr float kGsRevealCoherence = 0.6f;
constexpr float kGsRevealDepth = 0.3f;
constexpr float kGsRevealNoiseScale = 2.0f;

//! What the shaders read: the reveal_* members at the end of Params (std140, six vec4).
struct GsRevealBlock {
    float eye[3] = {0, 0, 0};    float amount = 1.0f;  //!< the eyes' midpoint; 0..1
    float fwd[3] = {0, 0, -1};   float time = 0.0f;    //!< unit axes of the view; seconds
    float right[3] = {1, 0, 0};  float tanX = 0.5f;    //!< half the view's width at depth 1
    float up[3] = {0, 1, 0};     float rmax = 1.0f;    //!< focus to the farthest corner
    float focus[3] = {0, 0, -1}; float capK = 0.0f;    //!< the comfort limit
    float focusInView[2] = {0, 0};
    float dotK = 0.0f;           float pad = 0.0f;
};
static_assert(sizeof(GsRevealBlock) == 96, "GsRevealBlock must match the shader block");

//! One view of the frame about to be drawn: the matrices renderEye() gets (column-major;
//! `view` from the splats' own space, looking down -Z).
struct GsRevealView {
    const float* view = nullptr;
    const float* proj = nullptr;
};

//! Where the scene assembles from: a point in the splats' own space (display rig: the
//! orbit pivot), or straight ahead at a distance (camera rig: the convergence point).
struct GsRevealFocus {
    bool hasPoint = false;
    float point[3] = {0, 0, 0};
    float distance = 1.0f;

    static GsRevealFocus At(float x, float y, float z) {
        GsRevealFocus f;
        f.hasPoint = true;
        f.point[0] = x; f.point[1] = y; f.point[2] = z;
        return f;
    }
    static GsRevealFocus Ahead(float distance) {
        GsRevealFocus f;
        f.distance = distance;
        return f;
    }
};

namespace gsreveal {

struct V3 { float x, y, z; };
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float Length(V3 a) { return std::sqrt(Dot(a, a)); }
inline V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline V3 Load(const float p[3]) { return {p[0], p[1], p[2]}; }
inline void Store(V3 v, float p[3]) { p[0] = v.x; p[1] = v.y; p[2] = v.z; }
inline float Fract(float v) { return v - std::floor(v); }
inline float Mix(float a, float b, float t) { return a * (1.0f - t) + b * t; }
inline float Clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }

//! The eye of a rigid view matrix: -R^T t.
inline V3 EyeOf(const float m[16]) {
    return {-(m[0] * m[12] + m[1] * m[13] + m[2] * m[14]),
            -(m[4] * m[12] + m[5] * m[13] + m[6] * m[14]),
            -(m[8] * m[12] + m[9] * m[13] + m[10] * m[14])};
}

//! The distance between the outer eyes, or 0 for a single view.
inline float Separation(const GsRevealView* views, int count) {
    return count < 2 ? 0.0f : Length(EyeOf(views[count - 1].view) - EyeOf(views[0].view));
}

//! The frame of reference, taken once. False when the matrices are not usable. `separation`
//! gets the eye separation the comfort limit was made from.
inline bool Start(const GsRevealView* views, int count, const GsRevealFocus& focus, GsRevealBlock& b,
                  float& separation) {
    if (!views || count < 1) return false;
    V3 o = {0, 0, 0};
    float l = 0, r = 0, dn = 0, up = 0;  // the view's edges at depth 1, from the middle of the eyes
    for (int i = 0; i < count; i++) {
        const float* v = views[i].view;
        const float* p = views[i].proj;
        if (!v || !p || !(std::fabs(p[0]) > 1e-6f) || !(std::fabs(p[5]) > 1e-6f)) return false;
        o = o + EyeOf(v);
        l += (p[8] - 1.0f) / p[0];
        r += (p[8] + 1.0f) / p[0];
        dn += (p[9] - 1.0f) / p[5];
        up += (p[9] + 1.0f) / p[5];
    }
    const float inv = 1.0f / (float)count;
    o = o * inv;
    l *= inv; r *= inv; dn *= inv; up *= inv;
    const float* v = views[0].view;
    V3 x = {v[0], v[4], v[8]}, y = {v[1], v[5], v[9]}, a = {-v[2], -v[6], -v[10]};
    const float lx = Length(x), ly = Length(y), la = Length(a);
    if (!(lx > 1e-6f && ly > 1e-6f && la > 1e-6f)) return false;
    x = x * (1.0f / lx); y = y * (1.0f / ly); a = a * (1.0f / la);
    const float tanX = 0.5f * std::fabs(r - l);
    if (!(tanX > 1e-6f)) return false;

    V3 f;
    if (focus.hasPoint) {
        f = Load(focus.point);
    } else {
        const float d = focus.distance > 1e-4f && std::isfinite(focus.distance) ? focus.distance : 1.0f;
        f = o + (a + x * (0.5f * (l + r)) + y * (0.5f * (dn + up))) * d;  // the middle of the canvas
    }
    const V3 fv = f - o;
    const float fa = Dot(fv, a);
    const float fd = std::fmax(fa, 1e-4f);
    const float fx = Dot(fv, x) / fd, fy = Dot(fv, y) / fd;
    float rmax = 0.0f;
    for (float cx : {l, r})
        for (float cy : {dn, up}) rmax = std::fmax(rmax, std::hypot(cx - fx, cy - fy));
    rmax = std::fmin(rmax, 2.5f * tanX);
    if (!std::isfinite(Length(o)) || !std::isfinite(Length(f)) || !(rmax > 0.0f)) return false;

    const float focusDepth = fa > 1e-4f ? fa : 1.0f;
    separation = Separation(views, count);
    // Eyes this close are the middle of a 2D/3D switch: no pair yet.
    if (!(separation > 1e-4f * focusDepth)) separation = kGsRevealNominalSeparation * focusDepth;

    b = GsRevealBlock();
    Store(o, b.eye); Store(a, b.fwd); Store(x, b.right); Store(y, b.up); Store(f, b.focus);
    b.tanX = tanX;
    b.rmax = rmax;
    b.focusInView[0] = fx; b.focusInView[1] = fy;
    b.capK = kGsRevealMaxDisparity * 2.0f * tanX / separation;
    b.dotK = kGsRevealDotSize * 2.0f * tanX;
    return true;
}

// ── The C++ mirror of shaders/reveal.glsl (change the two together) ──────────────────
// Hash and Noise are adapted from the PlayCanvas engine, MIT, Copyright (c) 2011-2026
// PlayCanvas Ltd.; the licence text is in shaders/reveal.glsl and docs/CREDITS.md.

inline float Hash(V3 p) {
    p = {Fract(p.x * 443.8975f), Fract(p.y * 397.2973f), Fract(p.z * 491.1871f)};
    const float d = p.x * (p.y + 19.19f) + p.y * (p.z + 19.19f) + p.z * (p.x + 19.19f);
    p = {p.x + d, p.y + d, p.z + d};
    return Fract((p.x + p.y) * p.z);
}
inline float Noise(V3 p) {
    const V3 i = {std::floor(p.x), std::floor(p.y), std::floor(p.z)};
    const V3 f = p - i;
    const V3 u = {f.x * f.x * (3 - 2 * f.x), f.y * f.y * (3 - 2 * f.y), f.z * f.z * (3 - 2 * f.z)};
    auto h = [&](float x, float y, float z) { return Hash(i + V3{x, y, z}); };
    return Mix(Mix(Mix(h(0, 0, 0), h(1, 0, 0), u.x), Mix(h(0, 1, 0), h(1, 1, 0), u.x), u.y),
               Mix(Mix(h(0, 0, 1), h(1, 0, 1), u.x), Mix(h(0, 1, 1), h(1, 1, 1), u.x), u.y), u.z);
}
inline float Random(V3 c, float s) { return Hash(c + V3{s * 17.13f, s * 31.71f, s * 7.31f}); }
inline float DepthOf(const GsRevealBlock& b, V3 c) { return std::fmax(Dot(c - Load(b.eye), Load(b.fwd)), 1e-4f); }

//! revealLocal(): this gaussian's own progress, 0..1.
inline float Local(const GsRevealBlock& b, V3 c) {
    const V3 v = c - Load(b.eye);
    const float d = DepthOf(b, c);
    float k = Clamp01(std::hypot(Dot(v, Load(b.right)) / d - b.focusInView[0],
                                 Dot(v, Load(b.up)) / d - b.focusInView[1]) / b.rmax);
    k = Mix(k, Random(c, 1.0f), kGsRevealJitter);
    return Clamp01((b.amount - k * kGsRevealStagger) / std::fmax(1.0f - kGsRevealStagger, 1e-3f));
}
inline V3 Comfort(const GsRevealBlock& b, V3 home, V3 p) {
    const V3 o = Load(b.eye), a = Load(b.fwd);
    const float dh = Dot(home - o, a);
    if (dh <= 1e-4f) return p;
    const float dn = dh / (1.0f + b.capK * dh);
    const V3 v = p - o;
    const float d = Dot(v, a);
    if (d >= dn) return p;
    if (d <= 1e-3f * dh) return p + a * (dn - d);
    return o + v * (dn / d);
}
inline V3 Turn(V3 v, V3 a, float t) {
    const float cs = std::cos(t), sn = std::sin(t);
    return v * cs + Cross(a, v) * sn + a * (Dot(a, v) * (1.0f - cs));
}
inline V3 Curl(V3 q, float t) {
    return {-std::cos(q.z * 1.13f + t) + std::cos(q.y * 0.87f - 0.6f * t),
            -std::cos(q.x * 1.31f - t) + std::cos(q.z * 0.79f + 0.4f * t),
            -std::cos(q.y * 0.97f + 0.7f * t) + std::cos(q.x * 1.07f - 0.5f * t)};
}
//! Where the gaussian whose centre is `home` is now (revealCenter(), and home once it is).
inline V3 Center(const GsRevealBlock& b, V3 home) {
    if (b.amount >= 1.0f) return home;
    const float lp = Local(b, home);
    if (lp >= 1.0f) return home;
    const V3 a = Load(b.fwd), f = Load(b.focus);
    const float tau = 1.0f - lp, w = tau * tau;
    const V3 v = home - Load(b.eye);
    const float d = DepthOf(b, home), u = d * b.tanX;
    const V3 r = {Random(home, 2) * 2 - 1, Random(home, 3) * 2 - 1, Random(home, 4) * 2 - 1};
    const V3 q = V3{Dot(v, Load(b.right)) / u, Dot(v, Load(b.up)) / u, std::log(d)} * kGsRevealNoiseScale;
    auto noise = [&](float o) { return Noise(q + V3{o, o, o}) * 2.0f - 1.0f; };
    const V3 n = {noise(0.0f), noise(19.1f), noise(47.3f)};
    V3 dir = r * (1.0f - kGsRevealCoherence) + n * (2.5f * kGsRevealCoherence);
    const float dz = Dot(dir, a);
    dir = dir - a * dz + a * (std::fabs(dz) * kGsRevealDepth);
    dir = dir * (1.0f / std::fmax(Length(dir), 1e-3f));
    V3 p = home + dir * (kGsRevealSpread * u * (0.35f + 0.65f * Random(home, 5)) * w);
    p = f + Turn(p - f, a, kGsRevealSwirl * w * tau * (0.5f + Random(home, 6)));
    p = p + Curl(q * 1.5f + dir * (w * kGsRevealSpread * 3.0f), b.time * 0.8f) * (kGsRevealTurbulence * u * w);
    return Comfort(b, home, p);
}

}  // namespace gsreveal

//! When the reveal runs.
class GsReveal {
public:
    //! A scene the user opened landed: play from the first frame that draws it.
    void Arm() {
        armed_ = true;
        playing_ = false;
    }
    void Cancel() { armed_ = playing_ = false; }
    //! Waiting for its first frame, or playing.
    bool Active() const { return armed_ || playing_; }

    //! Once a frame, before the views are drawn. `drawn`: this frame shows the scene (not
    //! the Library over it, not the old scene of another load). `still`: the platform asks
    //! for reduced motion, so the scene is simply there. Returns what the renderer draws
    //! with, or nullptr for the scene as it is.
    const GsRevealBlock* Update(double now, const GsRevealView* views, int count, const GsRevealFocus& focus,
                                bool drawn, bool still) {
        if (!Active()) return nullptr;
        if (still) {
            Cancel();
            return nullptr;
        }
        if (armed_) {
            // The clock starts on the first frame that shows the scene, not before.
            if (!drawn || count < 1) return nullptr;
            if (!gsreveal::Start(views, count, focus, block_, separation_)) {
                Cancel();
                return nullptr;
            }
            armed_ = false;
            playing_ = true;
            start_ = now;
        }
        const double t = std::fmax(now - start_, 0.0);
        if (t >= kGsRevealSeconds) {
            Cancel();
            return nullptr;
        }
        // Everything stays as taken at the start but the comfort limit, which follows eyes
        // that move apart (the switch from 2D to 3D eases them in), and only gets tighter.
        const float s = views ? gsreveal::Separation(views, count) : 0.0f;
        if (s > separation_) {
            block_.capK *= separation_ / s;
            separation_ = s;
        }
        block_.time = (float)t;
        block_.amount = (float)(t / kGsRevealSeconds);
        return &block_;
    }

private:
    bool armed_ = false, playing_ = false;
    double start_ = 0.0;
    float separation_ = 0.0f;
    GsRevealBlock block_;
};
