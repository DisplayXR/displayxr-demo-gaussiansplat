// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for stored viewpoints (gs_viewpoints.h): the choice of move,
 *         the interpolated move between two views (ends exact, spread eased down
 *         mid-flight, duration growing with the move, latest step wins with no
 *         jump, display <-> camera through the shared convert-then-lerp), the
 *         display-rig placement rule, stepping, and the clip / backdrop helpers.
 *         No GPU, no OpenXR. Exit code 0 = all passed.
 */

#include "gs_viewpoints.h"

#include <cmath>
#include <cstdio>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

#define CHECK_NEAR(a, b, tol)                                                      \
    do {                                                                           \
        const double a_ = (a), b_ = (b);                                           \
        if (!(std::fabs(a_ - b_) <= (tol))) {                                      \
            std::printf("FAIL %s:%d: %s = %.6f, expected %.6f (tol %.1e)\n",       \
                        __FILE__, __LINE__, #a, a_, b_, (double)(tol));            \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

dxr_rig_display_info Info() {
    dxr_rig_display_info i;
    i.physical_height_m = 0.2f;
    i.aspect = 1.6f;
    i.nominal_distance_m = 0.5f;
    return i;
}

dxr_rig Display(float yawDeg, float vH, float cx = 0.0f) {
    dxr_rig r = {};
    r.type = DXR_RIG_DISPLAY;
    float q[4];
    GsQuatFromYawPitch(yawDeg * 0.017453293f, 0.0f, q);
    r.u.display.pose.orientation = {q[0], q[1], q[2], q[3]};
    r.u.display.pose.position = {cx, 0.0f, 0.0f};
    r.u.display.virtual_display_height = vH;
    r.u.display.ipd_factor = 1.0f;
    r.u.display.parallax_factor = 1.0f;
    r.u.display.perspective_factor = 1.0f;
    return r;
}

dxr_rig Camera(float yawDeg, float z, float invd, float htan, float ipd) {
    dxr_rig r = {};
    r.type = DXR_RIG_CAMERA;
    float q[4];
    GsQuatFromYawPitch(yawDeg * 0.017453293f, 0.0f, q);
    r.u.camera.pose.orientation = {q[0], q[1], q[2], q[3]};
    r.u.camera.pose.position = {0.0f, 0.0f, z};
    r.u.camera.inv_convergence_distance = invd;
    r.u.camera.half_tan_vfov = htan;
    r.u.camera.m2v = 1.0f;
    r.u.camera.ipd_factor = ipd;
    r.u.camera.parallax_factor = 1.0f;
    return r;
}

float PoseDiff(const dxr_pose& a, const dxr_pose& b) {
    const float dq = std::fabs(a.orientation.x * b.orientation.x + a.orientation.y * b.orientation.y +
                               a.orientation.z * b.orientation.z + a.orientation.w * b.orientation.w);
    const float dx = a.position.x - b.position.x, dy = a.position.y - b.position.y,
                dz = a.position.z - b.position.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz) + (1.0f - std::fmin(1.0f, dq));
}

const dxr_pose& PoseOf(const dxr_rig& r) {
    return r.type == DXR_RIG_DISPLAY ? r.u.display.pose : r.u.camera.pose;
}
float IpdOf(const dxr_rig& r) {
    return r.type == DXR_RIG_DISPLAY ? r.u.display.ipd_factor : r.u.camera.ipd_factor;
}

// Run one move with a fixed `live` target; return the submitted descriptors.
struct Run {
    dxr_rig first, mid, last;
    float minIpd = 1e9f;
    float seconds = 0.0f;
    int frames = 0;
};
Run Fly(GsViewpoints& vp, const dxr_rig& from, const dxr_rig& to) {
    Run r;
    dxr_rig out;
    vp.Filter(from, &out);  // the last frame before the step
    vp.trans.StartMove(vp.lastRig, Info(), 1);
    const float dt = 1.0f / 60.0f;
    bool haveMid = false;
    for (int f = 0; f < 600; f++) {
        if (f > 0) vp.trans.Update(dt);
        vp.Filter(to, &out);
        if (f == 0) r.first = out;
        r.minIpd = std::fmin(r.minIpd, IpdOf(out));
        if (!haveMid && vp.trans.MoveProgress() >= 0.5f) { r.mid = out; haveMid = true; }
        r.frames = f;
        if (!vp.trans.Active()) break;
    }
    r.last = out;
    r.seconds = vp.trans.MoveSeconds();
    return r;
}

void TestChoice() {
    std::printf("[choice of move]\n");
    using H = GsViewTransitionHint;
    using K = GsViewTransitionKind;
    // The default is the interpolated move for any pair of views.
    CHECK(GsChooseViewTransition(H::Auto, false, 5.0f) == K::Move);
    CHECK(GsChooseViewTransition(H::Auto, false, 170.0f) == K::Move);
    CHECK(GsChooseViewTransition(H::Auto, true, 60.0f) == K::Move);
    CHECK(GsChooseViewTransition(H::Move, true, 60.0f) == K::Move);
    // Fade and cut only when the entry asks.
    CHECK(GsChooseViewTransition(H::Fade, false, 5.0f) == K::Fade);
    CHECK(GsChooseViewTransition(H::Fade, true, 5.0f) == K::Fade);
    CHECK(GsChooseViewTransition(H::Cut, true, 170.0f) == K::Cut);
}

void TestSameRigMove() {
    std::printf("[same-rig move]\n");
    GsViewpoints vp;
    const dxr_rig a = Display(0.0f, 1.0f), b = Display(12.0f, 1.0f);
    Run r = Fly(vp, a, b);
    CHECK(PoseDiff(PoseOf(r.first), PoseOf(a)) < 1e-4f);  // no pop at the start
    CHECK(PoseDiff(PoseOf(r.last), PoseOf(b)) < 1e-6f);   // lands exactly
    CHECK_NEAR(IpdOf(r.first), 1.0f, 1e-3);
    CHECK_NEAR(IpdOf(r.last), 1.0f, 1e-6);
    CHECK(r.minIpd < 0.9f && r.minIpd > 0.3f);  // eased down mid-flight, a short hop
    CHECK_NEAR(r.seconds, kGsViewHopSeconds, 1e-4);
    // Mid-way the orientation is half way (slerp, smoothstep at 0.5 = 0.5).
    float y = 0.0f, p = 0.0f;
    const dxr_pose& m = PoseOf(r.mid);
    const float q[4] = {m.orientation.x, m.orientation.y, m.orientation.z, m.orientation.w};
    GsYawPitchFromQuat(q, y, p);
    CHECK(std::fabs(y * 57.29578f - 6.0f) < 1.0f);
}

void TestTiming() {
    std::printf("[smoothstep timing]\n");
    GsViewpoints vp;
    const dxr_rig a = Display(0.0f, 1.0f), b = Display(12.0f, 1.0f);
    dxr_rig out;
    vp.Filter(a, &out);
    vp.trans.StartMove(vp.lastRig, Info(), 1);
    vp.Filter(b, &out);  // primes the duration
    vp.trans.Update(0.25f * vp.trans.MoveSeconds());
    vp.Filter(b, &out);
    float y = 0.0f, p = 0.0f;
    const dxr_pose& m = out.u.display.pose;
    const float q[4] = {m.orientation.x, m.orientation.y, m.orientation.z, m.orientation.w};
    GsYawPitchFromQuat(q, y, p);
    // smoothstep(0.25) = 0.15625 of the 12 degree turn (linear would be 3 degrees).
    CHECK_NEAR(y * 57.29578f, 12.0 * 0.15625, 0.2);
}

void TestComfort() {
    std::printf("[comfort clamp inside the lerp]\n");
    // A wide-baseline camera rig converging near: the comfort clamp bites. It
    // must act mid-flight and never at the two ends (no pop).
    GsViewpoints vp;
    const dxr_rig a = Camera(0.0f, 3.0f, 2.0f, 0.3f, 60.0f), b = Camera(10.0f, 3.0f, 2.5f, 0.3f, 60.0f);
    dxr_rig probe;
    const dxr_rig_display_info info = Info();
    dxr_rig_transition(&a, &b, &info, 0.5f, 0.0f, &probe);
    CHECK(probe.u.camera.inv_convergence_distance < 2.25f - 1e-3f);  // the clamp is active here
    Run r = Fly(vp, a, b);
    CHECK_NEAR(r.first.u.camera.inv_convergence_distance, 2.0f, 2e-3);
    CHECK_NEAR(r.last.u.camera.inv_convergence_distance, 2.5f, 1e-6);
    CHECK(r.mid.u.camera.inv_convergence_distance < 2.25f - 1e-3f);
}

void TestBigMove() {
    std::printf("[big move]\n");
    GsViewpoints vp;
    const dxr_rig a = Display(0.0f, 1.0f), b = Display(160.0f, 2.0f);
    Run r = Fly(vp, a, b);
    CHECK(r.seconds > kGsViewHopSeconds + 0.5f);
    CHECK(r.seconds <= kGsViewMoveMaxSeconds + 1e-4f);
    CHECK(r.minIpd < kGsViewHopIpdDip - 0.05f);  // a big move dips deeper
    CHECK(PoseDiff(PoseOf(r.last), PoseOf(b)) < 1e-6f);
    CHECK_NEAR(r.last.u.display.virtual_display_height, 2.0f, 1e-6);
    // vHeight log-lerps: geometric mean at the half-way point.
    CHECK_NEAR(r.mid.u.display.virtual_display_height, std::sqrt(2.0f), 0.08);
    // A step to the same view barely touches the depth.
    GsViewpoints vp2;
    Run z = Fly(vp2, a, a);
    CHECK(z.minIpd > 0.99f);
}

void TestCrossRig() {
    std::printf("[display <-> camera]\n");
    GsViewpoints vp;
    const dxr_rig a = Display(0.0f, 1.0f);
    const dxr_rig b = Camera(20.0f, 3.0f, 0.4f, 0.3f, 2.0f);
    Run r = Fly(vp, a, b);
    CHECK(r.first.type == DXR_RIG_CAMERA);
    // The first frame is the display rig, converted exactly: back-convert it.
    dxr_display_rig back;
    const dxr_rig_display_info info = Info();
    (void)dxr_view_rig_camera_to_display(&r.first.u.camera, &info, &back);
    CHECK(PoseDiff(back.pose, a.u.display.pose) < 2e-3f);
    CHECK_NEAR(back.virtual_display_height, 1.0f, 2e-3);
    CHECK(PoseDiff(PoseOf(r.last), PoseOf(b)) < 1e-6f);
    CHECK_NEAR(r.last.u.camera.inv_convergence_distance, 0.4f, 1e-6);  // no comfort pop at the end
    CHECK_NEAR(r.last.u.camera.ipd_factor, 2.0f, 1e-5);
    // Camera -> display lands on the display rig.
    GsViewpoints vp2;
    Run s = Fly(vp2, b, a);
    CHECK(s.first.type == DXR_RIG_DISPLAY);
    CHECK(PoseDiff(PoseOf(s.last), PoseOf(a)) < 1e-6f);
}

void TestRetarget() {
    std::printf("[latest step wins]\n");
    GsViewpoints vp;
    const dxr_rig a = Display(0.0f, 1.0f), b = Display(60.0f, 1.0f), c = Display(-40.0f, 1.5f);
    dxr_rig out;
    vp.Filter(a, &out);
    vp.trans.StartMove(vp.lastRig, Info(), 1);
    for (int f = 0; f < 25; f++) {
        if (f) vp.trans.Update(1.0f / 60.0f);
        vp.Filter(b, &out);
    }
    const dxr_rig before = out;
    const float ipdBefore = IpdOf(out);
    CHECK(vp.trans.Moving());
    // A new step mid-flight: the next frame continues from where the scene is.
    vp.trans.StartMove(vp.lastRig, Info(), 2);
    vp.Filter(c, &out);
    CHECK(PoseDiff(PoseOf(out), PoseOf(before)) < 1e-4f);
    CHECK_NEAR(IpdOf(out), ipdBefore, 0.02);
    for (int f = 0; f < 600 && vp.trans.Active(); f++) {
        vp.trans.Update(1.0f / 60.0f);
        vp.Filter(c, &out);
    }
    CHECK(PoseDiff(PoseOf(out), PoseOf(c)) < 1e-6f);
    CHECK_NEAR(IpdOf(out), 1.0f, 1e-6);
}

void TestFade() {
    std::printf("[fade on request]\n");
    GsViewpoints vp;
    const dxr_rig a = Display(0.0f, 1.0f), b = Display(30.0f, 1.0f);
    dxr_rig out;
    vp.Filter(a, &out);
    vp.trans.StartFade(vp.lastRig, 3);
    int cut = -1;
    float maxDip = 0.0f;
    for (int f = 0; f < 120 && vp.trans.Active(); f++) {
        vp.trans.Update(1.0f / 60.0f);
        const int c = vp.trans.TakeCut();
        if (c >= 0) cut = c;
        maxDip = std::fmax(maxDip, vp.DipAlpha());
        vp.Filter(cut >= 0 ? b : a, &out);
    }
    CHECK(cut == 3);
    CHECK(maxDip > 0.99f);
    CHECK(vp.DipAlpha() == 0.0f);
    CHECK(PoseDiff(PoseOf(out), PoseOf(b)) < 1e-6f);
}

void TestFadeInterrupted() {
    std::printf("[a step during a fade's lift]\n");
    GsViewpoints vp;
    const dxr_rig a = Display(0.0f, 1.0f), b = Display(30.0f, 1.0f), c = Display(-20.0f, 1.0f);
    dxr_rig out;
    vp.Filter(a, &out);
    vp.trans.StartFade(vp.lastRig, 3);
    const float dt = 1.0f / 60.0f;
    bool cut = false;
    // Dip, cut, then half way through the lift.
    for (int f = 0; f < 120; f++) {
        vp.trans.Update(dt);
        if (vp.trans.TakeCut() >= 0) cut = true;
        vp.Filter(cut ? b : a, &out);
        if (cut && vp.DipAlpha() < 0.6f) break;
    }
    CHECK(cut);
    const float dipBefore = vp.DipAlpha();
    const float ipdBefore = vp.trans.IpdScale();
    CHECK(dipBefore > 0.2f && dipBefore < 0.6f);
    // A new step now: the dip turns back from where it is, never jumps.
    vp.trans.StartMove(vp.lastRig, Info(), 4);  // a move request during a fade plays as a fade
    CHECK_NEAR(vp.DipAlpha(), dipBefore, 1e-4);
    CHECK_NEAR(vp.trans.IpdScale(), ipdBefore, 1e-4);
    float last = vp.DipAlpha(), maxStep = 0.0f;
    int cut2 = -1;
    for (int f = 0; f < 120 && vp.trans.Active(); f++) {
        vp.trans.Update(dt);
        const int t = vp.trans.TakeCut();
        if (t >= 0) cut2 = t;
        vp.Filter(cut2 >= 0 ? c : b, &out);
        maxStep = std::fmax(maxStep, std::fabs(vp.DipAlpha() - last));
        last = vp.DipAlpha();
    }
    CHECK(cut2 == 4);
    CHECK(maxStep < 0.15f);  // no one-frame pop anywhere
    CHECK(PoseDiff(PoseOf(out), PoseOf(c)) < 1e-6f);
}

void TestHelpers() {
    std::printf("[clip + backdrop in flight]\n");
    GsViewpoints vp;
    CHECK(vp.BackdropWeight(true) == 1.0f);
    CHECK(vp.BackdropWeight(false) == 0.0f);
    CHECK(vp.CameraNear(0.05f) == 0.05f);
    const dxr_rig a = Display(0.0f, 1.0f);
    const dxr_rig b = Camera(0.0f, 3.0f, 0.4f, 0.3f, 1.0f);
    dxr_rig out;
    vp.Filter(a, &out);
    vp.trans.StartMove(vp.lastRig, Info(), 1);
    vp.Filter(b, &out);
    // At the start the wall is fully there and the near plane is the display rig's.
    CHECK(vp.BackdropWeight(false) > 0.99f);
    const float d = 1.0f / out.u.camera.inv_convergence_distance;
    CHECK_NEAR(vp.CameraNear(0.05f), d * (1.0f - 2.0f * out.u.camera.half_tan_vfov), 1e-3);
    for (int f = 0; f < 600 && vp.trans.Active(); f++) {
        vp.trans.Update(1.0f / 60.0f);
        vp.Filter(b, &out);
    }
    CHECK(vp.BackdropWeight(false) == 0.0f);
    CHECK(vp.CameraNear(0.05f) == 0.05f);
    // A display-type descriptor in flight reports its pose and size.
    GsViewpoints v2;
    v2.Filter(Display(0.0f, 1.0f), &out);
    v2.trans.StartMove(v2.lastRig, Info(), 1);
    v2.Filter(Display(40.0f, 2.0f), &out);
    v2.trans.Update(0.4f);
    v2.Filter(Display(40.0f, 2.0f), &out);
    dxr_pose cp;
    float cvh = 0.0f;
    CHECK(v2.DisplayClip(&cp, &cvh));
    CHECK(PoseDiff(cp, out.u.display.pose) < 1e-6f);
    CHECK(cvh > 1.0f && cvh < 2.0f);
}

GsSceneCamera Block(float px, float py, float pz, bool focus, float fz) {
    GsSceneCamera c;
    c.present = true;
    c.hasRest = true;
    c.hasRigHint = true;
    c.rigHint = GsRigKind::Display;
    c.restPosition[0] = px; c.restPosition[1] = py; c.restPosition[2] = pz;
    c.hasFocus = focus;
    c.focusPoint[2] = fz;
    return c;
}

void TestPlacement() {
    std::printf("[display-rig placement]\n");
    const float H = 0.2f, N = 0.5f;
    // OpenCV rest at z = -2 looking +z, focus 2 m ahead: pivot at the origin,
    // vHeight puts the eye at the rest point.
    GsDisplayViewPose dv;
    CHECK(GsDisplayRigPlacement(Block(0, 0, -2, true, 2.0f), true, H, N, dv));
    CHECK_NEAR(dv.center[0], 0.0, 1e-5);
    CHECK_NEAR(dv.center[1], 0.0, 1e-5);
    CHECK_NEAR(dv.center[2], 0.0, 1e-5);
    CHECK_NEAR(dv.vHeight, 2.0 * H / N, 1e-5);
    CHECK_NEAR(GsDisplayEyeDistance(dv.vHeight, H, N), 2.0, 1e-5);
    // An opening view without rig "display" is not placed (today's fit stands).
    GsSceneCamera noHint = Block(0, 0, -2, true, 2.0f);
    noHint.hasRigHint = false;
    CHECK(!GsDisplayRigPlacement(noHint, true, H, N, dv));
    // ...but a viewpoint entry always is.
    CHECK(GsDisplayRigPlacement(noHint, false, H, N, dv));
    // No focus of its own: turn about the scene centre, keep the fit size.
    const float centre[3] = {0.3f, 0.1f, -0.2f};
    CHECK(GsDisplayRigPlacement(Block(0, 0, -2, false, 0.0f), true, H, N, dv, centre));
    CHECK_NEAR(dv.center[0], 0.3, 1e-6);
    CHECK_NEAR(dv.center[2], -0.2, 1e-6);
    CHECK(dv.vHeight == 0.0f);
    // An inherited focus (the opening view's distance) is not the entry's own.
    GsSceneCamera inh = Block(0, 0, -2, true, 7.0f);
    inh.focusSourceLabel = kGsInheritedFocusLabel;
    CHECK(GsDisplayRigPlacement(inh, false, H, N, dv, centre));
    CHECK(dv.vHeight == 0.0f);
    // The authoring print round-trips through the placement.
    float rp[3], rq[4];
    const float c2[3] = {1.0f, 0.5f, -3.0f};
    GsDisplayViewEntryPose(c2, 0.6f, -0.2f, 0.8f, H, N, rp, rq);
    float y = 0.0f, p = 0.0f;
    GsYawPitchFromQuat(rq, y, p);
    CHECK_NEAR(y, 0.6, 1e-4);
    CHECK_NEAR(p, -0.2, 1e-4);
    const float ex = rp[0] - c2[0], ey = rp[1] - c2[1], ez = rp[2] - c2[2];
    CHECK_NEAR(std::sqrt(ex * ex + ey * ey + ez * ez), GsDisplayEyeDistance(0.8f, H, N), 1e-4);
}

void TestNav() {
    std::printf("[stepping]\n");
    GsSceneCamera scene;
    scene.present = true;
    GsViewNav nav;
    nav.Reset(scene);
    CHECK(nav.NextIndex() == -1 && nav.PrevIndex() == -1 && nav.HomeIndex() == -1);
    for (int i = 0; i < 3; i++) {
        GsSceneViewpoint v;
        v.id = "v" + std::to_string(i);
        v.name = "V" + std::to_string(i);
        v.isDefault = (i == 0);
        scene.views.push_back(v);
    }
    nav.Reset(scene);
    CHECK(nav.Count() == 3 && nav.Current() == 0);
    CHECK(nav.NextIndex() == 1);
    CHECK(nav.PrevIndex() == 2);  // wraps
    nav.SetCurrent(2);
    CHECK(nav.NextIndex() == 0);  // wraps
    CHECK(nav.HomeIndex() == 0);
    CHECK(nav.Detail() == "3 of 3");
}

}  // namespace

int main() {
    TestChoice();
    TestSameRigMove();
    TestTiming();
    TestComfort();
    TestBigMove();
    TestCrossRig();
    TestRetarget();
    TestFade();
    TestFadeInterrupted();
    TestHelpers();
    TestPlacement();
    TestNav();
    if (g_failures) {
        std::printf("gs_viewpoints_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gs_viewpoints_test: all passed\n");
    return 0;
}
