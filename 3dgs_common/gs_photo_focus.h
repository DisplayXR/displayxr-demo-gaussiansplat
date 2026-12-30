// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The user's Focus steps on a photo scene: which depth of it sits on the glass.
 *
 * On the CAMERA rig step n puts the zero-parallax plane at d0 * 1.15^n (n > 0: further away, so more of the scene
 * comes forward of the display and the background moves less with the head). It is an
 * offset on the DECLARED convergence only: GsCameraRig::focusLocal, the orbit centre,
 * stays where the file put it.
 *
 * On the DISPLAY rig (the same photo shown as an object) step 0 has the orbit centre on
 * the glass, and step n the depth 1.15^n times as far from the PHOTO's camera: the same
 * depths and the same range as on the camera rig, whatever distance the display rig's eye
 * stands at. The rig's factors stay 1. The virtual display moves along its own normal and
 * its height grows with the eye's distance (GsObjectFocusFor), so the eye keeps its place
 * in the scene: the picture stays the same size, only the depth on the glass changes.
 *
 * The plane stays within the depths the scene has content at (GsPhotoFocusRangeFor).
 *
 * Header-only and free of OpenXR; unit test: gs_photo_focus_test.cpp.
 */
#pragma once

#include "gs_camera_rig.h"  // GsCameraRig, GsDepthSample
#include "gs_viewpoints.h"  // GsDisplayEyeDistance

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

constexpr float kGsPhotoFocusStep = 1.15f;
//! The share of the gaussians in view left out at either end of the depth range.
constexpr float kGsPhotoFocusTail = 0.05f;
//! The range when the cloud was not measured, in units of the authored distance.
constexpr float kGsPhotoFocusFallbackNear = 0.5f;
constexpr float kGsPhotoFocusFallbackFar = 3.0f;
//! Fewer samples in view than this do not make a range.
constexpr size_t kGsPhotoFocusMinSamples = 100;

struct GsPhotoFocusRange {
    float authoredM = 0.0f;  //!< d0
    float nearM = 0.0f, farM = 0.0f;
    bool  measured = false;  //!< from the cloud; false: the fallback factors
};

//! Where Focus may put the plane for `rig`: the 5th to 95th percentile of the forward
//! depth of what the photo's frame holds, seen from the rest camera, always including
//! the authored distance itself. O(samples): call it when a view is framed.
inline GsPhotoFocusRange GsPhotoFocusRangeFor(const GsCameraRig& rig,
                                              const std::vector<GsDepthSample>& samples) {
    GsPhotoFocusRange r;
    r.authoredM = rig.pivotM;
    r.nearM = kGsPhotoFocusFallbackNear * r.authoredM;
    r.farM = kGsPhotoFocusFallbackFar * r.authoredM;

    // The rest camera's axes (right, up, back): the columns of its rotation.
    const float x = rig.restRotation[0], y = rig.restRotation[1];
    const float z = rig.restRotation[2], w = rig.restRotation[3];
    const float right[3] = {1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y)};
    const float up[3] = {2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x)};
    const float back[3] = {2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y)};
    const float tanW = rig.TanHalfPhotoW(), tanH = rig.TanHalfPhotoH();

    std::vector<std::pair<float, float>> depth;  // forward depth, weight
    double total = 0.0;
    for (const GsDepthSample& s : samples) {
        const float d[3] = {s.position[0] - rig.restPosition[0], s.position[1] - rig.restPosition[1],
                            s.position[2] - rig.restPosition[2]};
        const float fwd = -(d[0] * back[0] + d[1] * back[1] + d[2] * back[2]);
        if (!(fwd >= kGsPivotMinM) || !std::isfinite(fwd) || !(s.weight > 0.0f)) continue;
        if (std::fabs(d[0] * right[0] + d[1] * right[1] + d[2] * right[2]) > tanW * fwd) continue;
        if (std::fabs(d[0] * up[0] + d[1] * up[1] + d[2] * up[2]) > tanH * fwd) continue;
        depth.push_back({fwd, s.weight});
        total += s.weight;
    }
    if (depth.size() < kGsPhotoFocusMinSamples) return r;
    std::sort(depth.begin(), depth.end());
    const auto at = [&](double share) {
        double sum = 0.0;
        for (const auto& p : depth) {
            sum += p.second;
            if (sum >= share * total) return p.first;
        }
        return depth.back().first;
    };
    r.nearM = std::min(at(kGsPhotoFocusTail), r.authoredM);
    r.farM = std::min(std::max(at(1.0 - kGsPhotoFocusTail), r.authoredM), kGsPivotMaxM);
    r.measured = true;
    return r;
}

