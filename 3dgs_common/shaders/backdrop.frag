// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The graphics renderer's backdrop pass (GsAdrenoRenderer): the backdrop wall
// (backdrop.glsl, gs_backdrop.h) drawn opaque into the splat render target with
// present.vert's fullscreen triangle, before the splats blend over it. Opaque
// mode only; the caller skips the pass otherwise.
#version 450
#extension GL_GOOGLE_include_directive : enable
#include "backdrop.glsl"

layout (push_constant) uniform BackdropPush {
    vec4 size;        // xy = the render region, px (zw unused)
    vec4 bd_tan;
    vec4 bd_tint;
    vec4 bd_params;
} pc;

layout (location = 0) out vec4 o_color;

void main() {
    vec2 uv = gl_FragCoord.xy / pc.size.xy;  // (0, 0) = top-left, as the splats raster
    o_color = vec4(gsBackdrop(pc.bd_tan, pc.bd_tint, pc.bd_params, uv, floor(gl_FragCoord.xy)), 1.0);
}
