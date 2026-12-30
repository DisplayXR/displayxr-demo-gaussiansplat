// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for a photo scene's Focus steps on both rigs (gs_photo_focus.h), for
 *         the cone it turns in (GsPhotoCone) and for which scenes count as photo scenes
 *         (GsIsPhotoScene). No GPU, no OpenXR. Exit code 0 = all passed.
 *
 *         With scene files as arguments: what each Focus step means for them.
 *         `--window=WxH` and `--display=<height m>,<viewing distance m>` set the display
 *         the Object numbers are for.
 */

#include "gs_photo_focus.h"
#include "gs_scene_fit.h"
#include "gs_scene_prepare.h"

#include <cstdio>
#include <string>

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
}

void TestCone() {
    const float cap = GsPhotoCone::HalfAngleRad();
    CHECK_NEAR(cap, 0.2617994, 1e-6);
    // The Object orbit: about a heading of its own.
    GsPhotoCone c;
    c.yaw = 0.6f;
    c.pitch = -0.1f;
    float y = 3.0f, p = -3.0f;
    c.Clamp(y, p);
    CHECK_NEAR(y, 0.6f + cap, 1e-6);
    CHECK_NEAR(p, -0.1f - cap, 1e-6);
    y = 0.7f;
    p = 0.0f;
    c.Clamp(y, p);
    CHECK(y == 0.7f && p == 0.0f);
    // At 0, 0 it is the camera rig's clamp.
    float y0 = 1.0f, p0 = -1.0f, y1 = 1.0f, p1 = -1.0f;
    GsPhotoCone().Clamp(y0, p0);
    GsCameraRig().ClampOrbit(y1, p1);
    CHECK(y0 == y1 && p0 == p1);
    // Half the window reaches the edge.
    CHECK_NEAR(GsPhotoCone::DragRadPerPx(1000.0f) * 500.0f, cap, 1e-6);
    // The ease back starts inside the cone, never passes the centre, and lands on it.
    y = 3.0f;
    p = -3.0f;
    float last = 10.0f;
    for (int i = 0; i < 600; i++) {
        c.Relax(1.0f / 60.0f, y, p);
        CHECK(y >= c.yaw && y <= c.yaw + cap && y <= last);
        CHECK(p <= c.pitch && p >= c.pitch - cap);
        last = y;
    }
    CHECK(y == c.yaw && p == c.pitch);
}

void TestObjectFocus() {
    // The photo's camera at (5, 0, 0) turned 90 degrees left (looking at -x), converging at
    // 3 m on content 1..11 m away; the object's orbit centre stands 4 m away, off-axis.
    GsCameraRig photo = Rig(3.0f);
    photo.restRotation[1] = photo.restRotation[3] = 0.70710678f;
    photo.restPosition[0] = 5.0f;
    const float center[3] = {1.0f, 0.3f, -0.2f};
    std::vector<GsDepthSample> s;
    for (int i = 0; i <= 1000; i++) s.push_back(At(5.0f - (1.0f + 0.01f * i), 0.0f, 0.0f));
    const GsPhotoFocusRange r = GsObjectFocusRangeFor(photo, center, s);
    const GsPhotoFocusRange scene = GsPhotoFocusRangeFor(photo, s);
    CHECK(r.measured);
    CHECK_NEAR(r.authoredM, 4.0f, 1e-5);
    CHECK(r.nearM == scene.nearM && r.farM == scene.farM);  // the camera rig's range

    const float H = 0.2f, N = 0.6f, vH = 1.5f;
    const float D = GsDisplayEyeDistance(vH, H, N);
    CHECK_NEAR(D, 4.5f, 1e-5);

    // Step 0 is the rig as it was, exactly.
    GsObjectFocus f = GsObjectFocusFor(r, 0, vH, 1.0f, H, N);
    CHECK(f.heightScale == 1.0f && f.backM == 0.0f && f.nearShare == 1.0f);

    for (int n = -7; n <= 7; n++) {
        f = GsObjectFocusFor(r, n, vH, 1.0f, H, N);
        const float d = GsDisplayEyeDistance(vH * f.heightScale, H, N);
        // The glass stands at the depth the step names, from the photo's camera...
        CHECK_NEAR(r.authoredM + f.backM, GsPhotoFocusDistance(r, n), 1e-4);
        // ...and the eye has not moved: its distance grew by what the display went back.
        CHECK_NEAR(d - f.backM, D, 1e-4);
        // The picture's height and the near plane, seen from there, are those of step 0.
        CHECK_NEAR(vH * f.heightScale / d, vH / D, 1e-5);
        CHECK_NEAR(d - vH * f.heightScale * f.nearShare, D - vH, 1e-4);
        // "+" is further away on both rigs: the background closer to the glass, the subject
        // further out. "-" the other way.
        CHECK(n == 0 || (f.backM > 0.0f) == (n > 0));
        CHECK(n == 0 || (GsPhotoFocusDistance(scene, n) > scene.authoredM) == (n > 0));
    }

    // Zoomed in 4x: the same scale, a quarter of the way, the eye still in its place.
    f = GsObjectFocusFor(r, 2, vH, 1.0f, H, N);
    const GsObjectFocus z = GsObjectFocusFor(r, 2, vH, 4.0f, H, N);
    CHECK(z.heightScale == f.heightScale && z.nearShare == f.nearShare);
    CHECK_NEAR(z.backM, 0.25f * f.backM, 1e-6);
    CHECK_NEAR(GsDisplayEyeDistance(vH / 4.0f * z.heightScale, H, N) - z.backM, D / 4.0f, 1e-4);
    // The glass never reaches the eye, however small the picture is.
    CHECK(GsObjectFocusFor(r, -50, 0.1f, 1.0f, H, N).heightScale >= 0.25f);
    // Nothing framed yet: neutral.
    CHECK(GsObjectFocusFor(GsPhotoFocusRange(), 3, vH, 1.0f, H, N).heightScale == 1.0f);
}

