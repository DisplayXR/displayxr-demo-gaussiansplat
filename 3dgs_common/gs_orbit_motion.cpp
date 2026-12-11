// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Orbit motion: fling inertia + reset glide (see orbit_motion.h and
 *         docs/orbit-motion.md).
 */

#include "gs_orbit_motion.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace gsorbit {

namespace {

constexpr float kPi = 3.14159265358979323846f;

float wrapAngle(float a) {
    a = std::fmod(a + kPi, 2.f * kPi);
    if (a < 0.f) a += 2.f * kPi;
    return a - kPi;
}

float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// Channel indices of the reset glide.
enum { kYaw = 0, kPitch, kRoll, kLogZoom, kPosX, kPosY, kPosZ };

bool envLookup(const char* key, float* value) {
    char name[96];
    std::snprintf(name, sizeof(name), "DXR_GS_%s", key);
    const char* e = std::getenv(name);
    if (!e || !*e) return false;
    return std::sscanf(e, "%f", value) == 1;
}

} // namespace

void OrbitMotionConfig::applyEnvironment() { applyLookup(envLookup); }

void OrbitMotionConfig::applyLookup(bool (*get)(const char* key, float* value)) {
    float v = 0.f;
    auto log = [](const char* key, float val) {
        std::printf("orbit: DXR_GS_%s -> %g\n", key, val);
    };
    if (get("FLING", &v)) { flingEnabled = v != 0.f; log("FLING", v); }
    if (get("FLING_MOUSE", &v)) { flingMouse = v != 0.f; log("FLING_MOUSE", v); }
    if (get("FLING_TAU", &v) && v > 0.f) { tauS = v; log("FLING_TAU", v); }
    if (get("FLING_FRICTION", &v) && v >= 0.f) { frictionRadS2 = v; log("FLING_FRICTION", v); }
    if (get("FLING_MAX", &v) && v > 0.f) { maxSpeed = v; log("FLING_MAX", v); }
    if (get("FLING_MIN_SCALE", &v) && v > 0.f) { minSpeedScale = v; log("FLING_MIN_SCALE", v); }
    if (get("RESET_OMEGA", &v) && v > 0.f) { resetOmega = v; log("RESET_OMEGA", v); }
}

// â”€â”€ drag + fling â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

void OrbitMotion::beginDrag(OrbitSource src, double t, float yaw, float pitch) {
    if (dragSuppressed_ && resetting_) return;  // the drag the reset interrupted
    dragSuppressed_ = false;
    stop();  // a grab catches the coast / glide
    dragging_ = true;
    src_ = src;
    head_ = 0;
    count_ = 0;
    travel_ = 0.f;
    lastYaw_ = yaw;
    lastPitch_ = pitch;
    samples_[0] = {t, yaw, pitch};
    count_ = 1;
}

void OrbitMotion::dragSample(double t, float yaw, float pitch) {
    if (!dragging_) return;
    const float dy = yaw - lastYaw_, dp = pitch - lastPitch_;
    travel_ += std::sqrt(dy * dy + dp * dp);
    lastYaw_ = yaw;
    lastPitch_ = pitch;

    // Decimate bursts (a 1 kHz mouse): within 2 ms the newest sample replaces
    // the previous one, so the ring always spans well over the peak window.
    const int newest = (head_ + count_ - 1) % kMaxSamples;
    if (count_ > 1 && t - samples_[newest].t < 0.002) {
        samples_[newest] = {t, yaw, pitch};
        return;
    }
    if (count_ > 0 && t < samples_[newest].t) t = samples_[newest].t;  // monotonic
    if (count_ < kMaxSamples) {
        samples_[(head_ + count_) % kMaxSamples] = {t, yaw, pitch};
        ++count_;
    } else {
        samples_[head_] = {t, yaw, pitch};
        head_ = (head_ + 1) % kMaxSamples;
    }
}

