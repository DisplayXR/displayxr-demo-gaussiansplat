// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for the camera rig's Focus steps (gs_photo_focus.h) and for
 *         which scenes count as photo scenes (GsIsPhotoScene).
 *         No GPU, no OpenXR. Exit code 0 = all passed.
 */

#include "gs_photo_focus.h"

#include <cstdio>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                               \
        }                                                               \
    } while (0)
#define CHECK_NEAR(a, b, tol) CHECK(std::fabs((double)(a) - (double)(b)) <= (tol))

GsCameraRig Rig(float focusM) {
    GsCameraRig r;
    r.valid = true;
    r.fx = r.fy = 1000.0f;
    r.width = r.height = 1000;
    r.SetFocusLocal(0.0f, 0.0f, -focusM);
    return r;
}

GsDepthSample At(float x, float y, float z, float weight = 1.0f) {
    return {{x, y, z}, 0.01f, 1.0f, weight, 0.5f};
}

void TestFallback() {
    const GsPhotoFocusRange r = GsPhotoFocusRangeFor(Rig(2.0f), {});
    CHECK(!r.measured);
    CHECK_NEAR(r.nearM, 1.0f, 1e-5);
    CHECK_NEAR(r.farM, 6.0f, 1e-5);
}

void TestMeasured() {
    // 1..11 m evenly, a far outlier, things behind the camera and outside the frame.
    std::vector<GsDepthSample> s;
    for (int i = 0; i <= 1000; i++) s.push_back(At(0.0f, 0.0f, -(1.0f + 0.01f * i)));
    s.push_back(At(0.0f, 0.0f, -900.0f));
    for (int i = 0; i < 500; i++) s.push_back(At(0.0f, 0.0f, 50.0f));
    for (int i = 0; i < 500; i++) s.push_back(At(100.0f, 0.0f, -50.0f));
    GsPhotoFocusRange r = GsPhotoFocusRangeFor(Rig(3.0f), s);
    CHECK(r.measured);
    CHECK_NEAR(r.nearM, 1.5f, 0.03);
    CHECK_NEAR(r.farM, 10.5f, 0.03);
    // The authored distance is always inside.
    r = GsPhotoFocusRangeFor(Rig(20.0f), s);
    CHECK_NEAR(r.farM, 20.0f, 1e-4);

    // Weights count: one heavy sample stands for many.
    std::vector<GsDepthSample> h = s;
    h.push_back(At(0.0f, 0.0f, -30.0f, 1000.0f));
    CHECK_NEAR(GsPhotoFocusRangeFor(Rig(3.0f), h).farM, 30.0f, 1e-3);

    // Depth is along the rest camera's own axis: turned 90 degrees left, it looks at -x.
    GsCameraRig turned = Rig(3.0f);
    turned.restRotation[1] = turned.restRotation[3] = 0.70710678f;
    turned.restPosition[0] = 5.0f;
    std::vector<GsDepthSample> side;
    for (int i = 0; i <= 1000; i++) side.push_back(At(5.0f - (1.0f + 0.01f * i), 0.0f, 0.0f));
    r = GsPhotoFocusRangeFor(turned, side);
    CHECK(r.measured);
    CHECK_NEAR(r.nearM, 1.5f, 0.03);
    CHECK_NEAR(r.farM, 10.5f, 0.03);
}

void TestSteps() {
    GsPhotoFocusRange r;
    r.authoredM = 2.0f;
    r.nearM = 1.0f;
    r.farM = 3.0f;
    CHECK(GsPhotoFocusDistance(r, 0) == 2.0f);
    CHECK_NEAR(GsPhotoFocusDistance(r, 1), 2.3f, 1e-5);
    CHECK_NEAR(GsPhotoFocusDistance(r, -1), 2.0f / 1.15f, 1e-5);
    CHECK_NEAR(GsPhotoFocusDistance(r, 50), 3.0f, 1e-6);
    CHECK_NEAR(GsPhotoFocusDistance(r, -50), 1.0f, 1e-6);
    // 1.15^3 > 1.5: the third step lands on the end, and no press is dead on the way back.
    CHECK(GsPhotoFocusClampStep(r, 50) == 3);
    CHECK(GsPhotoFocusClampStep(r, 3) == 3);
    CHECK(GsPhotoFocusClampStep(r, 2) == 2);
    CHECK(GsPhotoFocusClampStep(r, -50) == -5);
    CHECK(GsPhotoFocusDistance(r, 2) < GsPhotoFocusDistance(r, 3));
    CHECK(GsPhotoFocusDistance(r, -4) > GsPhotoFocusDistance(r, -5));
    // The authored distance at the end of the range: no step that way at all.
    r.farM = 2.0f;
    CHECK(GsPhotoFocusClampStep(r, 1) == 0);
}

void TestPhotoScene() {
    GsPhotoLiftSignature lift, scan;
    lift.isPhotoLift = true;
    GsSceneCamera none, block, object;
    block.present = true;
    object.present = object.hasRigHint = true;
    object.rigHint = GsRigKind::Display;
    CHECK(!GsIsPhotoScene(none, scan));
    CHECK(GsIsPhotoScene(none, lift));
    CHECK(GsIsPhotoScene(block, scan));
    CHECK(!GsIsPhotoScene(object, lift));  // the file asks for the display rig

    // The Object | Scene switch is offered only where this is false.
    CHECK(!GsHasCaptureCamera(none));
    CHECK(!GsHasCaptureCamera(block));  // no intrinsics: the framing is still a guess
    block.fx = block.fy = 1000.0f;
    CHECK(GsHasCaptureCamera(block));
    object.fx = object.fy = 1000.0f;
    CHECK(!GsHasCaptureCamera(object));
    block.authored = true;
    CHECK(!GsHasCaptureCamera(block));
}

}  // namespace

int main() {
    TestPhotoScene();
    TestFallback();
    TestMeasured();
    TestSteps();
    if (g_failures) {
        std::printf("gs_photo_focus_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gs_photo_focus_test: all passed\n");
    return 0;
}
