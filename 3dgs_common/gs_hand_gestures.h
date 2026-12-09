// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Pinch-gesture math for the splat viewer (ported from displayxr-demo-modelviewer model_common/hand_gestures): hand positions in, rig
 *         deltas out. Pure C++ — no OpenXR, no Vulkan — so it is unit-tested
 *         without a runtime (gs_hand_gestures_test.cpp).
 *
 * Input is the thumb-tip / index-tip position of each hand in the space the
 * hands were located in (the app's LOCAL space: physical metres, +X right,
 * +Y up, +Z toward the viewer, display-plane relative under the rig rule of
 * runtime ADR-034 Amendment 2). Output is what to ADD to the display rig's
 * yaw / pitch / roll and what to MULTIPLY its zoom (ViewParams::scaleFactor)
 * by, with the same sign convention as the mouse drag every leg already
 * implements (`yaw -= dx`, `pitch -= dy_screen`, `scaleFactor *= factor`).
 *
 * Gesture spec
 * ------------
 * - pinch       = thumb tip to index tip distance below `pinchEnterM`; it
 *                 stays a pinch until the distance exceeds `pinchExitM`
 *                 (hysteresis, so a jittery tip does not chatter). The
 *                 thresholds are HAND-RELATIVE: a sample that carries its
 *                 palm length scales them by palm / `referencePalmM`, so a
 *                 hand the provider maps at a gain (Ultraleap relative
 *                 mapping, ~0.48) or the runtime scales to the window
 *                 pinches at the same finger posture as a physical one.
 * - `HandGestureFrame::lengthScale` multiplies every position first, so the
 *                 drag is measured in full-display metres whatever the
 *                 window size (RIG_LOCAL joints are canvas-scaled, runtime
 *                 ADR-034 Amendment 7): the viewer passes display height /
 *                 canvas height.
 * - one hand pinched and moving = ORBIT: the pinch point's lateral motion
 *                 (metres) × `orbitRadPerM` goes to yaw (x) and pitch (y).
 * - both hands pinched:
 *     · inter-hand distance ratio       = ZOOM (dolly) — doubling the
 *                                         separation doubles the zoom
 *     · rotation of the inter-hand vector about the view axis (Z) = ROLL
 *     · midpoint motion                 = ORBIT, as for one hand
 * - a hand that is not tracked contributes nothing; the frame it comes
 *   back re-anchors the gesture, so there is never a jump.
 * - the pinch point is smoothed with a short EMA (`smoothTauS`) BEFORE
 *   differencing, so the deltas are jitter-free without lagging a real
 *   drag noticeably. 0 disables it (the deterministic tests use that).
 * - DOUBLE PINCH (= reset): a short, still pinch on one hand (held <=
 *   `doublePinchMaxHoldS`, travelling <= `doublePinchMaxTravelM`), then a
 *   second pinch on the SAME hand within `doublePinchMaxGapS` of the first
 *   release and within `doublePinchMaxApartM` of it, with the other hand not
 *   pinched. Fires on the second onset; that second pinch is then swallowed
 *   (no deltas) until it is released, so it never grabs the model out of the
 *   reset glide. The distances are palm-scaled like the pinch thresholds.
 * - `orbitEnd` says why a one-hand orbit stopped (released / tracking lost /
 *   turned into something else) so the caller flings only on a clean
 *   release (displayxr-demo-modelviewer docs/orbit-motion.md).
 */
#pragma once

#include <cstdint>