bool OrbitMotion::fitSpeed(double t0, double t1, float out[2], int* countOut) const {
    // Least-squares slope of yaw(t) and pitch(t) over samples in [t0, t1].
    double st = 0, sy = 0, sp = 0;
    int n = 0;
    double tmin = 1e300, tmax = -1e300;
    for (int i = 0; i < count_; ++i) {
        const Sample& s = samples_[(head_ + i) % kMaxSamples];
        if (s.t < t0 - 1e-9 || s.t > t1 + 1e-9) continue;
        st += s.t; sy += s.yaw; sp += s.pitch;
        if (s.t < tmin) tmin = s.t;
        if (s.t > tmax) tmax = s.t;
        ++n;
    }
    if (countOut) *countOut = n;
    if (n < 3 || (tmax - tmin) < cfg_.minSpanS) return false;
    const double mt = st / n, my = sy / n, mp = sp / n;
    double stt = 0, sty = 0, stp = 0;
    for (int i = 0; i < count_; ++i) {
        const Sample& s = samples_[(head_ + i) % kMaxSamples];
        if (s.t < t0 - 1e-9 || s.t > t1 + 1e-9) continue;
        const double dt = s.t - mt;
        stt += dt * dt;
        sty += dt * (s.yaw - my);
        stp += dt * (s.pitch - mp);
    }
    if (stt <= 0) return false;
    out[0] = (float)(sty / stt);
    out[1] = (float)(stp / stt);
    return true;
}

bool OrbitMotion::fitEndVelocity(double t0, double t1, float out[2]) const {
    // Least-squares y = a + b u + c u^2 with u = t - t1 (so b = dy/dt at t1),
    // via the 3x3 normal equations (Cramer's rule).
    double S[5] = {0, 0, 0, 0, 0};  // sum u^k
    double Ty[3] = {0, 0, 0}, Tp[3] = {0, 0, 0};
    int n = 0;
    for (int i = 0; i < count_; ++i) {
        const Sample& s = samples_[(head_ + i) % kMaxSamples];
        if (s.t < t0 - 1e-9 || s.t > t1 + 1e-9) continue;
        const double u = s.t - t1;
        double uk = 1.0;
        for (int k = 0; k < 5; ++k) {
            S[k] += uk;
            if (k < 3) { Ty[k] += uk * s.yaw; Tp[k] += uk * s.pitch; }
            uk *= u;
        }
        ++n;
    }
    if (n < 5) return false;
    auto det3 = [](double a, double b, double c, double d, double e, double f, double g, double h, double i) {
        return a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    };
    const double D = det3(S[0], S[1], S[2], S[1], S[2], S[3], S[2], S[3], S[4]);
    if (std::fabs(D) < 1e-30) return false;
    // b = det(M with column 1 replaced by T) / D
    out[0] = (float)(det3(S[0], Ty[0], S[2], S[1], Ty[1], S[3], S[2], Ty[2], S[4]) / D);
    out[1] = (float)(det3(S[0], Tp[0], S[2], S[1], Tp[1], S[3], S[2], Tp[2], S[4]) / D);
    return true;
}

FlingVerdict OrbitMotion::evaluate(double tRelease, float vel[2]) const {
    FlingVerdict v;
    v.travel = travel_;
    const OrbitSourceTuning& tun = cfg_.source[(int)src_];
    if (!cfg_.flingEnabled) { v.reason = "disabled"; return v; }
    if (src_ == OrbitSource::Mouse && !cfg_.flingMouse) { v.reason = "disabled for mouse"; return v; }
    if (travel_ < cfg_.minTravelRad) { v.reason = "too short"; return v; }

    const double tEnd = tRelease - tun.trailSkipS;
    float rel[2];
    if (!fitSpeed(tEnd - tun.windowS, tEnd, rel, nullptr)) { v.reason = "stopped before release"; return v; }
    // A straight-line fit reports the speed at the window's middle, which
    // lags an accelerating flick (and the coast would start slower than the
    // hand). A quadratic fit evaluated at the window's END removes the lag;
    // it is noisier, so each axis keeps the linear sign and at most 1.5x its
    // magnitude.
    float endVel[2];
    if (fitEndVelocity(tEnd - tun.windowS, tEnd, endVel)) {
        for (int k = 0; k < 2; ++k) {
            if (endVel[k] * rel[k] <= 0.f) continue;
            const float lim = 1.5f * std::fabs(rel[k]);
            rel[k] = rel[k] > 0.f ? (endVel[k] < lim ? endVel[k] : lim) : (endVel[k] > -lim ? endVel[k] : -lim);
        }
    }
    v.speed = std::sqrt(rel[0] * rel[0] + rel[1] * rel[1]);

    // Peak speed over the recent past (same window length, sliding end).
    float peak = v.speed;
    for (int i = 0; i < count_; ++i) {
        const Sample& s = samples_[(head_ + i) % kMaxSamples];
        if (s.t < tEnd - cfg_.peakWindowS || s.t > tEnd) continue;
        float w[2];
        if (fitSpeed(s.t - tun.windowS, s.t, w, nullptr)) {
            const float sp = std::sqrt(w[0] * w[0] + w[1] * w[1]);
            if (sp > peak) peak = sp;
        }
    }
    v.peak = peak;

    if (v.speed < tun.minSpeed * cfg_.minSpeedScale) { v.reason = "too slow"; return v; }
    if (v.speed < cfg_.keepRatio * peak) { v.reason = "slowing down (placing)"; return v; }

    v.fling = true;
    v.reason = "throw";
    vel[0] = rel[0];
    vel[1] = rel[1];
    return v;
}

