// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The particle reveal of a scene that has just loaded ("assemble"): every gaussian
// starts as a dot in a swarm and flies home, from the focus point outward. The port of
// the DisplayXR web SDK's effect of the same name with its default options.
//
// Included by preprocess.comp and adreno_preprocess.comp after their Params block, whose
// reveal_* members carry the frame taken once at the start (3dgs_common/gs_reveal.h, which
// also holds the C++ mirror of this file: change the two together).
//
// Everything here is a function of the gaussian's ORIGINAL centre and of that one frame,
// never of the eye being drawn, so a dot is at the same place in space for every view.
//
// revealHash and revealNoise are adapted from the PlayCanvas engine,
// scripts/esm/gsplat/shader-effect-dissolve.mjs (v2.22.3):
//
//   Copyright (c) 2011-2026 PlayCanvas Ltd.
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy
//   of this software and associated documentation files (the "Software"), to deal
//   in the Software without restriction, including without limitation the rights
//   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in
//   all copies or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
//   THE SOFTWARE.

// The look (kGsReveal* in gs_reveal.h).
const float RV_STAGGER = 0.6;       // share of the time the start is spread over
const float RV_JITTER = 0.3;        // how much of the order is random
const float RV_GROW = 0.8;          // from here on a dot grows back to its own size
const float RV_SPREAD = 0.6;
const float RV_SWIRL = 1.2;
const float RV_TURBULENCE = 0.1;
const float RV_COHERENCE = 0.6;
const float RV_DEPTH = 0.3;
const float RV_NOISE_SCALE = 2.0;
const vec3 RV_GLOW = vec3(0.55, 0.8, 1.0) * 0.25;
const float RV_FLIGHT_ALPHA = 0.85;

#define RV_AMOUNT reveal_eye.w      // 0..1
#define RV_O reveal_eye.xyz         // the eyes' midpoint
#define RV_TIME reveal_fwd.w        // seconds
#define RV_A reveal_fwd.xyz         // unit axes of the view
#define RV_TANX reveal_right.w      // half the view's width at depth 1
#define RV_X reveal_right.xyz
#define RV_RMAX reveal_up.w         // focus to the farthest corner of the view
#define RV_Y reveal_up.xyz
#define RV_CAPK reveal_focus.w      // the comfort limit
#define RV_F reveal_focus.xyz
#define RV_FIMG reveal_misc.xy      // the focus in the picture
#define RV_DOTK reveal_misc.z       // a dot's size per unit of depth

float revealHash(vec3 p) {
    p = fract(p * vec3(443.8975, 397.2973, 491.1871));
    p += dot(p, p.yzx + 19.19);
    return fract((p.x + p.y) * p.z);
}

float revealNoise(vec3 p) {
    vec3 i = floor(p);
    vec3 f = fract(p);
    vec3 u = f * f * (3.0 - 2.0 * f);
    return mix(
        mix(mix(revealHash(i + vec3(0.0, 0.0, 0.0)), revealHash(i + vec3(1.0, 0.0, 0.0)), u.x),
            mix(revealHash(i + vec3(0.0, 1.0, 0.0)), revealHash(i + vec3(1.0, 1.0, 0.0)), u.x), u.y),
        mix(mix(revealHash(i + vec3(0.0, 0.0, 1.0)), revealHash(i + vec3(1.0, 0.0, 1.0)), u.x),
            mix(revealHash(i + vec3(0.0, 1.0, 1.0)), revealHash(i + vec3(1.0, 1.0, 1.0)), u.x), u.y),
        u.z);
}

float revealRandom(vec3 c, float s) {
    return revealHash(c + vec3(s * 17.13, s * 31.71, s * 7.31));
}

float revealDepth(vec3 c) {
    return max(dot(c - RV_O, RV_A), 1e-4);
}

// This gaussian's own progress, 0..1. 1: it is home, and nothing about it is changed.
float revealLocal(vec3 c) {
    vec3 v = c - RV_O;
    float d = revealDepth(c);
    float k = clamp(length(vec2(dot(v, RV_X), dot(v, RV_Y)) / d - RV_FIMG) / RV_RMAX, 0.0, 1.0);
    k = mix(k, revealRandom(c, 1.0), RV_JITTER);
    return clamp((RV_AMOUNT - k * RV_STAGGER) / max(1.0 - RV_STAGGER, 1e-3), 0.0, 1.0);
}

// Never nearer to the eyes than the comfort limit allows: pushed back along its own ray.
vec3 revealComfort(vec3 home, vec3 p) {
    float dh = dot(home - RV_O, RV_A);
    if (dh <= 1e-4) return p;
    float dn = dh / (1.0 + RV_CAPK * dh);
    vec3 v = p - RV_O;
    float d = dot(v, RV_A);
    if (d >= dn) return p;
    if (d <= 1e-3 * dh) return p + RV_A * (dn - d);
    return RV_O + v * (dn / d);
}

vec3 revealTurn(vec3 v, vec3 a, float t) {
    float cs = cos(t);
    float sn = sin(t);
    return v * cs + cross(a, v) * sn + a * dot(a, v) * (1.0 - cs);
}

vec3 revealCurl(vec3 q, float t) {
    return vec3(
        -cos(q.z * 1.13 + t) + cos(q.y * 0.87 - 0.6 * t),
        -cos(q.x * 1.31 - t) + cos(q.z * 0.79 + 0.4 * t),
        -cos(q.y * 0.97 + 0.7 * t) + cos(q.x * 1.07 - 0.5 * t));
}

// Where the gaussian whose centre is `home` is now. lp = revealLocal(home), below 1.
vec3 revealCenter(vec3 home, float lp) {
    float tau = 1.0 - lp;
    float w = tau * tau;
    vec3 v = home - RV_O;
    float d = revealDepth(home);
    float u = d * RV_TANX;  // half the view's width there: every move is sized in the picture
    vec3 r = vec3(revealRandom(home, 2.0), revealRandom(home, 3.0), revealRandom(home, 4.0)) * 2.0 - 1.0;
    vec3 q = vec3(dot(v, RV_X) / u, dot(v, RV_Y) / u, log(d)) * RV_NOISE_SCALE;
    vec3 n = vec3(revealNoise(q), revealNoise(q + 19.1), revealNoise(q + 47.3)) * 2.0 - 1.0;
    vec3 dir = mix(r, n * 2.5, RV_COHERENCE);
    float dz = dot(dir, RV_A);
    dir = dir - RV_A * dz + RV_A * abs(dz) * RV_DEPTH;
    dir /= max(length(dir), 1e-3);
    vec3 p = home + dir * (RV_SPREAD * u * (0.35 + 0.65 * revealRandom(home, 5.0)) * w);
    p = RV_F + revealTurn(p - RV_F, RV_A, RV_SWIRL * w * tau * (0.5 + revealRandom(home, 6.0)));
    p += revealCurl(q * 1.5 + dir * w * RV_SPREAD * 3.0, RV_TIME * 0.8) * (RV_TURBULENCE * u * w);
    return revealComfort(home, p);
}

// 0 = a dot in flight, 1 = its own size and colour.
float revealGrown(float lp) {
    return smoothstep(RV_GROW, 1.0, lp);
}

// The gaussian's scale as a dot of a fixed size in the picture, at its current place.
vec3 revealScale(vec3 scale, vec3 now, float grown) {
    return mix(min(scale, vec3(RV_DOTK * revealDepth(now))), scale, grown);
}
