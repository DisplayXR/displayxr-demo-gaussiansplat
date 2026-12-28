// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//! @file  Implementation of gs_sort_share.h.

#include "gs_sort_share.h"

#include <cmath>

GsSortView gsSortViewOf(const float m[16], float depthMin, float depthMax)
{
    GsSortView v;
    // The view matrix's Z row, negated: OpenXR looks down -Z, depth is positive.
    const float x = -m[2], y = -m[6], z = -m[10];
    const float len = std::sqrt(x * x + y * y + z * z);
    if (!(len > 1.0e-12f) || !std::isfinite(len)) return v;
    v.forward[0] = x / len;
    v.forward[1] = y / len;
    v.forward[2] = z / len;
    v.offset = -m[14] / len;
    v.depthMin = depthMin / len;
    v.depthMax = depthMax / len;
    v.valid = std::isfinite(v.offset) && std::isfinite(v.depthMin) && std::isfinite(v.depthMax) &&
              v.depthMax > v.depthMin;
    return v;
}

void gsPadSortWindow(float& depthMin, float& depthMax)
{
    const float pad = kGsSortShareWindowSlack * (depthMax - depthMin);
    depthMin -= pad;
    depthMax += pad;
}

bool gsCanShareSort(const GsSortView& lead, const GsSortView& view)
{
    if (!lead.valid || !view.valid) return false;
    const float* a = lead.forward;
    const float* b = view.forward;
    if (!(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] > 0.0f)) return false;
    // |a x b| = sin(angle): exact near zero, where a dot product is not.
    const float cx = a[1] * b[2] - a[2] * b[1];
    const float cy = a[2] * b[0] - a[0] * b[2];
    const float cz = a[0] * b[1] - a[1] * b[0];
    if (!(std::sqrt(cx * cx + cy * cy + cz * cz) <= kGsSortShareMaxAngle)) return false;
    // The second view's window, in the first one's depths.
    const float shift = view.offset - lead.offset;
    const float slack = kGsSortShareWindowSlack * (lead.depthMax - lead.depthMin);
    return view.depthMin - shift >= lead.depthMin - slack &&
           view.depthMax - shift <= lead.depthMax + slack;
}