bool OrbitMotion::endDrag(double t, float yaw, float pitch) {
    if (!dragging_) {
        dragSuppressed_ = false;
        return false;
    }
    // The release is a sample: a drag that stopped before the release ends in a
    // flat run, which pulls the fitted speed to zero.
    dragSample(t, yaw, pitch);
    dragging_ = false;

    float vel[2] = {0.f, 0.f};
    verdict_ = evaluate(t, vel);
    if (!verdict_.fling) return false;

    // Axis lock: a mostly-horizontal throw spins level (and vice versa).
    const float ay = std::fabs(vel[0]), ap = std::fabs(vel[1]);
    if (ap < cfg_.axisLockTan * ay) vel[1] = 0.f;
    else if (ay < cfg_.axisLockTan * ap) vel[0] = 0.f;
    // Speed cap, direction kept.
    const float s = std::sqrt(vel[0] * vel[0] + vel[1] * vel[1]);
    if (s > cfg_.maxSpeed && s > 0.f) {
        vel[0] *= cfg_.maxSpeed / s;
        vel[1] *= cfg_.maxSpeed / s;
    }
    vel_[0] = vel[0];
    vel_[1] = vel[1];
    coasting_ = true;
    return true;
}

void OrbitMotion::stop() {
    coasting_ = false;
    resetting_ = false;
    vel_[0] = vel_[1] = 0.f;
}

// â”€â”€ reset glide â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

void OrbitMotion::startReset(const OrbitPose& cur, const OrbitPose& tgt) {
    const float c[kCh] = {cur.yaw, cur.pitch, cur.roll,
                          std::log(cur.zoom > 1e-6f ? cur.zoom : 1e-6f),
                          cur.pos[0], cur.pos[1], cur.pos[2]};
    float g[kCh] = {tgt.yaw, tgt.pitch, tgt.roll,
                    std::log(tgt.zoom > 1e-6f ? tgt.zoom : 1e-6f),
                    tgt.pos[0], tgt.pos[1], tgt.pos[2]};
    // Shortest way home for the wrapping angles.
    // (Only when it is actually more than half a turn away, so an ordinary
    // target stays bit-exact.)
    if (std::fabs(g[kYaw] - c[kYaw]) > kPi) g[kYaw] = c[kYaw] + wrapAngle(g[kYaw] - c[kYaw]);
    if (std::fabs(g[kRoll] - c[kRoll]) > kPi) g[kRoll] = c[kRoll] + wrapAngle(g[kRoll] - c[kRoll]);
    if (std::fabs(g[kPitch] - c[kPitch]) > kPi) g[kPitch] = c[kPitch] + wrapAngle(g[kPitch] - c[kPitch]);
    targetZoom_ = tgt.zoom > 1e-6f ? tgt.zoom : 1e-6f;
    for (int i = 0; i < kCh; ++i) {
        target_[i] = g[i];
        err_[i] = err0_[i] = c[i] - g[i];
        rvel_[i] = 0.f;
    }
    // Inherit the coast so the return curves out of the spin, no lurch.
    if (coasting_) {
        rvel_[kYaw] = vel_[0];
        rvel_[kPitch] = vel_[1];
    }
    coasting_ = false;
    dragSuppressed_ = dragging_;
    dragging_ = false;
    resetting_ = true;
    resetT_ = 0.f;
}

