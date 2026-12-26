// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for stored viewpoints (gs_viewpoints.h): the move between
 *         two views about the focus (shared test vectors with the web viewer) (ends exact, spread eased down
 *         mid-flight, duration growing with the move, latest step wins with no
 *         jump, display <-> camera through the shared convert-then-lerp), the
 *         display-rig placement rule, stepping, and the clip / backdrop helpers.
 *         No GPU, no OpenXR. Exit code 0 = all passed.
 */

#include "gs_viewpoints.h"

#include <cmath>
#include <cstdio>
#include <cstring>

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


dxr_rig DisplayP(float yawDeg, float pitchDeg, float vH, float cx, float cy, float cz) {
    dxr_rig r = Display(yawDeg, vH);
    float q[4];
    GsQuatFromYawPitch(yawDeg * 0.017453293f, pitchDeg * 0.017453293f, q);
    r.u.display.pose.orientation = {q[0], q[1], q[2], q[3]};
    r.u.display.pose.position = {cx, cy, cz};
    return r;
}

dxr_rig CameraP(float yawDeg, float pitchDeg, float x, float y, float z, float invd, float htan, float ipd) {
    dxr_rig r = Camera(yawDeg, z, invd, htan, ipd);
    float q[4];
    GsQuatFromYawPitch(yawDeg * 0.017453293f, pitchDeg * 0.017453293f, q);
    r.u.camera.pose.orientation = {q[0], q[1], q[2], q[3]};
    r.u.camera.pose.position = {x, y, z};
    return r;
}

