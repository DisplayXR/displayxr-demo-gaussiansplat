// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for orbit_motion.h: throw-vs-place detection, the coast
 *         physics, the reset glide. No OpenXR runtime, no Vulkan: one console
 *         exe, exit 0 = every case passed.
 */

#include "gs_orbit_motion.h"

#include <cmath>
#include <cstdio>
#include <string>

using gsorbit::OrbitMotion;
using gsorbit::OrbitMotionConfig;
using gsorbit::OrbitPose;
using gsorbit::OrbitSource;
using gsorbit::OrbitPitchRange;
using gsorbit::PitchRange;

namespace {

int g_failures = 0;
int g_checks = 0;
constexpr float kPi = 3.14159265358979323846f;

void Check(bool cond, const std::string& what) {
    ++g_checks;
    std::printf("  %s  %s\n", cond ? "ok  " : "FAIL", what.c_str());
    if (!cond) ++g_failures;
}

bool Near(float a, float b, float tol) { return std::fabs(a - b) <= tol; }

//! Drag with yaw(t) sampled every `dt` from t=0 to t=dur, then release at
//! t=dur+holdS (the angle unchanged during the hold). Returns the motion.
template <typename F>
bool Drag(OrbitMotion& m, OrbitSource src, F yawAt, double dur, double dt, double holdS = 0.0,
          float* releaseYaw = nullptr) {
    m.beginDrag(src, 0.0, yawAt(0.0), 0.f);
    double t = dt;
    for (; t <= dur + 1e-9; t += dt) m.dragSample(t, yawAt(t), 0.f);
    const float y = yawAt(dur);
    if (releaseYaw) *releaseYaw = y;
    return m.endDrag(dur + holdS, y, 0.f);
}

void TestThrowVsPlace() {
    std::printf("throw vs place\n");
    const double dt = 1.0 / 125.0;  // a 125 Hz mouse
    {
        OrbitMotion m;
        // Accelerating flick: yaw = 0.5 a t^2 with a = 40 rad/s^2 over 0.2 s -> 8 rad/s at release.
        bool f = Drag(m, OrbitSource::Mouse, [](double t) { return (float)(20.0 * t * t); }, 0.2, dt);
        Check(f, "accelerating mouse flick flings");
        Check(m.coasting(), "...and coasts");
        Check(Near(m.lastVerdict().speed, 8.0f, 0.6f), "release speed is the instantaneous ~8 rad/s");
    }
    {
        OrbitMotion m;
        // Steady fast swipe released mid-motion: 5 rad/s for 0.3 s.
        Check(Drag(m, OrbitSource::Mouse, [](double t) { return (float)(5.0 * t); }, 0.3, dt),
              "fast steady swipe released mid-motion flings");
    }
    {
        OrbitMotion m;
        // Decelerating to a placement: yaw = 1 - (1 - t/0.4)^3 (ease-out), released at 0.36 s
        // where the speed has fallen to 3% of its peak... well under keepRatio.
        auto ease = [](double t) { double u = 1.0 - t / 0.4; return (float)(2.0 * (1.0 - u * u * u)); };
        Check(!Drag(m, OrbitSource::Mouse, ease, 0.36, dt), "a drag slowing to a stop does not fling");
        Check(std::string(m.lastVerdict().reason).find("slow") != std::string::npos,
              std::string("...reason: ") + m.lastVerdict().reason);
    }
    {
        OrbitMotion m;
        // Decelerating but still fast in absolute terms: 15 -> 5 rad/s. Under 0.5 x peak = placing.
        auto decel = [](double t) { return (float)(15.0 * t - 25.0 * t * t); };  // v = 15 - 50t, 0.2 s -> 5
        Check(!Drag(m, OrbitSource::Mouse, decel, 0.2, dt), "fast but braking hard (15 -> 5 rad/s) does not fling");
    }
    {
        OrbitMotion m;
        // Fast swipe, then held still 0.2 s before the button comes up (no events while still).
        Check(!Drag(m, OrbitSource::Mouse, [](double t) { return (float)(6.0 * t); }, 0.3, dt, 0.2),
              "swipe, stop, then release does not fling");
    }
    {
        OrbitMotion m;
        Check(!Drag(m, OrbitSource::Mouse, [](double t) { return (float)(1.5 * t); }, 0.5, dt),
              "slow steady mouse drag (1.5 rad/s) does not fling");
        OrbitMotion touch;
        Check(Drag(touch, OrbitSource::Touch, [](double t) { return (float)(2.5 * t); }, 0.3, 1.0 / 120.0),
              "the same kind of drag at 2.5 rad/s flings on touch (lower bar)");
    }
    {
        OrbitMotion m;
        // Click with a 1-pixel wobble: tiny travel.
        Check(!Drag(m, OrbitSource::Mouse, [](double t) { return (float)(0.1 * t); }, 0.05, dt),
              "a click / tap never flings");
    }
    {
        OrbitMotionConfig c;
        c.flingMouse = false;
        OrbitMotion m(c);
        Check(!Drag(m, OrbitSource::Mouse, [](double t) { return (float)(20.0 * t * t); }, 0.2, dt),
              "FLING_MOUSE=0 disables mouse throws");
        OrbitMotion h(c);
        Check(Drag(h, OrbitSource::Hand, [](double t) { return (float)(20.0 * t * t); }, 0.2, 1.0 / 60.0),
              "...but not hand throws");
    }
}

void TestHandTrailSkip() {
    std::printf("hand: the finger-opening tail is ignored\n");
    // Arm moving at 4 rad/s; the last 40 ms the pinch point jerks backward
    // (fingers opening) before the release is detected.
    auto yaw = [](double t) {
        const double tOpen = 0.26;
        if (t <= tOpen) return (float)(4.0 * t);
        return (float)(4.0 * tOpen - 6.0 * (t - tOpen));
    };
    OrbitMotion m;
    const bool f = Drag(m, OrbitSource::Hand, yaw, 0.30, 1.0 / 90.0);
    Check(f, "hand throw still flings despite the opening artefact");
    Check(m.coastYawRate() > 3.0f, "...in the arm's direction at about its speed");
}

void TestCoast() {
    std::printf("coast physics\n");
    OrbitMotion m;
    const double dt = 1.0 / 125.0;
    float rel = 0.f;
    Drag(m, OrbitSource::Mouse, [](double t) { return (float)(4.0 * t); }, 0.3, dt, 0.0, &rel);
    const float v0 = m.coastYawRate();
    Check(Near(v0, 4.0f, 0.05f), "coast starts at the release speed (velocity continuity)");
    OrbitPose p;
    p.yaw = rel;
    const float h = 1.f / 60.f;
    m.step(h, p);
    Check(Near((p.yaw - rel) / h, v0, 0.1f), "first frame moves at the release speed (no jump)");
    float prevV = m.coastYawRate();
    bool monotonic = true;
    int frames = 1;
    while (m.step(h, p) && frames < 2000) {
        ++frames;
        if (m.coasting() && m.coastYawRate() > prevV + 1e-6f) monotonic = false;
        prevV = m.coastYawRate();
    }
    const float travel = p.yaw - rel;
    Check(monotonic, "speed only ever decreases");
    Check(frames < 60 * 4, "stops in finite time (< 4 s), friction kills the crawl");
    Check(travel > 0.6f * v0 * 0.7f && travel < v0 * 0.7f, "coast angle a bit under v0 * tau");
    std::printf("      (4 rad/s throw: coast %.0f deg over %.2f s)\n", travel * 57.2958f, frames / 60.f);

    // Frame-rate independence: the same throw at 15 fps lands within 3%.
    OrbitMotion m2;
    Drag(m2, OrbitSource::Mouse, [](double t) { return (float)(4.0 * t); }, 0.3, dt);
    OrbitPose p2;
    p2.yaw = rel;
    while (m2.step(1.f / 15.f, p2)) {}
    Check(Near(p2.yaw - rel, travel, 0.03f * travel), "15 fps coasts the same arc as 60 fps");
}

void TestCapAndAxisLock() {
    std::printf("speed cap + axis lock\n");
    OrbitMotion m;
    const double dt = 1.0 / 90.0;
    m.beginDrag(OrbitSource::Hand, 0.0, 0.f, 0.f);
    for (double t = dt; t <= 0.25; t += dt) m.dragSample(t, (float)(20.0 * t), (float)(3.0 * t));
    m.endDrag(0.25, 5.0f, 0.75f);
    Check(m.coasting(), "wild hand flick flings");
    Check(Near(m.coastYawRate(), 2.f * kPi, 1e-3f), "speed capped at one turn per second");
    Check(m.coastPitchRate() == 0.f, "15% pitch component locked out: spins level");

    OrbitMotion d;
    d.beginDrag(OrbitSource::Touch, 0.0, 0.f, 0.f);
    for (double t = dt; t <= 0.25; t += dt) d.dragSample(t, (float)(3.0 * t), (float)(3.0 * t));
    d.endDrag(0.25, 0.75f, 0.75f);
    Check(d.coastYawRate() > 0.f && d.coastPitchRate() > 0.f, "a diagonal throw keeps both axes");
}

void TestPitchLimit() {
    std::printf("pitch eases into its limit\n");
    OrbitMotion m;
    m.setPitchLimit(1.4f);
    const double dt = 1.0 / 120.0;
    m.beginDrag(OrbitSource::Touch, 0.0, 0.f, 0.2f);
    for (double t = dt; t <= 0.2; t += dt) m.dragSample(t, 0.f, (float)(0.2 + 4.0 * t));
    m.endDrag(0.2, 0.f, 1.0f);
    OrbitPose p;
    p.pitch = 1.0f;
    float maxPitch = 0.f, lastStep = 1.f;
    for (int i = 0; i < 600 && m.step(1.f / 60.f, p); ++i) {
        if (p.pitch > maxPitch) { lastStep = p.pitch - maxPitch; maxPitch = p.pitch; }
    }
    Check(maxPitch <= 1.4f + 1e-6f, "never passes the limit");
    Check(lastStep < 0.01f, "arrives slowly (last increment < 0.01 rad), no hard stop");

    std::printf("the pitch range: a floor for a scene that stands on a ground\n");
    const PitchRange object = OrbitPitchRange(1.4f, false, 0.f);
    Check(object.min == -1.4f && object.max == 1.4f, "an object: as far up as down");
    const PitchRange place = OrbitPitchRange(1.4f, true, -0.5f);
    Check(place.min == -1.4f && place.max == 0.f, "a place: from above down to level, never below");
    Check(place.clamp(0.3f) == 0.f && place.clamp(-0.3f) == -0.3f && place.clamp(-2.f) == -1.4f, "clamp");
    const PitchRange low = OrbitPitchRange(1.4f, true, 0.2f);
    Check(low.max == 0.2f && low.min == -1.4f, "an opening view below the floor stays reachable");
    Check(OrbitPitchRange(1.4f, true, -1.5f).min == -1.5f && OrbitPitchRange(1.4f, false, 1.5f).max == 1.5f,
          "so does one beyond the limit");

    std::printf("a fling eases onto the floor\n");
    OrbitMotion g;
    g.setPitchRange(place);
    g.beginDrag(OrbitSource::Touch, 0.0, 0.f, -1.2f);
    for (double t = dt; t <= 0.2; t += dt) g.dragSample(t, 0.f, (float)(-1.2 + 4.0 * t));
    Check(g.endDrag(0.2, 0.f, -0.4f), "the throw flings");
    OrbitPose gp;
    gp.pitch = -0.4f;
    float top = gp.pitch, last = 1.f;
    for (int i = 0; i < 600 && g.step(1.f / 60.f, gp); ++i)
        if (gp.pitch > top) { last = gp.pitch - top; top = gp.pitch; }
    Check(top <= 0.f && top > -0.05f, "reaches the floor and never passes it");
    Check(last < 0.01f, "arrives slowly");

    // From anywhere in the range back to the opening view: inside the range all the way.
    OrbitPose at, home;
    at.pitch = place.min;
    home.pitch = -0.5f;
    g.stop();
    g.startReset(at, home);
    bool inside = true;
    while (g.step(1.f / 60.f, at)) inside = inside && at.pitch >= place.min && at.pitch <= place.max;
    Check(inside && at.pitch == home.pitch, "a reset stays inside the range and lands on the opening pitch");

    std::printf("no pitch limit: a fling tumbles through the pole\n");
    OrbitMotion f;
    f.setPitchLimit(0.f);
    f.beginDrag(OrbitSource::Touch, 0.0, 0.f, 0.2f);
    for (double t = dt; t <= 0.2; t += dt) f.dragSample(t, 0.f, (float)(0.2 + 5.0 * t));
    Check(f.endDrag(0.2, 0.f, 1.2f), "the throw flings");
    OrbitPose q;
    q.pitch = 1.2f;
    float prev = q.pitch;
    bool monotonic = true;
    for (int i = 0; i < 600 && f.step(1.f / 60.f, q); ++i) {
        if (q.pitch < prev) monotonic = false;
        prev = q.pitch;
    }
    Check(q.pitch > 1.5708f + 1.0f, "pitch coasts well past 90 degrees");
    Check(monotonic, "without a brake or a stop on the way");

    // After tumbling several turns the reset takes the short way back.
    OrbitPose from, to;
    from.pitch = 6.2831853f * 3.f + 0.4f;
    f.stop();
    f.startReset(from, to);
    float lo = from.pitch, hi = from.pitch;
    OrbitPose r = from;
    for (int i = 0; i < 600 && f.step(1.f / 60.f, r); ++i) {
        if (r.pitch < lo) lo = r.pitch;
        if (r.pitch > hi) hi = r.pitch;
    }
    Check(hi - lo < 0.5f, "reset unwinds 0.4 rad of pitch, not three turns");

    // The landing writes the target zoom itself (exp(log(z)) is not bit-exact).
    OrbitMotion z;
    OrbitPose zf, zt;
    zf.zoom = 2.37f;
    zt.zoom = 0.7310586f;
    z.startReset(zf, zt);
    OrbitPose zp = zf;
    for (int i = 0; i < 600 && z.step(1.f / 60.f, zp); ++i) {}
    Check(zp.zoom == zt.zoom, "zoom lands bit-exact on the target");
}

void TestCatch() {
    std::printf("catch\n");
    OrbitMotion m;
    Drag(m, OrbitSource::Touch, [](double t) { return (float)(4.0 * t); }, 0.3, 1.0 / 120.0);
    OrbitPose p;
    m.step(0.1f, p);
    m.beginDrag(OrbitSource::Touch, 1.0, p.yaw, 0.f);
    const float y = p.yaw;
    Check(!m.coasting() && !m.step(1.f / 60.f, p) && p.yaw == y, "a new grab stops the coast dead");
}

void TestReset() {
    std::printf("reset glide\n");
    {
        OrbitMotion m;
        OrbitPose cur, tgt;
        cur.yaw = 2.0f; cur.pitch = -0.6f; cur.roll = 0.4f; cur.zoom = 4.0f;
        cur.pos[0] = 1.f; cur.pos[1] = 2.f; cur.pos[2] = 3.f;
        tgt.pos[0] = 0.5f;
        m.startReset(cur, tgt);
        OrbitPose p = cur;
        float t = 0.f, t90 = -1.f;
        bool overshoot = false, monotonic = true;
        float prevErr = 2.0f;
        while (m.step(1.f / 60.f, p) && t < 5.f) {
            t += 1.f / 60.f;
            if (p.yaw < -1e-5f || p.zoom < 1.f - 1e-5f) overshoot = true;
            if (p.yaw > prevErr + 1e-6f) monotonic = false;
            prevErr = p.yaw;
            if (t90 < 0.f && p.yaw <= 0.2f) t90 = t;
        }
        Check(p.yaw == 0.f && p.pitch == 0.f && p.roll == 0.f && p.zoom == 1.f, "lands exactly on target");
        Check(p.pos[0] == 0.5f && p.pos[1] == 0.f && p.pos[2] == 0.f, "pivot lands exactly");
        Check(!overshoot && monotonic, "no overshoot, monotonic approach (critical damping)");
        Check(t90 > 0.35f && t90 < 0.65f, "90% of the way in about half a second");
        Check(t < 1.3f, "settles in under 1.3 s");
        std::printf("      (90%% at %.2f s, landed at %.2f s)\n", t90, t);
    }
    {
        OrbitMotion m;
        OrbitPose cur, tgt;
        cur.yaw = 5.f * 2.f * kPi + 0.3f;  // five turns of flinging later
        m.startReset(cur, tgt);
        OrbitPose p = cur;
        while (m.step(1.f / 60.f, p)) {}
        Check(Near(p.yaw, 5.f * 2.f * kPi, 1e-4f), "takes the short arc home (yaw lands on the equivalent angle)");
    }
    {
        OrbitMotion m;
        OrbitPose cur, tgt;
        cur.zoom = 4.f;
        m.startReset(cur, tgt);
        OrbitPose p = cur;
        float half = -1.f, t = 0.f;
        while (m.step(1.f / 120.f, p)) {
            t += 1.f / 120.f;
            if (half < 0.f && p.zoom <= 2.f) half = t;
        }
        OrbitMotion n;
        cur.zoom = 0.25f;
        n.startReset(cur, tgt);
        p = cur;
        float half2 = -1.f;
        t = 0.f;
        while (n.step(1.f / 120.f, p)) {
            t += 1.f / 120.f;
            if (half2 < 0.f && p.zoom >= 0.5f) half2 = t;
        }
        Check(Near(half, half2, 1.f / 60.f), "zoom glides in log space (4x->1x mirrors 0.25x->1x)");
    }
    {
        // Reset while coasting: inherits the spin and curves out of it.
        OrbitMotion m;
        float rel = 0.f;
        Drag(m, OrbitSource::Touch, [](double t) { return (float)(4.0 * t); }, 0.3, 1.0 / 120.0, 0.0, &rel);
        OrbitPose p;
        p.yaw = rel;  // 1.2 rad
        m.step(1.f / 60.f, p);
        OrbitPose tgt;
        const float before = p.yaw;
        m.startReset(p, tgt);
        m.step(1.f / 60.f, p);
        Check(p.yaw > before, "first glide frame still moves with the spin (velocity inherited)");
        while (m.step(1.f / 60.f, p)) {}
        Check(p.yaw == 0.f, "...then lands home");
    }
    {
        OrbitMotion m;
        OrbitPose cur, tgt;
        cur.yaw = 1.f;
        m.startReset(cur, tgt);
        OrbitPose p = cur;
        m.step(0.1f, p);
        m.beginDrag(OrbitSource::Mouse, 0.0, p.yaw, 0.f);
        Check(!m.resetting(), "a grab mid-glide hands control back to the user");
    }
    {
        // Space pressed while the user is still holding a drag.
        OrbitMotion m;
        m.beginDrag(OrbitSource::Mouse, 0.0, 1.f, 0.f);
        m.dragSample(0.05, 1.1f, 0.f);
        OrbitPose cur, tgt;
        cur.yaw = 1.1f;
        m.startReset(cur, tgt);
        m.beginDrag(OrbitSource::Mouse, 0.1, 1.2f, 0.f);  // the hook sees the held drag move on
        Check(m.resetting() && m.inputSuppressed() && !m.dragging(), "the held drag does not cancel the glide");
        Check(!m.endDrag(0.2, 1.2f, 0.f) && !m.inputSuppressed(), "its release clears the suppression, no fling");
        m.beginDrag(OrbitSource::Mouse, 0.3, 0.5f, 0.f);
        Check(!m.resetting() && m.dragging(), "a fresh grab after that takes over again");
    }
}

} // namespace

int main() {
    TestThrowVsPlace();
    TestHandTrailSkip();
    TestCoast();
    TestCapAndAxisLock();
    TestPitchLimit();
    TestCatch();
    TestReset();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
