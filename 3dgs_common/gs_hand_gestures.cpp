// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Pinch-gesture math (see hand_gestures.h for the spec).
 */

#include "gs_hand_gestures.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace gshands {

namespace {

constexpr float kPi = 3.14159265358979323846f;

float dist3(const float a[3], const float b[3]) {
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

//! Wrap an angle difference into (-pi, pi].
float wrapAngle(float a) {
    while (a > kPi) a -= 2.f * kPi;
    while (a <= -kPi) a += 2.f * kPi;
    return a;
}

} // namespace

void HandGestureConfig::applyEnvironment() {
    if (const char* e = std::getenv("DXR_GS_HANDS_PINCH_M")) {
        float v = 0.f;
        if (std::sscanf(e, "%f", &v) == 1 && v > 0.f) {
            pinchEnterM = v;
            pinchExitM = v * 1.4f;
            std::printf("hands: DXR_GS_HANDS_PINCH_M -> pinch enter %.3f m, exit %.3f m\n", pinchEnterM, pinchExitM);
        }
    }
    if (const char* e = std::getenv("DXR_GS_HANDS_PINCH_STACKED")) {
        float v = 0.f;
        if (std::sscanf(e, "%f", &v) == 1 && v >= 0.f) {
            stackedEnterBoost = v;
            std::printf("hands: DXR_GS_HANDS_PINCH_STACKED -> enter +%.0f%% when the tips are stacked\n", v * 100.f);
        }
    }
    if (const char* e = std::getenv("DXR_GS_HANDS_ORBIT_RAD_PER_M")) {
        float v = 0.f;
        if (std::sscanf(e, "%f", &v) == 1 && v > 0.f) {
            orbitRadPerM = v;
            std::printf("hands: DXR_GS_HANDS_ORBIT_RAD_PER_M -> %.2f rad/m\n", v);
        }
    }
}

bool PinchDetector::update(bool tracked, float tipDistanceM, float enterM, float exitM) {
    if (!tracked) {
        pinched_ = false;
        return false;
    }
    if (pinched_) {
        if (tipDistanceM > exitM) pinched_ = false;
    } else {
        if (tipDistanceM < enterM) pinched_ = true;
    }
    return pinched_;
}

void HandGestureController::reset() {
    for (int h = 0; h < 2; ++h) {
        pinch_[h].reset();
        stackedHold_[h] = 0.f;
        tipDist_[h] = -1.f;
        pointValid_[h] = false;
        prevOne_[h] = false;
        wasPinched_[h] = false;
        swallow_[h] = false;
        tapCandidate_[h] = false;
        tapReleaseTime_[h] = -1.0;
    }
    prevTwo_ = false;
    prevTime_ = -1.0;
    prevOrbitHand_ = -1;
}

HandGestureDelta HandGestureController::update(const HandGestureFrame& frame) {
    HandGestureDelta out;

    // Frame interval for the EMA. The first frame, a stalled clock or a
    // long gap all count as "no smoothing history" rather than a huge step.
    float dt = 0.f;
    if (prevTime_ >= 0.0 && frame.timeSec > prevTime_) {
        dt = (float)(frame.timeSec - prevTime_);
        if (dt > 0.25f) dt = 0.25f;
    }
    prevTime_ = frame.timeSec;

    const float ls = frame.lengthScale > 0.f ? frame.lengthScale : 1.f;
    bool pinched[2] = {false, false};
    float handScale[2] = {1.f, 1.f};  // palm scale for the double-pinch distances
    for (int h = 0; h < 2; ++h) {
        const HandGestureSample& s = frame.hand[h];
        if (!s.tracked) {
            pinch_[h].reset();
            stackedHold_[h] = 0.f;
            tipDist_[h] = -1.f;
            pointValid_[h] = false;
            continue;
        }
        float thumb[3], index[3];
        for (int i = 0; i < 3; ++i) {
            thumb[i] = s.thumbTip[i] * ls;
            index[i] = s.indexTip[i] * ls;
        }
        tipDist_[h] = dist3(thumb, index);
        // Hand-relative thresholds (see the header): a known palm length
        // scales the metre distances to this hand's size, gain and all.
        float enter = cfg_.pinchEnterM, exit = cfg_.pinchExitM;
        if (s.palmLengthM > 0.f && cfg_.referencePalmM > 0.f) {
            const float hs = (s.palmLengthM * ls) / cfg_.referencePalmM;
            enter *= hs;
            exit *= hs;
            handScale[h] = hs;
        }
        // Stacked tips: one hides the other from the tracker (see the config).
        if (cfg_.stackedEnterBoost > 0.f && tipDist_[h] > 1.0e-5f && cfg_.stackedFullCos > cfg_.stackedFromCos) {
            const float c = std::fabs(index[1] - thumb[1]) / tipDist_[h];
            float w = (c - cfg_.stackedFromCos) / (cfg_.stackedFullCos - cfg_.stackedFromCos);
            w = w < 0.f ? 0.f : (w > 1.f ? 1.f : w);
            w = w * w * (3.f - 2.f * w);
            // Peak-hold: closing the fingers shortens the vertical part of the
            // axis (0.78 open -> 0.60 closed in the trace), which would drop
            // the boost exactly while the pinch is being made.
            const float held = stackedHold_[h] - (cfg_.stackedHoldS > 0.f ? dt / cfg_.stackedHoldS : 1.f);
            if (w < held) w = held;
            stackedHold_[h] = w;
            enter *= 1.f + cfg_.stackedEnterBoost * w;
            if (exit < enter * 1.12f) exit = enter * 1.12f;
        }
        pinched[h] = pinch_[h].update(true, tipDist_[h], enter, exit);

        // The pinch point is the midpoint of the two tips; smooth it.
        float raw[3];
        for (int i = 0; i < 3; ++i) raw[i] = 0.5f * (thumb[i] + index[i]);
        if (!pointValid_[h] || cfg_.smoothTauS <= 0.f || dt <= 0.f) {
            for (int i = 0; i < 3; ++i) point_[h][i] = raw[i];
        } else {
            const float alpha = 1.f - std::exp(-dt / cfg_.smoothTauS);
            for (int i = 0; i < 3; ++i) point_[h][i] += alpha * (raw[i] - point_[h][i]);
        }
        pointValid_[h] = true;
    }

    // ── double pinch (= reset), on the raw pinch states ──
    const double t = frame.timeSec;
    for (int h = 0; h < 2; ++h) {
        const bool p = pinched[h];
        const bool other = pinched[h ^ 1];
        const float travelMax = cfg_.doublePinchMaxTravelM * handScale[h];
        const float apartMax = cfg_.doublePinchMaxApartM * handScale[h];
        if (p && !wasPinched_[h]) {
            // Onset: the second half of a double pinch, or a candidate first half.
            if (!other && tapReleaseTime_[h] >= 0.0 && t - tapReleaseTime_[h] <= cfg_.doublePinchMaxGapS &&
                dist3(point_[h], tapPoint_[h]) <= apartMax) {
                out.doublePinch = true;
                swallow_[h] = true;
                tapReleaseTime_[h] = -1.0;
                tapCandidate_[h] = false;
            } else {
                tapCandidate_[h] = !other;
                onsetTime_[h] = t;
                for (int i = 0; i < 3; ++i) onsetPoint_[h][i] = point_[h][i];
            }
        } else if (p) {
            // Held: stops being a tap once it is long, moves, or the other hand joins.
            if (tapCandidate_[h] && (other || t - onsetTime_[h] > cfg_.doublePinchMaxHoldS ||
                                     dist3(point_[h], onsetPoint_[h]) > travelMax))
                tapCandidate_[h] = false;
        } else if (wasPinched_[h]) {
            // Release (a tracking loss also lands here, untracked: never a tap).
            if (swallow_[h]) {
                swallow_[h] = false;
            } else if (tapCandidate_[h] && frame.hand[h].tracked &&
                       t - onsetTime_[h] <= cfg_.doublePinchMaxHoldS) {
                tapReleaseTime_[h] = t;
                for (int i = 0; i < 3; ++i) tapPoint_[h][i] = onsetPoint_[h][i];
            }
            tapCandidate_[h] = false;
        }
        if (tapReleaseTime_[h] >= 0.0 && t - tapReleaseTime_[h] > cfg_.doublePinchMaxGapS)
            tapReleaseTime_[h] = -1.0;
        wasPinched_[h] = p;
    }
    // A swallowed pinch drives nothing until it opens.
    for (int h = 0; h < 2; ++h)
        if (swallow_[h]) pinched[h] = false;

    // Why last frame's one-hand orbit is not continuing (for the fling).
    auto orbitEndFor = [&](int nowOrbitHand) {
        if (prevOrbitHand_ < 0 || nowOrbitHand == prevOrbitHand_) return OrbitEnd::Ongoing;
        const int h = prevOrbitHand_;
        if (!frame.hand[h].tracked) return OrbitEnd::Lost;
        if (!pinch_[h].pinched() && !pinched[0] && !pinched[1]) return OrbitEnd::Released;
        return OrbitEnd::Other;
    };

    bool two = pinched[0] && pinched[1];
    float mid[3] = {0.f, 0.f, 0.f}, v[3] = {0.f, 0.f, 0.f}, d = 0.f;
    if (two) {
        for (int i = 0; i < 3; ++i) {
            mid[i] = 0.5f * (point_[0][i] + point_[1][i]);
            v[i] = point_[1][i] - point_[0][i];
        }
        d = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        // Implausibly far apart: not a gesture. Drop the baseline so the
        // next plausible frame re-anchors instead of integrating the glitch.
        if (d > cfg_.maxHandSeparationM) {
            two = false;
            prevTwo_ = false;
            prevOne_[0] = prevOne_[1] = false;
            out.orbitEnd = orbitEndFor(-1);
            prevOrbitHand_ = -1;
            return out;
        }
    }
    const int one = (!two && pinched[0]) ? 0 : (!two && pinched[1]) ? 1 : -1;
    const float k = cfg_.orbitRadPerM;

    if (two) {
        out.twoHand = true;
        // Roll is measured in the display plane (XY); the view axis is Z.
        const float angle = std::atan2(v[1], v[0]);
        if (prevTwo_) {
            // Midpoint drag = orbit, mouse-drag sign convention.
            out.yaw = -(mid[0] - prevMid_[0]) * k;
            out.pitch = (mid[1] - prevMid_[1]) * k;
            // Separation ratio = zoom, clamped so one bad sample cannot slam it.
            if (prevDist_ > 1.0e-4f && d > 1.0e-4f) {
                float z = d / prevDist_;
                if (z > cfg_.maxZoomStep) z = cfg_.maxZoomStep;
                if (z < 1.f / cfg_.maxZoomStep) z = 1.f / cfg_.maxZoomStep;
                out.zoom = z;
            }
            // The hands turning CCW (as the viewer sees them) must turn the
            // model CCW on screen. The rig is the camera: rolling it by +a
            // turns the world by -a, so the rig gets the negated angle.
            out.roll = -wrapAngle(angle - prevAngle_);
        }
        for (int i = 0; i < 3; ++i) prevMid_[i] = mid[i];
        prevDist_ = d;
        prevAngle_ = angle;
        prevTwo_ = true;
        prevOne_[0] = prevOne_[1] = false;
    } else if (one >= 0) {
        out.oneHandOrbit = true;
        const float* p = point_[one];
        if (prevOne_[one]) {
            out.yaw = -(p[0] - prevPoint_[one][0]) * k;
            out.pitch = (p[1] - prevPoint_[one][1]) * k;
        }
        for (int i = 0; i < 3; ++i) prevPoint_[one][i] = p[i];
        prevOne_[one] = true;
        prevOne_[one ^ 1] = false;
        prevTwo_ = false;
    } else {
        prevTwo_ = false;
        prevOne_[0] = prevOne_[1] = false;
    }

    const int orbitHand = out.oneHandOrbit ? one : -1;
    out.orbitEnd = orbitEndFor(orbitHand);
    prevOrbitHand_ = orbitHand;
    return out;
}

} // namespace gshands