//! The convergence distance of step `n`, metres. Step 0 is the authored one exactly.
inline float GsPhotoFocusDistance(const GsPhotoFocusRange& r, int n) {
    if (n == 0) return r.authoredM;
    const float d = r.authoredM * std::pow(kGsPhotoFocusStep, (float)n);
    return std::min(std::max(d, r.nearM), r.farM);
}

//! `n` without the steps that lie wholly past the end of the range, so that a press the
//! other way always moves the plane. The last step kept lands on the end itself.
inline int GsPhotoFocusClampStep(const GsPhotoFocusRange& r, int n) {
    while (n > 0 && GsPhotoFocusDistance(r, n - 1) >= r.farM) n--;
    while (n < 0 && GsPhotoFocusDistance(r, n + 1) <= r.nearM) n++;
    return n;
}

//! The range while the display rig shows the photo scene: `photo` is the camera rig the same
//! view resolves to, `center` the display rig's orbit centre. Distances are from the photo's
//! camera, as on that rig; authoredM is the centre's.
inline GsPhotoFocusRange GsObjectFocusRangeFor(GsCameraRig photo, const float center[3],
                                               const std::vector<GsDepthSample>& samples) {
    const float* q = photo.restRotation;
    const float back[3] = {2 * (q[0] * q[2] + q[3] * q[1]), 2 * (q[1] * q[2] - q[3] * q[0]),
                           1 - 2 * (q[0] * q[0] + q[1] * q[1])};
    float z = 0.0f;
    for (int i = 0; i < 3; i++) z += (center[i] - photo.restPosition[i]) * back[i];
    photo.SetFocusLocal(0.0f, 0.0f, z);
    return GsPhotoFocusRangeFor(photo, samples);
}

//! What a Focus step makes of the display rig.
struct GsObjectFocus {
    float heightScale = 1.0f;  //!< multiplies the virtual display height
    float backM = 0.0f;        //!< how far the display moves away from the viewer, along its normal
    //! The near plane's distance in front of the display, as a share of the scaled height: the
    //! plane stays where step 0 has it in the scene, so no content is cut away or let in.
    float nearShare = 1.0f;
};

//! Step `n` for a display rig `fitVHeight` high that the user zoomed by `zoom`. Zoomed in,
//! the eye is closer and the display moves by as much less: the depth on the panel is that
//! of the unzoomed picture.
inline GsObjectFocus GsObjectFocusFor(const GsPhotoFocusRange& r, int n, float fitVHeight, float zoom,
                                      float displayHeightM, float nominalDistanceM) {
    GsObjectFocus f;
    const float d = GsDisplayEyeDistance(fitVHeight, displayHeightM, nominalDistanceM);
    if (n == 0 || !(r.authoredM > 0.0f) || !(d > 0.0f) || !(zoom > 0.0f)) return f;
    const float back = std::max(GsPhotoFocusDistance(r, n) - r.authoredM, -0.75f * d);  // never at the eye
    f.heightScale = 1.0f + back / d;
    f.backM = back / zoom;
    f.nearShare = (fitVHeight + back) / (fitVHeight * f.heightScale);
    return f;
}