namespace gshands {

struct HandGestureSample {
    bool tracked = false;             //!< both tips located this frame
    float thumbTip[3] = {0.f, 0.f, 0.f};
    float indexTip[3] = {0.f, 0.f, 0.f};
    //! Wrist to middle-finger knuckle (XR_HAND_JOINT_MIDDLE_PROXIMAL_EXT), in
    //! the tips' units; 0 = unknown (the metre thresholds apply as given).
    float palmLengthM = 0.f;
};

struct HandGestureFrame {
    HandGestureSample hand[2];        //!< 0 = left, 1 = right
    double timeSec = 0.0;             //!< monotonic seconds (for the EMA)
    //! Applied to every position and palm length before use; 1 = the
    //! locate space's metres. See the gesture spec above.
    float lengthScale = 1.f;
};

//! Why the one-hand orbit of the previous frame is not continuing.
enum class OrbitEnd {
    Ongoing = 0,  //!< still orbiting, or there was no orbit (not "None": X11 defines it)
    Released,     //!< the pinch opened with the hand tracked: may fling
    Lost,         //!< the hand lost tracking: never fling
    Other,        //!< became a two-hand gesture, a swallowed pinch, ...
};

struct HandGestureDelta {
    float yaw = 0.f;      //!< radians; ADD to the rig yaw
    float pitch = 0.f;    //!< radians; ADD to the rig pitch (caller clamps)
    float roll = 0.f;     //!< radians; ADD to the rig roll about the view axis
    float zoom = 1.f;     //!< MULTIPLY ViewParams::scaleFactor by this
    bool oneHandOrbit = false;  //!< exactly one hand pinched this frame
    bool twoHand = false;       //!< both hands pinched this frame
    bool doublePinch = false;   //!< a double pinch completed this frame (= reset)
    OrbitEnd orbitEnd = OrbitEnd::Ongoing;
    bool any() const { return oneHandOrbit || twoHand; }
};

struct HandGestureConfig {
    //! Tip distance that starts a pinch (for a referencePalmM hand). Tuned on
    //! an Ultraleap trace (displayxr-demo-modelviewer docs/orbit-motion.md §4): touching tips read
    //! 17-23 mm, tips held just apart 23-26 mm.
    float pinchEnterM = 0.0235f;
    //! Stacked tips (the thumb-index axis along the locate space's Y, i.e.
    //! one tip hiding the other from a tracker that looks along Y): the
    //! tracker guesses the hidden tip and a touching pinch reads 25-38 mm
    //! instead of 17-23, against 41 mm and up when open (displayxr-demo-modelviewer docs/orbit-motion.md
    //! §4). Distance says little in this pose, so the test is lenient. The enter distance grows by
    //! this fraction as the axis goes from `stackedFromCos` to `stackedFullCos`
    //! of vertical. 0 = off. The exit distance only grows to stay above enter.
    float stackedEnterBoost = 0.75f;
    float stackedFromCos = 0.5f;
    float stackedFullCos = 0.72f;
    float stackedHoldS = 0.6f;       //!< the boost fades over this long once the axis tilts away
    float pinchExitM = 0.033f;       //!< tip distance that ends it (> enter)
    //! Palm length (wrist to middle knuckle) the pinch distances are stated
    //! for; a sample's own palm length scales them. 0 = never scale.
    float referencePalmM = 0.095f;
    float orbitRadPerM = 10.0f;      //!< 10 cm of pinch drag ~= 57 degrees
    float smoothTauS = 0.05f;        //!< EMA time constant on the pinch point; 0 = off
    float maxZoomStep = 1.25f;       //!< per-frame zoom ratio clamp (both ways)
    //! Two-hand gestures are ignored (and their baseline dropped) while the
    //! hands are further apart than this — a tracking glitch guard, the
    //! reference viewer app's UltraleapScaleRotate `MaxDistance` at hand scale.
    float maxHandSeparationM = 1.0f;
    //! Double pinch (see the spec above). Distances at referencePalmM.
    float doublePinchMaxHoldS = 0.3f;
    float doublePinchMaxGapS = 0.3f;
    float doublePinchMaxTravelM = 0.03f;
    float doublePinchMaxApartM = 0.04f;

    //! Apply DXR_GS_HANDS_PINCH_M=<metres> (pinch-enter distance; exit =
    //! 1.4x) and DXR_GS_HANDS_ORBIT_RAD_PER_M=<rad/m> when set. Desktop
    //! tuning aids for a given tracker / hand size; defaults otherwise.
    void applyEnvironment();
};

//! Two-threshold pinch state. `update` returns the new state.
class PinchDetector {
public:
    bool update(bool tracked, float tipDistanceM, float enterM, float exitM);
    bool pinched() const { return pinched_; }
    void reset() { pinched_ = false; }

private:
    bool pinched_ = false;
};

class HandGestureController {
public:
    HandGestureController() = default;
    explicit HandGestureController(const HandGestureConfig& cfg) : cfg_(cfg) {}

    const HandGestureConfig& config() const { return cfg_; }
    void setConfig(const HandGestureConfig& cfg) { cfg_ = cfg; }

    //! Feed one frame of hand samples; returns the rig delta for this frame.
    HandGestureDelta update(const HandGestureFrame& frame);

    //! Pinch state of hand `i` (0 = left, 1 = right) after the last update.
    bool pinched(int i) const { return pinch_[i & 1].pinched(); }
    //! Last measured thumb-index tip distance (metres); < 0 when untracked.
    float tipDistance(int i) const { return tipDist_[i & 1]; }

    //! Forget every anchor (e.g. when tracking is lost for a while).
    void reset();

private:
    HandGestureConfig cfg_;
    PinchDetector pinch_[2];
    float tipDist_[2] = {-1.f, -1.f};
    float stackedHold_[2] = {0.f, 0.f};   //!< peak-held stacked weight
    // Smoothed pinch point per hand, and whether it holds a value.
    float point_[2][3] = {{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f}};
    bool pointValid_[2] = {false, false};
    // Gesture anchors from the previous frame.
    bool prevOne_[2] = {false, false};
    float prevPoint_[2][3] = {{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f}};
    bool prevTwo_ = false;
    float prevMid_[3] = {0.f, 0.f, 0.f};
    float prevDist_ = 0.f;
    float prevAngle_ = 0.f;
    double prevTime_ = -1.0;
    // One-hand orbit of the previous frame (-1 none), for orbitEnd.
    int prevOrbitHand_ = -1;
    // Double-pinch state per hand.
    bool wasPinched_[2] = {false, false};
    bool swallow_[2] = {false, false};
    bool tapCandidate_[2] = {false, false};  //!< current pinch may be tap #1
    double onsetTime_[2] = {0.0, 0.0};
    float onsetPoint_[2][3] = {{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f}};
    double tapReleaseTime_[2] = {-1.0, -1.0};
    float tapPoint_[2][3] = {{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f}};
};

} // namespace gshands