// A camera rig with a roll about its view axis (degrees), for the roll vector.
dxr_rig CameraRoll(float yawDeg, float pitchDeg, float rollDeg, float x, float y, float z, float invd) {
    dxr_rig r = CameraP(yawDeg, pitchDeg, x, y, z, invd, 0.3f, 1.0f);
    const dxr_quat& o = r.u.camera.pose.orientation;
    const float h = 0.5f * rollDeg * 0.017453293f;
    const float a[4] = {o.x, o.y, o.z, o.w}, b[4] = {0.0f, 0.0f, std::sin(h), std::cos(h)};
    r.u.camera.pose.orientation = {a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
                                   a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
                                   a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
                                   a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
    return r;
}

// Eye position, rotation, focus distance, fov term (display: vHeight; camera:
// half_tan_vfov) and ipd of a descriptor: what the vectors assert.
struct Probe {
    float eye[3], q[4], dist, fov, ipd;
};
Probe ProbeOf(const dxr_rig& r) {
    Probe p = {};
    float f[3];
    CHECK(GsRigFocusFrame(r, Info(), f, p.q, &p.dist));
    const float back[3] = {0.0f, 0.0f, p.dist};
    // eye = focus + rot * (0, 0, dist)
    const float* q = p.q;
    const float ux = q[1] * back[2] - q[2] * back[1], uy = q[2] * back[0] - q[0] * back[2],
                uz = q[0] * back[1] - q[1] * back[0];
    const float wx = back[0] + 2.0f * (q[3] * ux + q[1] * uz - q[2] * uy);
    const float wy = back[1] + 2.0f * (q[3] * uy + q[2] * ux - q[0] * uz);
    const float wz = back[2] + 2.0f * (q[3] * uz + q[0] * uy - q[1] * ux);
    p.eye[0] = f[0] + wx; p.eye[1] = f[1] + wy; p.eye[2] = f[2] + wz;
    if (q[3] < 0.0f) for (int k = 0; k < 4; k++) p.q[k] = -p.q[k];  // one sign for the vectors
    p.fov = r.type == DXR_RIG_DISPLAY ? r.u.display.virtual_display_height : r.u.camera.half_tan_vfov;
    p.ipd = IpdOf(r);
    return p;
}

void TestFocusPath() {
    std::printf("[the move swings about the focus]\n");
    const dxr_rig_display_info info = Info();
    // Display rig: the same centre, a half turn and a doubling of size. The
    // centre (the focus) never moves; the eye distance log-lerps.
    {
        const dxr_rig a = DisplayP(0.0f, -20.0f, 1.0f, 2.0f, 0.5f, -3.0f);
        const dxr_rig b = DisplayP(150.0f, -40.0f, 2.0f, 2.0f, 0.5f, -3.0f);
        for (int i = 1; i < 10; i++) {
            dxr_rig o;
            CHECK(GsViewRigPath(a, b, info, i / 10.0f, &o));
            CHECK(std::fabs(o.u.display.pose.position.x - 2.0f) < 1e-5f);
            CHECK(std::fabs(o.u.display.pose.position.z + 3.0f) < 1e-5f);
            float y = 0, p = 0;
            const float q[4] = {o.u.display.pose.orientation.x, o.u.display.pose.orientation.y,
                                o.u.display.pose.orientation.z, o.u.display.pose.orientation.w};
            GsYawPitchFromQuat(q, y, p);
            CHECK_NEAR(y * 57.29578f, 150.0 * i / 10.0, 0.05);   // yaw on its own
            CHECK_NEAR(p * 57.29578f, -20.0 - 20.0 * i / 10.0, 0.05);  // pitch on its own: upright
            CHECK_NEAR(o.u.display.virtual_display_height, std::pow(2.0, i / 10.0), 1e-4);
        }
    }
    // Camera rig: two eyes 90 degrees apart around one focus. Mid-flight the eye
    // stays at the focus distance (a straight line would cut to 0.71 of it).
    {
        const dxr_rig a = CameraP(0.0f, 0.0f, 0.0f, 0.0f, 4.0f, 0.25f, 0.3f, 1.0f);   // looks at (0,0,0)
        const dxr_rig b = CameraP(-90.0f, 0.0f, -4.0f, 0.0f, 0.0f, 0.25f, 0.3f, 1.0f); // ... from -x
        dxr_rig o;
        CHECK(GsViewRigPath(a, b, info, 0.5f, &o));
        const Probe p = ProbeOf(o);
        CHECK_NEAR(std::sqrt(p.eye[0] * p.eye[0] + p.eye[1] * p.eye[1] + p.eye[2] * p.eye[2]), 4.0, 1e-4);
        CHECK_NEAR(p.dist, 4.0, 1e-4);
        // ... and the shared straight lerp does cut through.
        dxr_rig s;
        dxr_rig_transition(&a, &b, &info, 0.5f, 0.0f, &s);
        const dxr_vec3& e = s.u.camera.pose.position;
        CHECK(std::sqrt(e.x * e.x + e.y * e.y + e.z * e.z) < 3.0f);
    }
    // The ends are the two descriptors.
    {
        const dxr_rig a = DisplayP(10.0f, -5.0f, 1.0f, 0.0f, 0.0f, 0.0f);
        const dxr_rig b = CameraP(60.0f, -10.0f, 1.0f, 2.0f, 3.0f, 0.4f, 0.3f, 2.0f);
        dxr_rig o;
        CHECK(GsViewRigPath(a, b, info, 1.0f, &o));
        CHECK(std::memcmp(&o, &b, sizeof(o)) == 0);
        CHECK(GsViewRigPath(a, b, info, 0.0f, &o));
        dxr_rig conv;
        dxr_rig_toggle(&a, &info, &conv);
        CHECK(PoseDiff(PoseOf(o), PoseOf(conv)) < 1e-6f);
    }
}

// The shared vectors (the web viewer asserts the same numbers): t is the path
// parameter AFTER easing. Generated by this code; see the PR's path definition.
struct Vec {
    const char* name;
    dxr_rig from, to;
    float t;
    float eye[3], q[4], dist, fov, ipd;
};

void TestPathVectors() {
    std::printf("[shared path vectors]\n");
    const Vec vecs[] = {
        {"V1 display swing", DisplayP(0, -20, 1.0f, 0, 0, 0), DisplayP(90, -35, 2.0f, 1, 0.5f, -2), 0.5f,
         {2.717527f, 1.882528f, 1.217527f}, {-0.219593f, 0.371717f, 0.090958f, 0.897403f}, 3.535534f, 1.414214f, 1.0f},
        {"V2 display->camera", DisplayP(0, -10, 1.0f, 0, 0, 0), CameraP(60, -25, 3, -1, 2, 0.4f, 0.3f, 2.0f), 0.5f,
         {1.711039f, -0.276508f, 2.498415f}, {-0.146940f, 0.255807f, 0.039372f, 0.954684f}, 2.5f, 0.249413f, 3.5f},
        {"V3 near 180 (179)", DisplayP(0, -15, 1.0f, 0, 0, 0), DisplayP(179, -15, 1.0f, 0, 0, 0), 0.5f,
         {2.414723f, 0.647048f, 0.021073f}, {-0.092698f, 0.697992f, 0.091892f, 0.704110f}, 2.5f, 1.0f, 1.0f},
        {"V4 near 180 (181)", DisplayP(0, -15, 1.0f, 0, 0, 0), DisplayP(181, -15, 1.0f, 0, 0, 0), 0.5f,
         {-2.414723f, 0.647048f, 0.021073f}, {-0.092698f, -0.697992f, -0.091892f, 0.704110f}, 2.5f, 1.0f, 1.0f},
        {"V6 across 180", DisplayP(170, -10, 1.0f, 0, 0, 0), DisplayP(-170, -10, 1.0f, 0, 0, 0), 0.5f,
         {0.0f, 0.434120f, -2.462020f}, {0.0f, -0.996195f, -0.087156f, 0.0f}, 2.5f, 1.0f, 1.0f},
        {"V8 across 180 back", DisplayP(-170, -10, 1.0f, 0, 0, 0), DisplayP(170, -10, 1.0f, 0, 0, 0), 0.25f,
         {-0.214579f, 0.434120f, -2.452651f}, {-0.003802f, -0.995247f, -0.087073f, 0.043453f}, 2.5f, 1.0f, 1.0f},
        {"V9 same focus, opposite sides (display)", DisplayP(0, -20, 1.0f, 0, 0, 0), DisplayP(180, -20, 1.0f, 0, 0, 0), 0.5f,
         {2.349232f, 0.855051f, 0.0f}, {-0.122788f, 0.696364f, 0.122788f, 0.696364f}, 2.5f, 1.0f, 1.0f},
        {"V10 same focus, opposite sides (camera)", CameraP(0, 0, 0, 0, 4, 0.25f, 0.3f, 1.0f), CameraP(180, 0, 0, 0, -6, 1.0f / 6.0f, 0.3f, 1.0f), 0.5f,
         {4.898980f, 0.0f, 0.0f}, {0.0f, 0.707107f, 0.0f, 0.707107f}, 4.898980f, 0.3f, 1.0f},
        {"V7 roll", CameraRoll(0, -10, 0, 0, 1, 4, 0.25f), CameraRoll(40, -10, 30, 2, 1, 3, 0.25f), 0.5f,
         {1.081252f, 1.0f, 3.723238f}, {-0.063727f, 0.182292f, 0.136623f, 0.971618f}, 4.0f, 0.3f, 1.0f},
        {"V5 straight down", CameraP(30, -89.9f, 0, 5, 0, 0.2f, 0.3f, 1.0f), CameraP(-60, -30, 4, 2, 4, 0.25f, 0.4f, 1.0f), 0.25f,
         {1.907240f, 4.566064f, 1.780347f}, {-0.606965f, 0.051926f, 0.039796f, 0.792031f}, 4.728708f, 0.324433f, 1.0f},
    };
    for (const Vec& v : vecs) {
        dxr_rig o;
        CHECK(GsViewRigPath(v.from, v.to, Info(), v.t, &o));
        const Probe p = ProbeOf(o);
        std::printf("  %s: eye (%.6f, %.6f, %.6f) q (%.6f, %.6f, %.6f, %.6f) dist %.6f fov %.6f ipd %.6f\n",
                    v.name, p.eye[0], p.eye[1], p.eye[2], p.q[0], p.q[1], p.q[2], p.q[3], p.dist, p.fov, p.ipd);
        for (int k = 0; k < 3; k++) CHECK_NEAR(p.eye[k], v.eye[k], 1e-4);
        // Orientations compare up to sign (q and -q are one rotation).
        const double dq = p.q[0] * v.q[0] + p.q[1] * v.q[1] + p.q[2] * v.q[2] + p.q[3] * v.q[3];
        CHECK_NEAR(std::fabs(dq), 1.0, 2e-6);
        CHECK_NEAR(p.dist, v.dist, 1e-4);
        CHECK_NEAR(p.fov, v.fov, 1e-5);
        CHECK_NEAR(p.ipd, v.ipd, 1e-5);
    }
}

void TestDegenerate() {
    std::printf("[a rig that cannot be interpolated is placed at once]\n");
    const dxr_rig a = Display(0.0f, 1.0f);
    dxr_rig bad = Camera(20.0f, 3.0f, 0.0f, 0.3f, 1.0f);  // convergence at infinity: no focus
    dxr_rig o;
    CHECK(!GsViewRigPath(a, bad, Info(), 0.5f, &o));
    dxr_rig nan = a;
    nan.u.display.pose.position.x = std::nanf("");
    CHECK(!GsViewRigPath(nan, a, Info(), 0.5f, &o));
    GsViewpoints vp;
    vp.Filter(a, &o);
    vp.trans.StartMove(vp.lastRig, Info(), 1);
    vp.Filter(bad, &o);
    CHECK(!vp.trans.Moving());  // the move ended at once
    CHECK(std::memcmp(&o, &bad, sizeof(o)) == 0);
}

void TestHelpers() {
    std::printf("[clip + backdrop in flight]\n");
    GsViewpoints vp;
    CHECK(vp.BackdropWeight(true) == 1.0f);
    CHECK(vp.BackdropWeight(false) == 0.0f);
    {   // A place (an authored opening view) never has the wall; the next scene does again.
        GsViewpoints site;
        GsSceneCamera c;
        c.present = c.authored = true;
        site.OnLoad(c, GsRigFlags{}, GsPhotoLiftSignature{}, false, GsCameraRig{}, 1.0f, 0.2f, 0.5f, GsRigResolveInput{});
        CHECK(site.BackdropWeight(true) == 0.0f);
        c.authored = false;
        site.OnLoad(c, GsRigFlags{}, GsPhotoLiftSignature{}, false, GsCameraRig{}, 1.0f, 0.2f, 0.5f, GsRigResolveInput{});
        CHECK(site.BackdropWeight(true) == 1.0f);
    }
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
    // An authored opening view with a lens is as tall as the lens sees at the focus, on
    // any panel; a capture, or a viewpoint entry, keeps the rest-point size.
    GsSceneCamera lens = Block(0, 0, -2, true, 2.0f);
    lens.fx = lens.fy = 1800.0f;
    lens.width = 1920;
    lens.height = 1080;
    CHECK(GsDisplayRigPlacement(lens, true, H, N, dv));
    CHECK_NEAR(dv.vHeight, 2.0 * H / N, 1e-5);
    lens.authored = true;
    CHECK(GsDisplayRigPlacement(lens, false, H, N, dv));
    CHECK_NEAR(dv.vHeight, 2.0 * H / N, 1e-5);
    CHECK(GsDisplayRigPlacement(lens, true, H, N, dv));
    CHECK_NEAR(dv.vHeight, 2.0 * 1080.0 / 1800.0, 1e-5);
    CHECK_NEAR(dv.center[2], 0.0, 1e-5);
    lens.baselineM = 0.5f;  // the rest pose is the left camera: centred between the two
    CHECK(GsDisplayRigPlacement(lens, true, H, N, dv));
    CHECK_NEAR(dv.center[0], 0.25, 1e-5);
    CHECK_NEAR(dv.perspective * GsDisplayEyeDistance(dv.vHeight, H, N), 2.0, 1e-5);  // the eye is the camera
    CHECK(GsDisplayRigPlacement(lens, false, H, N, dv));
    CHECK(dv.perspective == 1.0f);
    CHECK(GsDisplayRigPlacement(lens, true, 2.0f * H, N, dv));
    CHECK_NEAR(dv.vHeight, 2.0 * 1080.0 / 1800.0, 1e-5);
    // The file's depth and head-movement factors: separate, and they only calm.
    CHECK(GsDisplayRigFileParallax(lens) == 1.0f);
    lens.hasDxrIpd = true;
    lens.dxrIpdFactor = 0.3f;
    CHECK(GsDisplayRigFileIpd(lens) == 0.3f);
    CHECK(GsDisplayRigFileParallax(lens) == 1.0f);
    lens.hasDxrParallax = true;
    lens.dxrParallaxFactor = 0.3f;
    CHECK(GsDisplayRigFileParallax(lens) == 0.3f);
    lens.dxrParallaxFactor = 3.0f;
    CHECK(GsDisplayRigFileParallax(lens) == 1.0f);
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
    TestSameRigMove();
    TestTiming();
    TestComfort();
    TestBigMove();
    TestCrossRig();
    TestRetarget();
    TestFocusPath();
    TestPathVectors();
    TestDegenerate();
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