// One rig's steps: which depth is on the glass, from the photo's camera, the share of the
// content in front of it, and the separation of the nearest and furthest content on the
// panel in % of the picture's width (+ behind the glass). `eyes` / `eyeBack`: the spread of
// the rendered pair, and how far behind the photo's camera it stands, scene units.
void PrintSteps(const char* name, const GsPhotoFocusRange& r, const std::vector<GsDepthSample>& samples,
                float cameraZ, float eyes, float eyeBack, float tanHalfW, float nearC, float farC) {
    std::printf("  %s: step 0 at %.3f m, range %.3f .. %.3f m (%s)\n", name, r.authoredM, r.nearM, r.farM,
                r.measured ? "content depth" : "not measured");
    for (int n = -50; n <= 50; n++) {
        if (GsPhotoFocusClampStep(r, n) != n) continue;
        const float d = GsPhotoFocusDistance(r, n);
        double front = 0.0, total = 0.0;
        for (const GsDepthSample& s : samples) {
            total += s.weight;
            if (cameraZ - s.position[2] < d) front += s.weight;
        }
        const auto sep = [&](float z) {
            return 100.0f * eyes * (1.0f / (d + eyeBack) - 1.0f / (z + eyeBack)) / (2.0f * tanHalfW);
        };
        std::printf("    %+d: %.3f m, %.0f%% of the content in front; separation %+.2f%% (%.2f m) .. %+.2f%% (%.2f m)\n",
                    n, d, total > 0.0 ? 100.0 * front / total : 0.0, sep(nearC), nearC, sep(farC), farC);
    }
}

// For a photo whose rest camera looks down -z (what a lift writes).
int Report(const std::string& path, float winW, float winH, float H, float N) {
    std::vector<GsVertex> v;
    GsSceneCamera cam;
    std::string err;
    if (!GsParseSceneFile(path, v, cam, err)) {
        std::printf("FAIL %s: %s\n", path.c_str(), err.c_str());
        return 1;
    }
    GsSceneMeasurements m = GsMeasureScene(v);
    if (m.depthSamples.empty()) m.depthSamples = GsSampleDepth(v);
    const GsFitBounds b = GsResolveFitBounds(v.data(), v.size(), 64u);
    GsRigResolveInput in;
    in.measurements = &m;
    GsCameraRig rig;
    std::printf("%s: photo scene %s\n", path.c_str(), GsIsPhotoScene(cam, GsDetectPhotoLift(m, b)) ? "yes" : "no");
    if (!GsResolveCameraRig(cam, GsRigFlags(), in, rig, &err)) return 1;
    std::printf("  focus from %s, baseline %.4f m\n", rig.focusSource.c_str(), rig.baselineM);
    const float camZ = rig.restPosition[2];
    // The nearest and furthest content: the 2nd and 95th percentile.
    std::vector<float> z;
    for (const GsDepthSample& s : m.depthSamples) z.insert(z.end(), (size_t)std::max(1.0f, s.weight), camZ - s.position[2]);
    std::sort(z.begin(), z.end());
    const float nearC = z[z.size() / 50], farC = z[z.size() * 95 / 100];
    const float aspect = winW / winH;
    PrintSteps("Scene", GsPhotoFocusRangeFor(rig, m.depthSamples), m.depthSamples, camZ, rig.baselineM, 0.0f,
               std::tan(0.5f * rig.VerticalFovRad(aspect)) * aspect, nearC, farC);
    const float vH = GsFitFrameEx(b, winW, winH, 0.88f, 0.0f, 0.0f).vHeightFlat;
    const float D = GsDisplayEyeDistance(vH, H, N);
    float ipd = 1.0f, par = 1.0f;
    GsCalmDisplayRig(m.depthSamples, b.center, 0.0f, 0.0f, vH, H, N, ipd, par);
    std::printf("  Object: centre (%.3f %.3f %.3f), height %.3f, eye %.3f from it, comfort factor %.2f\n",
                b.center[0], b.center[1], b.center[2], vH, D, ipd);
    PrintSteps("Object", GsObjectFocusRangeFor(rig, b.center, m.depthSamples), m.depthSamples, camZ,
               ipd * kGsNominalHumanIpdM * vH / H, b.center[2] + D - camZ, 0.5f * vH * aspect / D, nearC, farC);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    float w = 1920.0f, h = 1200.0f, dispH = 0.2f, dispN = 0.6f;
    int files = 0, failed = 0;
    for (int i = 1; i < argc; i++) {
        if (std::sscanf(argv[i], "--window=%fx%f", &w, &h) == 2) continue;
        if (std::sscanf(argv[i], "--display=%f,%f", &dispH, &dispN) == 2) continue;
        files++;
        failed += Report(argv[i], w, h, dispH, dispN);
    }
    if (files) return failed ? 1 : 0;
    TestPhotoScene();
    TestCone();
    TestObjectFocus();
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
