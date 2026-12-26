// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Stored viewpoints: see gs_viewpoints.h.
 */

#include "gs_viewpoints.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
//! a * b, xyzw.
void QuatMul(const float a[4], const float b[4], float o[4]) {
    o[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}

void QuatRotate(const float q[4], const float v[3], float out[3]) {
    // v' = v + 2w(q x v) + 2 q x (q x v), q = (x, y, z, w)
    const float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
    const float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
    const float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
    out[0] = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
    out[1] = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
    out[2] = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

float SmoothStep(float u) {
    if (u <= 0.0f) return 0.0f;
    if (u >= 1.0f) return 1.0f;
    return u * u * (3.0f - 2.0f * u);
}

float Lerp(float a, float b, float t) { return a + (b - a) * t; }

}  // namespace

GsViewDefaults GsViewDefaultsFromCameraRig(const GsCameraRig& rig) {
    GsViewDefaults d;
    if (rig.valid && rig.fx > 0.0f && rig.fy > 0.0f && rig.width > 0 && rig.height > 0) {
        d.lens.valid = true;
        d.lens.fx = rig.fx; d.lens.fy = rig.fy; d.lens.cx = rig.cx; d.lens.cy = rig.cy;
        d.lens.width = rig.width; d.lens.height = rig.height;
        d.lens.baselineM = rig.baselineM;
    }
    d.convergenceM = rig.valid ? rig.pivotM : 0.0f;
    return d;
}

bool GsResolveViewLens(const GsSceneCamera& scene, const GsRigFlags& cliFlags,
                       const GsRigResolveInput& in, GsViewLens& out) {
    GsRigFlags f = cliFlags;
    f.hasRig = true;
    f.rig = GsRigKind::Camera;
    GsCameraRig tmp;
    if (!GsResolveCameraRig(scene, f, in, tmp, nullptr)) return false;
    const GsViewDefaults d = GsViewDefaultsFromCameraRig(tmp);
    out = d.lens;
    return out.valid;
}

float GsDisplayEyeDistance(float vHeight, float displayHeightM, float nominalDistanceM) {
    if (!(displayHeightM > 0.0f) || !(nominalDistanceM > 0.0f) || !(vHeight > 0.0f)) return 0.0f;
    return vHeight * nominalDistanceM / displayHeightM;
}

GsSceneCamera GsViewCamera(const GsSceneCamera& scene, int i, const GsViewDefaults& d) {
    if (i < 0 || i >= (int)scene.views.size() || scene.views[(size_t)i].isDefault) {
        GsSceneCamera c = scene;
        c.views.clear();
        return c;
    }
    GsSceneCamera c = scene.views[(size_t)i].block;
    c.views.clear();
    if (!(c.fx > 0.0f) && d.lens.valid) {
        c.fx = d.lens.fx; c.fy = d.lens.fy; c.cx = d.lens.cx; c.cy = d.lens.cy;
        c.width = d.lens.width; c.height = d.lens.height;
    }
    if (!c.hasStereo && d.lens.baselineM > 0.0f) {
        c.hasStereo = true;
        c.baselineM = d.lens.baselineM;
    }
    if (!c.hasFocus && d.convergenceM > 0.0f) {
        // Straight ahead of the entry's rest (OpenCV +z) at the default distance.
        c.hasFocus = true;
        c.focusPoint[0] = 0.0f;
        c.focusPoint[1] = 0.0f;
        c.focusPoint[2] = d.convergenceM;
        c.focusSourceLabel = kGsInheritedFocusLabel;
    }
    return c;
}

GsRigFlags GsViewFlags(const GsSceneCamera& scene, int i, const GsRigFlags& cliFlags) {
    if (i < 0 || i >= (int)scene.views.size() || scene.views[(size_t)i].isDefault) return cliFlags;
    GsRigFlags f = cliFlags;
    f.hasRig = false;
    f.hasPivot = false;
    f.hasFx = f.hasFy = f.hasCx = f.hasCy = false;
    f.hasSize = false;
    f.hasBaseline = false;
    return f;
}

GsRigKind GsViewRigKind(const GsSceneCamera& scene, int i, const GsRigFlags& cliFlags,
                        const GsPhotoLiftSignature* sig) {
    const bool isDefault =
        i < 0 || i >= (int)scene.views.size() || scene.views[(size_t)i].isDefault;
    if (isDefault) return GsSelectRigKind(scene, cliFlags, nullptr, sig);
    return GsSelectRigKind(scene.views[(size_t)i].block, GsViewFlags(scene, i, cliFlags), nullptr,
                           nullptr);
}

const char* GsRigLabel(GsRigKind k) {
    return k == GsRigKind::Camera ? "Camera rig" : "Display rig";
}

void GsYawPitchFromQuat(const float q[4], float& yaw, float& pitch) {
    const float fwdIn[3] = {0.0f, 0.0f, -1.0f};
    float f[3];
    QuatRotate(q, fwdIn, f);
    // quat_from_yaw_pitch(y, p) turns (0,0,-1) into (-cos p sin y, sin p, -cos p cos y).
    yaw = std::atan2(-f[0], -f[2]);
    pitch = std::asin(std::max(-1.0f, std::min(1.0f, f[1])));
}

void GsQuatFromYawPitch(float yaw, float pitch, float out[4]) {
    const float cy = std::cos(yaw * 0.5f), sy = std::sin(yaw * 0.5f);
    const float cp = std::cos(pitch * 0.5f), sp = std::sin(pitch * 0.5f);
    out[0] = cy * sp;
    out[1] = sy * cp;
    out[2] = -sy * sp;
    out[3] = cy * cp;
}

bool GsDisplayViewPlacement(const GsSceneCamera& eff, float displayHeightM, float nominalDistanceM,
                            GsDisplayViewPose& out, const float* sceneCenter) {
    float rp[3], rq[4];
    GsCameraRestPoseRub(eff, rp, rq);
    // No focus of its own (an entry's focus inherited from the opening view's
    // distance does not count): the view turns about the scene's fit centre at
    // the fit size, with the stored heading. That is today's framing, turned;
    // it never zooms on a guessed distance.
    const bool ownFocus = eff.hasFocus && eff.focusSourceLabel != kGsInheritedFocusLabel;
    if (!ownFocus && sceneCenter) {
        for (int k = 0; k < 3; k++) out.center[k] = sceneCenter[k];
        out.vHeight = 0.0f;  // the leg keeps its fit size
        GsYawPitchFromQuat(rq, out.yaw, out.pitch);
        return true;
    }
    const float f = eff.hasFocus ? eff.focusPoint[2] : kGsFallbackPivotM;
    // OpenCV -> app: the same half-turn about x the cloud took.
    const float local[3] = {eff.hasFocus ? eff.focusPoint[0] : 0.0f,
                            eff.hasFocus ? -eff.focusPoint[1] : 0.0f, -f};
    float w[3];
    QuatRotate(rq, local, w);
    for (int k = 0; k < 3; k++) out.center[k] = rp[k] + w[k];
    const float dist = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    if (!(dist > 1.0e-4f)) return false;
    out.vHeight = (displayHeightM > 0.0f && nominalDistanceM > 0.0f)
                      ? dist * displayHeightM / nominalDistanceM : 0.0f;
    GsYawPitchFromQuat(rq, out.yaw, out.pitch);
    return true;
}

bool GsDisplayRigPlacement(const GsSceneCamera& cam, bool isDefaultView, float displayHeightM,
                           float nominalDistanceM, GsDisplayViewPose& out, const float* sceneCenter) {
    if (!cam.present) return false;
    if (isDefaultView && !(cam.hasRigHint && cam.rigHint == GsRigKind::Display && cam.hasRest))
        return false;
    if (!GsDisplayViewPlacement(cam, displayHeightM, nominalDistanceM, out, sceneCenter)) return false;
    // An authored opening view that carries a lens was framed through it: the display
    // is as tall as that lens sees at the focus, whatever panel the file opens on, and
    // the eye of a viewer at the nominal distance of a full-screen window is the camera.
    out.perspective = 1.0f;
    if (isDefaultView && cam.authored && cam.hasFocus && cam.fy > 0.0f && cam.height > 0) {
        const float* p = cam.focusPoint;
        const float dist = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        out.vHeight = dist * (float)cam.height / cam.fy;
        const float eye = GsDisplayEyeDistance(out.vHeight, displayHeightM, nominalDistanceM);
        if (eye > 0.0f) out.perspective = std::fmin(10.0f, std::fmax(0.1f, dist / eye));
        // The rest pose is the LEFT camera; the view is centred between the two, as on
        // the camera rig.
        float rp[3], rq[4], w[3];
        GsCameraRestPoseRub(cam, rp, rq);
        const float half[3] = {0.5f * cam.baselineM, 0.0f, 0.0f};
        QuatRotate(rq, half, w);
        for (int k = 0; k < 3; k++) out.center[k] += w[k];
    }
    return true;
}

void GsBlockFocusWorldRub(const GsSceneCamera& cam, float out[3]) {
    float rp[3], rq[4];
    GsCameraRestPoseRub(cam, rp, rq);
    const float local[3] = {cam.focusPoint[0], -cam.focusPoint[1], -cam.focusPoint[2]};
    float w[3];
    QuatRotate(rq, local, w);
    for (int k = 0; k < 3; k++) out[k] = rp[k] + w[k];
}

void GsViewRestRotationRub(const GsSceneCamera& scene, int i, float out[4]) {
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    const GsSceneCamera* c = nullptr;
    if (i >= 0 && i < (int)scene.views.size() && !scene.views[(size_t)i].isDefault)
        c = &scene.views[(size_t)i].block;
    else if (scene.present)
        c = &scene;
    if (!c) return;
    float rp[3];
    GsCameraRestPoseRub(*c, rp, out);
}

float GsQuatAngleDeg(const float a[4], const float b[4]) {
    double d = 0.0;
    for (int k = 0; k < 4; k++) d += (double)a[k] * (double)b[k];
    d = std::min(1.0, std::fabs(d));
    return (float)(2.0 * std::acos(d) * 57.29577951308232);
}

void GsDisplayViewEntryPose(const float center[3], float yaw, float pitch, float vHeight,
                            float displayHeightM, float nominalDistanceM, float outRestPos[3],
                            float outRestRot[4]) {
    GsQuatFromYawPitch(yaw, pitch, outRestRot);
    const float fwdIn[3] = {0.0f, 0.0f, -1.0f};
    float fwd[3];
    QuatRotate(outRestRot, fwdIn, fwd);
    float d = GsDisplayEyeDistance(vHeight, displayHeightM, nominalDistanceM);
    if (!(d > 0.0f)) d = kGsFallbackPivotM;
    for (int k = 0; k < 3; k++) outRestPos[k] = center[k] - fwd[k] * d;
}

std::string GsViewEntryJson(const std::string& id, GsRigKind rig, const float restPosRub[3],
                            const float restRotRub[4], const float focusRub[3]) {
    // The focus in the rest camera's frame: rest^-1 * (focus - rest).
    const float inv[4] = {-restRotRub[0], -restRotRub[1], -restRotRub[2], restRotRub[3]};
    const float rel[3] = {focusRub[0] - restPosRub[0], focusRub[1] - restPosRub[1],
                          focusRub[2] - restPosRub[2]};
    float loc[3];
    QuatRotate(inv, rel, loc);
    // App (RUB) -> the block's OpenCV: the half-turn about x, both ways.
    char buf[640];
    std::snprintf(buf, sizeof(buf),
                  "{ \"id\": \"%s\", \"name\": \"%s\", \"convention\": \"opencv\", \"rig\": \"%s\",\n"
                  "  \"rest\": { \"position\": [%.4f, %.4f, %.4f], \"rotation\": [%.6f, %.6f, %.6f, %.6f] },\n"
                  "  \"focus\": { \"point\": [%.4f, %.4f, %.4f] } }",
                  id.c_str(), id.c_str(), rig == GsRigKind::Camera ? "camera" : "display",
                  restPosRub[0], -restPosRub[1], -restPosRub[2],
                  restRotRub[0], -restRotRub[1], -restRotRub[2], restRotRub[3],
                  loc[0], -loc[1], -loc[2]);
    return buf;
}

// ── GsViewNav ────────────────────────────────────────────────────────────────

void GsViewNav::Reset(const GsSceneCamera& scene) {
    names_.clear();
    current_ = -1;
    default_ = -1;
    for (size_t i = 0; i < scene.views.size(); i++) {
        names_.push_back(scene.views[i].name);
        if (scene.views[i].isDefault && default_ < 0) default_ = (int)i;
    }
    if (names_.empty()) return;
    if (default_ < 0) default_ = 0;
    current_ = default_;
}

int GsViewNav::NextIndex() const {
    if (Count() < 2) return -1;
    return (current_ + 1) % Count();
}

int GsViewNav::PrevIndex() const {
    if (Count() < 2) return -1;
    return (current_ + Count() - 1) % Count();
}

int GsViewNav::HomeIndex() const {
    if (Count() < 2) return -1;
    return default_;
}

std::string GsViewNav::Detail() const {
    if (current_ < 0) return std::string();
    return std::to_string(current_ + 1) + " of " + std::to_string(Count());
}

// ── The move ─────────────────────────────────────────────────────────────────

namespace {

bool Finite3(const dxr_vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

bool RigFinite(const dxr_rig& r) {
    const dxr_pose& p = r.type == DXR_RIG_DISPLAY ? r.u.display.pose : r.u.camera.pose;
    if (!Finite3(p.position)) return false;
    if (!(std::isfinite(p.orientation.x) && std::isfinite(p.orientation.y) && std::isfinite(p.orientation.z) &&
          std::isfinite(p.orientation.w)))
        return false;
    if (r.type == DXR_RIG_DISPLAY)
        return std::isfinite(r.u.display.virtual_display_height) && std::isfinite(r.u.display.ipd_factor) &&
               std::isfinite(r.u.display.parallax_factor) && std::isfinite(r.u.display.perspective_factor);
    return std::isfinite(r.u.camera.inv_convergence_distance) && std::isfinite(r.u.camera.half_tan_vfov) &&
           std::isfinite(r.u.camera.m2v) && std::isfinite(r.u.camera.ipd_factor) &&
           std::isfinite(r.u.camera.parallax_factor);
}

constexpr float kPi = 3.14159265358979f;

// The angle b - a wrapped to (-pi, pi]: the short way. Opposite (within 1e-3 rad,
// so float noise in reading the two angles cannot pick the side) goes the
// POSITIVE way: +yaw, counter-clockwise seen from above (RUB, +y up).
constexpr float kOppositeTieRad = 1.0e-3f;
float ShortArc(float a, float b) {
    float d = std::fmod(b - a, 2.0f * kPi);
    if (d > kPi) d -= 2.0f * kPi;
    if (d <= -kPi) d += 2.0f * kPi;
    if (d < -kPi + kOppositeTieRad) d += 2.0f * kPi;
    return d;
}

// q (xyzw, RUB, looking down -z) = Ry(yaw) * Rx(pitch) * Rz(roll). Looking
// straight up or down, the yaw is read from the right vector and the roll is 0.
void YawPitchRoll(const float qin[4], float& yaw, float& pitch, float& roll) {
    float n = std::sqrt(qin[0] * qin[0] + qin[1] * qin[1] + qin[2] * qin[2] + qin[3] * qin[3]);
    if (!(n > 0.0f)) n = 1.0f;
    const float q[4] = {qin[0] / n, qin[1] / n, qin[2] / n, qin[3] / n};
    const float fz[3] = {0.0f, 0.0f, -1.0f}, rx[3] = {1.0f, 0.0f, 0.0f};
    float f[3], r[3];
    QuatRotate(q, fz, f);
    QuatRotate(q, rx, r);
    pitch = std::asin(std::fmax(-1.0f, std::fmin(1.0f, f[1])));
    const float c = std::sqrt(f[0] * f[0] + f[2] * f[2]);
    if (c < 1.0e-4f) {
        yaw = std::atan2(-r[2], r[0]);
        roll = 0.0f;
        return;
    }
    yaw = std::atan2(-f[0], -f[2]);
    // The right vector in the yaw*pitch frame is (cos roll, sin roll, 0).
    const float sy = std::sin(yaw), cy = std::cos(yaw), sp = std::sin(pitch), cp = std::cos(pitch);
    // R0^T * r with R0 = Ry(yaw) Rx(pitch).
    const float x1 = cy * r[0] - sy * r[2];               // Ry^T
    const float z1 = sy * r[0] + cy * r[2];
    const float y2 = cp * r[1] - sp * z1;                 // Rx^T (y component)
    roll = std::atan2(y2, x1);
}

void QuatFromYawPitchRoll(float yaw, float pitch, float roll, float out[4]) {
    const float qy[4] = {0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw)};
    const float qx[4] = {std::sin(0.5f * pitch), 0.0f, 0.0f, std::cos(0.5f * pitch)};
    const float qz[4] = {0.0f, 0.0f, std::sin(0.5f * roll), std::cos(0.5f * roll)};
    float t[4];
    QuatMul(qy, qx, t);
    QuatMul(t, qz, out);
}

}  // namespace

bool GsRigFocusFrame(const dxr_rig& r, const dxr_rig_display_info& info, float focus[3], float rot[4],
                     float* dist) {
    const dxr_pose& p = r.type == DXR_RIG_DISPLAY ? r.u.display.pose : r.u.camera.pose;
    rot[0] = p.orientation.x; rot[1] = p.orientation.y; rot[2] = p.orientation.z; rot[3] = p.orientation.w;
    const float pos[3] = {p.position.x, p.position.y, p.position.z};
    float d = 0.0f;
    if (r.type == DXR_RIG_DISPLAY) {
        const float H = info.physical_height_m, N = info.nominal_distance_m;
        if (!(H > 0.0f) || !(N > 0.0f)) return false;
        d = r.u.display.perspective_factor * r.u.display.virtual_display_height * N / H;
        if (!(d > 0.0f) || !std::isfinite(d)) return false;
        for (int k = 0; k < 3; k++) focus[k] = pos[k];
    } else {
        const float inv = r.u.camera.inv_convergence_distance;
        if (!(inv > 0.0f) || !std::isfinite(inv)) return false;
        d = 1.0f / inv;
        if (!std::isfinite(d)) return false;
        const float ahead[3] = {0.0f, 0.0f, -d};
        float w[3];
        QuatRotate(rot, ahead, w);
        for (int k = 0; k < 3; k++) focus[k] = pos[k] + w[k];
    }
    *dist = d;
    return true;
}

bool GsViewRigPath(const dxr_rig& from, const dxr_rig& to, const dxr_rig_display_info& info, float t,
                   dxr_rig* out) {
    *out = to;
    if (!RigFinite(from) || !RigFinite(to)) return false;
    // `from` in to's type (the exact conversion, no comfort clamp), and every
    // non-pose parameter on the shared lerp.
    dxr_rig a = from, base;
    if (from.type != to.type) dxr_rig_toggle(&from, &info, &a);
    float fa[3], qa[4], da = 0.0f, fb[3], qb[4], db = 0.0f;
    if (!RigFinite(a) || !GsRigFocusFrame(a, info, fa, qa, &da) || !GsRigFocusFrame(to, info, fb, qb, &db))
        return false;
    if (t >= 1.0f) return true;
    if (t <= 0.0f) { *out = a; return true; }
    dxr_rig_transition(&from, &to, &info, t, 0.0f, &base);
    *out = base;

    float ya, pa, ra, yb, pb, rb;
    YawPitchRoll(qa, ya, pa, ra);
    YawPitchRoll(qb, yb, pb, rb);
    float q[4];
    QuatFromYawPitchRoll(ya + ShortArc(ya, yb) * t, Lerp(pa, pb, t), ra + ShortArc(ra, rb) * t, q);
    const float d = std::exp(Lerp(std::log(da), std::log(db), t));
    float f[3];
    for (int k = 0; k < 3; k++) f[k] = Lerp(fa[k], fb[k], t);

    dxr_pose& p = out->type == DXR_RIG_DISPLAY ? out->u.display.pose : out->u.camera.pose;
    p.orientation = {q[0], q[1], q[2], q[3]};
    if (out->type == DXR_RIG_DISPLAY) {
        p.position = {f[0], f[1], f[2]};
        const float persp = out->u.display.perspective_factor > 0.0f ? out->u.display.perspective_factor : 1.0f;
        out->u.display.virtual_display_height = d * info.physical_height_m / (persp * info.nominal_distance_m);
    } else {
        const float back[3] = {0.0f, 0.0f, d};
        float w[3];
        QuatRotate(q, back, w);
        p.position = {f[0] + w[0], f[1] + w[1], f[2] + w[2]};
        out->u.camera.inv_convergence_distance = 1.0f / d;
    }
    return RigFinite(*out);
}

void GsViewTransition::StartMove(const dxr_rig& from, const dxr_rig_display_info& info, int target) {
    ipdStart_ = IpdScale();
    moving_ = true;
    t_ = 0.0f;
    dur_ = kGsViewHopSeconds;
    dip_ = kGsViewHopIpdDip;
    primed_ = false;
    from_ = from;
    info_ = info;
    target_ = target;
}

void GsViewTransition::Prime(const dxr_rig& live) {
    if (!moving_ || primed_) return;
    primed_ = true;
    dxr_rig probe;
    if (!GsViewRigPath(from_, live, info_, 0.5f, &probe)) {
        // Nothing to interpolate: land at once. Said once a session.
        static bool s_said = false;
        if (!s_said) {
            s_said = true;
            std::printf("[WARN]  Viewpoint move: the rig cannot be interpolated (non-finite or no "
                        "distance to the focus); placing the view at once\n");
        }
        Cancel();
        return;
    }
    const float m = GsViewMoveSize(from_, live, info_);
    const float extra = std::max(0.0f, m - 1.0f);
    dur_ = std::min(kGsViewMoveMaxSeconds, kGsViewHopSeconds + kGsViewMoveSecondsPerUnit * extra);
    const float k = std::min(1.0f, extra / std::max(1e-3f, kGsViewBigMoveSize - 1.0f));
    dip_ = Lerp(kGsViewHopIpdDip, kGsViewBigMoveIpdDip, k);
    // Below a short hop the dip shrinks with the move: a step to an identical
    // view does not flatten the scene for nothing.
    if (m < 1.0f) dip_ = Lerp(1.0f, kGsViewHopIpdDip, std::max(0.0f, m));
    std::printf("[INFO]  Viewpoint move: size %.2f hop units -> %.2f s, depth dips to %.0f%%\n",
                m, dur_, dip_ * 100.0f);
}

void GsViewTransition::Cancel() {
    moving_ = false;
    t_ = 0.0f;
    target_ = -1;
}

void GsViewTransition::Update(float dt) {
    if (!moving_) return;
    t_ += std::max(0.0f, dt);
    if (t_ >= dur_) moving_ = false;
}

float GsViewTransition::MoveProgress() const {
    return moving_ ? SmoothStep(t_ / dur_) : 1.0f;
}

float GsViewTransition::IpdScale() const {
    if (!moving_) return 1.0f;
    const float u = t_ / dur_;
    if (u < 0.5f) return Lerp(ipdStart_, dip_, SmoothStep(2.0f * u));
    return Lerp(dip_, 1.0f, SmoothStep(2.0f * u - 1.0f));
}

bool GsViewTransition::Apply(const dxr_rig& live, dxr_rig* out, dxr_rig* pre) const {
    *out = live;
    if (pre) *pre = live;
    if (!moving_) return false;
    const float e = SmoothStep(t_ / dur_);
    if (!GsViewRigPath(from_, live, info_, e, out)) *out = live;
    else if (out->type == DXR_RIG_CAMERA) {
        // Comfort inside the move: the path's convergence (1 / the interpolated
        // distance) is held under the shared comfort ceiling, the clamp faded in
        // and out (full mid-flight, none at either end) because the leg's own
        // descriptor at either end is not clamped: no pop at the ends.
        const float w = std::sin(3.14159265f * std::min(1.0f, std::max(0.0f, t_ / dur_)));
        const float raw = out->u.camera.inv_convergence_distance;
        const float lim = dxr_rig_max_convergence(&out->u.camera, &info_, 0.0f);
        const float held = (lim > 0.0f && std::isfinite(lim)) ? std::min(raw, lim) : raw;
        out->u.camera.inv_convergence_distance = Lerp(raw, held, w);
    }
    if (pre) *pre = *out;
    const float s = IpdScale();
    if (out->type == DXR_RIG_DISPLAY) out->u.display.ipd_factor *= s;
    else out->u.camera.ipd_factor *= s;
    return true;
}

float GsViewMoveSize(const dxr_rig& from, const dxr_rig& to, const dxr_rig_display_info& info) {
    dxr_rig a;
    dxr_rig_transition(&from, &to, &info, 0.0f, 0.0f, &a);  // `from` in `to`'s rig
    const dxr_pose& pa = to.type == DXR_RIG_DISPLAY ? a.u.display.pose : a.u.camera.pose;
    const dxr_pose& pb = to.type == DXR_RIG_DISPLAY ? to.u.display.pose : to.u.camera.pose;
    const float qa[4] = {pa.orientation.x, pa.orientation.y, pa.orientation.z, pa.orientation.w};
    const float qb[4] = {pb.orientation.x, pb.orientation.y, pb.orientation.z, pb.orientation.w};
    const float turn = GsQuatAngleDeg(qa, qb) / kGsViewHopMaxAngleDeg;
    float scale = 1.0f, sizeLog2 = 0.0f;
    if (to.type == DXR_RIG_DISPLAY) {
        const float va = std::max(1e-6f, a.u.display.virtual_display_height);
        const float vb = std::max(1e-6f, to.u.display.virtual_display_height);
        scale = std::sqrt(va * vb);
        sizeLog2 = std::fabs(std::log2(vb / va));
    } else {
        const float ia = a.u.camera.inv_convergence_distance, ib = to.u.camera.inv_convergence_distance;
        const float da = ia > 1e-6f ? 1.0f / ia : 1e6f, db = ib > 1e-6f ? 1.0f / ib : 1e6f;
        scale = std::min(1e5f, std::sqrt(da * db));
        const float ha = std::max(1e-6f, a.u.camera.half_tan_vfov);
        const float hb = std::max(1e-6f, to.u.camera.half_tan_vfov);
        sizeLog2 = std::max(std::fabs(std::log2(hb / ha)), std::fabs(std::log2(db / da)));
    }
    const float dx = pb.position.x - pa.position.x, dy = pb.position.y - pa.position.y,
                dz = pb.position.z - pa.position.z;
    const float travel = std::sqrt(dx * dx + dy * dy + dz * dz) / std::max(1e-6f, scale) / kGsViewHopTravel;
    return std::max(turn, std::max(travel, sizeLog2 / kGsViewHopSizeLog2));
}
// ── GsViewpoints ─────────────────────────────────────────────────────────────

std::string GsCameraRigViewEntry(const GsCameraRig& rig, float orbitYaw, float orbitPitch,
                                 const std::string& id) {
    float pos[3], rot[4], focus[3];
    for (int k = 0; k < 3; k++) pos[k] = rig.restPosition[k];
    for (int k = 0; k < 4; k++) rot[k] = rig.restRotation[k];
    float fl[3];
    QuatRotate(rot, rig.focusLocal, fl);
    for (int k = 0; k < 3; k++) focus[k] = pos[k] + fl[k];
    if (orbitYaw != 0.0f || orbitPitch != 0.0f) {
        // The scene turns about the focus (M, column-major, scene -> world); the
        // camera relative to the scene is M^-1 * camera. The focus is the pivot.
        float m[16];
        rig.SceneOrbitMatrix(orbitYaw, orbitPitch, m);
        const float d[3] = {pos[0] - m[12], pos[1] - m[13], pos[2] - m[14]};
        for (int r = 0; r < 3; r++) pos[r] = m[r * 4 + 0] * d[0] + m[r * 4 + 1] * d[1] + m[r * 4 + 2] * d[2];
        // R as a quaternion (the orbit is a pure rotation, trace > -1).
        const float qw = std::sqrt(std::max(1.0e-8f, 1.0f + m[0] + m[5] + m[10])) * 0.5f;
        const float R[4] = {(m[6] - m[9]) / (4.0f * qw), (m[8] - m[2]) / (4.0f * qw),
                            (m[1] - m[4]) / (4.0f * qw), qw};
        const float Rc[4] = {-R[0], -R[1], -R[2], R[3]};
        float q[4];
        QuatMul(Rc, rot, q);
        for (int k = 0; k < 4; k++) rot[k] = q[k];
    }
    return GsViewEntryJson(id, GsRigKind::Camera, pos, rot, focus);
}

std::string GsDisplayRigViewEntry(const float center[3], float yaw, float pitch, float vHeight,
                                  float displayHeightM, float nominalDistanceM,
                                  const std::string& id) {
    float pos[3], rot[4];
    GsDisplayViewEntryPose(center, yaw, pitch, vHeight, displayHeightM, nominalDistanceM, pos, rot);
    return GsViewEntryJson(id, GsRigKind::Display, pos, rot, center);
}

void GsViewpoints::OnLoad(const GsSceneCamera& scene, const GsRigFlags& cliFlags,
                          const GsPhotoLiftSignature& sceneSig, bool cameraRigActive,
                          const GsCameraRig& camRig, float fitVHeight, float displayHeightM,
                          float nominalDistanceM, const GsRigResolveInput& in) {
    wall = !(scene.present && scene.authored);
    nav.Reset(scene);
    trans.Cancel();
    rigLabels.clear();
    defaults = GsViewDefaults();
    sig = sceneSig;
    if (nav.Count() == 0) return;
    if (cameraRigActive && camRig.valid) {
        defaults = GsViewDefaultsFromCameraRig(camRig);
    } else {
        defaults.convergenceM = GsDisplayEyeDistance(fitVHeight, displayHeightM, nominalDistanceM);
        // An entry that frames with the camera rig and names no lens inherits the
        // opening view's, resolved once now (never a fresh estimate per view).
        GsResolveViewLens(scene, cliFlags, in, defaults.lens);
    }
    for (int i = 0; i < nav.Count(); i++)
        rigLabels.push_back(GsRigLabel(GsViewRigKind(scene, i, cliFlags, &sig)));
    std::printf("[INFO]  Viewpoints: %d, opening view %d; inherited lens %s fx=%.1f, "
                "convergence %.3f\n", nav.Count(), nav.Default(),
                defaults.lens.valid ? "yes" : "no", defaults.lens.fx, defaults.convergenceM);
}

bool GsViewpoints::Begin(int target, const GsSceneCamera& scene, const GsRigFlags& cliFlags,
                         bool cameraRigActive, const float curRotRub[4],
                         const dxr_rig_display_info& info, float orbitYaw, float orbitPitch,
                         const char* why) {
    if (target < 0 || target >= nav.Count()) return false;
    const GsRigKind cur = cameraRigActive ? GsRigKind::Camera : GsRigKind::Display;
    const GsRigKind to = GsViewRigKind(scene, target, cliFlags, &sig);
    float toQ[4];
    GsViewRestRotationRub(scene, target, toQ);
    if (to == GsRigKind::Display) {  // the display rig keeps yaw and pitch only
        float y = 0.0f, p = 0.0f;
        GsYawPitchFromQuat(toQ, y, p);
        GsQuatFromYawPitch(y, p, toQ);
    }
    const float turn = GsQuatAngleDeg(curRotRub, toQ);
    const bool move = lastRigValid;
    if (!move) {
        // Nothing submitted yet to move from (or no XR_DXR_view_rig): the view is
        // placed at once. Said once.
        static bool s_said = false;
        if (!s_said) {
            s_said = true;
            std::printf("[INFO]  Viewpoint: no rig descriptor to move from yet; placing at once\n");
        }
    }
    std::printf("[INFO]  Viewpoint -> %d of %d '%s' (%s%s, %s; turn %.1fdeg) [%s]\n", target + 1,
                nav.Count(), nav.Name(target).c_str(), GsRigLabel(to), cur != to ? " from the other rig" : "",
                move ? "move" : "placed", turn, why ? why : "");
    nav.SetCurrent(target);  // the dock and the chip name the target at once
    if (!move) {
        trans.Cancel();
        return true;
    }
    orbit0_[0] = cameraRigActive ? orbitYaw : 0.0f;
    orbit0_[1] = cameraRigActive ? orbitPitch : 0.0f;
    trans.StartMove(lastRig, info, target);
    return true;
}

void GsViewpoints::Tick(float dt, bool cameraRigActive, float& orbitYaw, float& orbitPitch) {
    trans.Update(dt);
    if (trans.Moving() && cameraRigActive) {
        const float e = trans.MoveProgress();
        orbitYaw = orbit0_[0] * (1.0f - e);
        orbitPitch = orbit0_[1] * (1.0f - e);
    }
}

bool GsViewpoints::DisplayClip(dxr_pose* pose, float* vHeight) const {
    if (!trans.Active() || !lastRigValid || lastRig.type != DXR_RIG_DISPLAY) return false;
    *pose = lastRig.u.display.pose;
    *vHeight = lastRig.u.display.virtual_display_height;
    return true;
}

float GsViewpoints::CameraNear(float ownNear) const {
    if (!trans.Moving() || !trans.FromDisplay() || !lastRigValid || lastRig.type != DXR_RIG_CAMERA)
        return ownNear;
    const dxr_camera_rig& c = lastRig.u.camera;
    if (!(c.inv_convergence_distance > 1e-9f)) return ownNear;
    const float d = 1.0f / c.inv_convergence_distance;
    const float displayNear = d * (1.0f - 2.0f * c.half_tan_vfov);
    return std::max(ownNear, (1.0f - trans.MoveProgress()) * displayNear);
}

float GsViewpoints::BackdropWeight(bool displayRigNow) const {
    if (!wall) return 0.0f;
    const float target = displayRigNow ? 1.0f : 0.0f;
    if (!trans.Moving()) return target;
    const float from = trans.FromDisplay() ? 1.0f : 0.0f;
    const float e = trans.MoveProgress();
    return from + (target - from) * e;
}

bool GsViewpoints::Filter(const dxr_rig& live, dxr_rig* out) {
    trans.Prime(live);
    dxr_rig pre;
    const bool changed = trans.Apply(live, out, &pre);
    lastRig = pre;  // before the spread scale: a retarget continues from it, no jump
    lastRigValid = true;
    return changed;
}