bool OrbitMotion::step(float dt, OrbitPose& pose) {
    if (dt < 0.f) dt = 0.f;
    if (dt > 0.1f) dt = 0.1f;  // a hitch must not teleport the model

    if (resetting_) {
        const float w = cfg_.resetOmega;
        const float e = std::exp(-w * dt);
        resetT_ += dt;
        bool settled = true;
        for (int i = 0; i < kCh; ++i) {
            // Critically damped closed form: exact for any dt.
            const float x0 = err_[i], v0 = rvel_[i];
            const float b = v0 + w * x0;
            err_[i] = (x0 + b * dt) * e;
            rvel_[i] = (v0 - w * b * dt) * e;
            // Settled when the residual is a sliver of the journey (or of a
            // small absolute floor for channels that barely moved).
            const float floorScale = (i >= kPosX) ? 1e-3f : 0.5f;
            const float scale = std::fabs(err0_[i]) > floorScale ? std::fabs(err0_[i]) : floorScale;
            const float tol = 1e-3f * scale;
            if (std::fabs(err_[i]) > tol || std::fabs(rvel_[i]) > tol * w) settled = false;
        }
        if (settled || resetT_ * w >= 9.5f) {
            for (int i = 0; i < kCh; ++i) err_[i] = rvel_[i] = 0.f;
            resetting_ = false;
        }
        pose.yaw = target_[kYaw] + err_[kYaw];
        pose.pitch = target_[kPitch] + err_[kPitch];
        pose.roll = target_[kRoll] + err_[kRoll];
        // exp(log(z)) is not bit-exact: land on the target zoom itself.
        pose.zoom = resetting_ ? std::exp(target_[kLogZoom] + err_[kLogZoom]) : targetZoom_;
        for (int k = 0; k < 3; ++k) pose.pos[k] = target_[kPosX + k] + err_[kPosX + k];
        return true;
    }

    if (coasting_) {
        // Yaw: plain viscous drag, integrated exactly.
        const float tau = cfg_.tauS;
        const float dy = std::exp(-dt / tau);
        pose.yaw += vel_[0] * tau * (1.f - dy);
        vel_[0] *= dy;

        // Pitch: the same drag, plus a brake inside the zone near the clamp:
        // moving toward the limit, it decelerates at exactly the rate that
        // stops it ON the limit (a = v^2 / 2d), so pitch eases in and rests
        // there instead of hitting a wall.
        // No limit (pitchLimit_ <= 0): pitch tumbles freely, like yaw.
        const bool limited = pitchLimit_ > 0.f;
        const float dist = vel_[1] > 0.f ? (pitchLimit_ - pose.pitch) : (pose.pitch + pitchLimit_);
        if (limited && vel_[1] != 0.f && dist < cfg_.pitchBrakeZoneRad) {
            const float v = std::fabs(vel_[1]);
            const float d = dist > 1e-5f ? dist : 1e-5f;
            const float a = v * v / (2.f * d);
            float adv, nv;
            if (v - a * dt <= 0.f) { adv = d; nv = 0.f; }
            else { adv = v * dt - 0.5f * a * dt * dt; nv = v - a * dt; }
            const float sgn = vel_[1] > 0.f ? 1.f : -1.f;
            pose.pitch += sgn * adv;
            vel_[1] = sgn * nv;
        } else {
            const float dp = std::exp(-dt / tau);
            pose.pitch += vel_[1] * tau * (1.f - dp);
            vel_[1] *= dp;
        }
        if (limited && pose.pitch > pitchLimit_) { pose.pitch = pitchLimit_; vel_[1] = 0.f; }
        if (limited && pose.pitch < -pitchLimit_) { pose.pitch = -pitchLimit_; vel_[1] = 0.f; }

        // Constant friction along the velocity: finite stopping time.
        float s = std::sqrt(vel_[0] * vel_[0] + vel_[1] * vel_[1]);
        const float ns = s - cfg_.frictionRadS2 * dt;
        if (ns <= cfg_.stopSpeed || s <= 0.f) {
            coasting_ = false;
            vel_[0] = vel_[1] = 0.f;
        } else {
            vel_[0] *= ns / s;
            vel_[1] *= ns / s;
        }
        return true;
    }
    return false;
}

} // namespace gsorbit
