// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The backdrop wall behind an object scene (gs_backdrop.h): the
// Model Viewer's wall (its skybox.frag backdropWall), shared by render.comp (the
// compute compositor, under the splats' transmittance) and backdrop.frag (the
// graphics renderer's pass before its splats).
//
// Everything is in canvas short sides, in the view's own frame: the view looks down
// -z and its frustum IS the canvas on the display plane, so with the ray direction
// (tan_x, tan_y, -1) the display plane sits at z = -1 / S (S = the canvas's short
// side in tangent units) and the wall `depth` short sides behind it. A pixel's ray
// meets the wall at its tangent times (1/S + depth); the light pool and the mottle
// are centred on the canvas centre, so the wall is fixed to the display.
//
//   bd_tan     left, right, up, down frustum tangents (+y up)
//   bd_tint    rgb = display-referred tint; a = 1 on
//   bd_params  x = depth, y = 1 / (2 sigma^2), z = 1 / mottle period, w = grain
//   uv         0..1 across the view, (0, 0) = top-left
//   frag       the pixel (dither seed)
// Returns the display-referred colour (the bytes the swapchain gets).

float bdHash(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}
// Smooth value noise in [-1, 1], quintic interpolation (no visible lattice).
float bdNoise(vec2 p) {
    vec2 i = floor(p), f = fract(p);
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float a = bdHash(i), b = bdHash(i + vec2(1.0, 0.0));
    float c = bdHash(i + vec2(0.0, 1.0)), d = bdHash(i + vec2(1.0, 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y) * 2.0 - 1.0;
}

vec3 gsBackdrop(vec4 bd_tan, vec4 bd_tint, vec4 bd_params, vec2 uv, vec2 frag) {
    vec2 t = vec2(mix(bd_tan.x, bd_tan.y, uv.x), mix(bd_tan.z, bd_tan.w, uv.y));
    float s = max(min(bd_tan.y - bd_tan.x, bd_tan.z - bd_tan.w), 1.0e-6);
    vec2 centre = 0.5 * vec2(bd_tan.x + bd_tan.y, bd_tan.z + bd_tan.w) / s;  // on the glass
    // The hit relative to where the display normal through the canvas centre meets
    // the wall (the same xy: the normal is the view axis), so the pool and the grain
    // are fixed to the display, not to the eye.
    vec2 hit = t * (1.0 / s + bd_params.x) - centre;
    float glow = 0.30 + 0.20 * exp(-dot(hit, hit) * bd_params.y);
    vec2 q = hit * bd_params.z;
    float grain = 0.6 * bdNoise(q * 25.0 + vec2(11.3, 4.7)) + 0.4 * bdNoise(q * 60.0 + vec2(-3.1, 8.9));
    vec3 srgb = clamp(2.0 * bd_tint.rgb * glow * (1.0 + bd_params.w * grain), 0.0, 1.0);
    // One-code triangular dither against banding.
    float n = (bdHash(frag) + bdHash(frag + 17.0) - 1.0) / 255.0;
    return srgb + n;
}
