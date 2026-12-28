// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  When two views of one frame can draw the splats in the same order.
 *
 * The graphics renderer (gs_adreno_renderer.h) sorts by view-space depth, the
 * distance along the view's forward axis: depth(p) = dot(forward, p) + offset.
 * The views of one display are parallel (off-axis projection), so `forward` is
 * the same and two views' depths differ by a constant. A constant moves no
 * splat past another, so the back-to-front order of one view IS the order of
 * the other, wherever the eyes are.
 *
 * Two things can break that, and gsCanShareSort() checks both:
 *   - the axes are not the same (toed-in or unrelated views);
 *   - the depth window the first view quantised its keys over does not cover
 *     what the second one needs. Depths outside the window fall into one key
 *     and are not ordered among themselves. So a sort that may be shared keys a
 *     slightly wider window (gsPadSortWindow) than its own view needs.
 *
 * Pure C++, no Vulkan. Test: gs_sort_share_test.
 */
#pragma once

//! What a view's sort order depends on.
struct GsSortView {
    float forward[3] = {0.0f, 0.0f, 0.0f};  //!< unit; the direction depth grows in
    float offset = 0.0f;                    //!< depth(p) = dot(forward, p) + offset
    float depthMin = 0.0f;                  //!< the depths this view draws (unpadded)
    float depthMax = 0.0f;
    bool valid = false;
};

//! Largest angle between two views' forward axes that still counts as parallel,
//! in radians. Located views share one orientation, so their axes agree to float
//! rounding; this only has to sit well above that.
constexpr float kGsSortShareMaxAngle = 1.0e-3f;

//! How far the second view's window may stick out of the first one's, as a
//! fraction of the first one's length: the padding gsPadSortWindow() adds.
constexpr float kGsSortShareWindowSlack = 0.05f;

//! From a column-major OpenXR view matrix (-Z forward), and the depth window in
//! that view's units. A uniform scale in the matrix is divided out.
GsSortView gsSortViewOf(const float viewMatrix[16], float depthMin, float depthMax);

//! Widen a view's depth window at both ends by what gsCanShareSort() lets another
//! view's stick out. Key a sort that may be shared over the result.
void gsPadSortWindow(float& depthMin, float& depthMax);

//! True when the order sorted for `lead` is right for `view` too.
bool gsCanShareSort(const GsSortView& lead, const GsSortView& view);
