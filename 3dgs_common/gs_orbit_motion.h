// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Orbit motion: fling inertia after a deliberate throw, and the
 *         critically damped glide back on a reset. Pure C++ (no OpenXR, no
 *         Vulkan), unit-tested in gs_orbit_motion_test.cpp.
 *
 * Ported line for line from displayxr-demo-modelviewer's
 * model_common/orbit_motion (namespace and env prefix renamed:
 * DXR_GS_FLING, DXR_GS_FLING_TAU, ...). Design and the reasoning behind every
 * constant: that repo's docs/orbit-motion.md. The splat viewer uses the fling
 * (display rig, mouse + one-hand pinch); its reset glide is main.cpp's own,
 * since the reset also moves the framing's virtual display height.
 *
 * Usage, per leg:
 *  - a grab starts:   beginDrag(source, t, yaw, pitch)   (catches any coast/glide)
 *  - while it moves:  dragSample(t, yaw, pitch)          (the absolute angles the user drove)
 *  - it ends:         endDrag(t, yaw, pitch)             (flings if it was a throw)
 *                     or cancelDrag()                    (tracking lost: never flings)
 *  - a reset:         startReset(current, target)
 *  - every frame:     step(dt, pose) -> true while it moved the pose
 *
 * Not thread-safe: the caller serialises (the legs already hold their input
 * lock around both the input handlers and the frame update).
 */
#pragma once

namespace gsorbit {

enum class OrbitSource { Mouse = 0, Touch = 1, Hand = 2 };

struct OrbitSourceTuning {
    float windowS;      //!< least-squares window for the release speed
    float trailSkipS;   //!< ignore this much before the release (hand: finger opening)
    float minSpeed;     //!< rad/s the release must reach to count as a throw
};

struct OrbitMotionConfig {
    bool flingEnabled = true;       //!< master switch
    bool flingMouse = true;         //!< mouse throws (desktop)
    float tauS = 0.7f;              //!< coast viscous time constant
    float frictionRadS2 = 0.4f;     //!< coast constant friction (finite stop)
    float maxSpeed = 6.2831853f;    //!< coast speed cap, rad/s (1 turn/s)
    float stopSpeed = 0.03f;        //!< coast ends below this, rad/s
    float keepRatio = 0.5f;         //!< release speed must be >= this x the recent peak
    float peakWindowS = 0.3f;       //!< how far back the peak is looked for
    float minTravelRad = 0.06f;     //!< a drag shorter than this never flings
    float minSpanS = 0.03f;         //!< the speed fit needs at least this much time
    float axisLockTan = 0.364f;     //!< tan(20 deg): a minor axis below this is zeroed
    float pitchBrakeZoneRad = 0.25f;//!< pitch eases into its limit over this distance
    float minSpeedScale = 1.0f;     //!< multiplies every source's minSpeed
    float resetOmega = 8.0f;        //!< reset spring stiffness, rad/s
    OrbitSourceTuning source[3] = {
        {0.08f, 0.00f, 3.0f},       // mouse
        {0.08f, 0.00f, 2.0f},       // touch
        {0.10f, 0.05f, 2.0f},       // hand
    };

    //! Override from DXR_GS_* environment variables (desktop).
    void applyEnvironment();
    //! Override through a lookup: `get(key, &value)` returns true when `key`
    //! (e.g. "FLING_TAU", the name after DXR_GS_) is set. Android
    //! maps it to debug.dxr.mv.<lower-case key> system properties.
    void applyLookup(bool (*get)(const char* key, float* value));
};

//! The pitch an orbit may take, radians. Negative looks down on the pivot from above,
//! positive looks up at it from below, 0 is level with it.
struct PitchRange {
    float min = -1.4f, max = 1.4f;
    float clamp(float pitch) const { return pitch < min ? min : (pitch > max ? max : pitch); }
};

//! `limitRad`: how far up and down the leg goes. A scene that stands on a ground is not
//! seen from below: it stops level with the pivot. The opening view wins: when it lies
//! outside, the range reaches as far as that view and no further.
inline PitchRange OrbitPitchRange(float limitRad, bool ground, float openPitch) {
    PitchRange r;
    r.min = openPitch < -limitRad ? openPitch : -limitRad;
    r.max = ground ? 0.f : limitRad;
    if (openPitch > r.max) r.max = openPitch;
    return r;
}

//! The orbit channels a reset glides. Coasting moves only yaw and pitch.
struct OrbitPose {
    float yaw = 0.f;
    float pitch = 0.f;
    float roll = 0.f;
    float zoom = 1.f;               //!< multiplicative; glided in log space
    float pos[3] = {0.f, 0.f, 0.f}; //!< orbit pivot
};

//! Why the last release did or did not fling (for logs and tests).
struct FlingVerdict {
    bool fling = false;
    float speed = 0.f;              //!< release speed (rad/s, before the cap)
    float peak = 0.f;               //!< recent peak speed
    float travel = 0.f;             //!< drag path length, rad
    const char* reason = "none";
};

class OrbitMotion {
public:
    OrbitMotion() = default;
    explicit OrbitMotion(const OrbitMotionConfig& cfg) : cfg_(cfg) {}

    const OrbitMotionConfig& config() const { return cfg_; }
    void setConfig(const OrbitMotionConfig& cfg) { cfg_ = cfg; }

    //! Symmetric pitch clamp the leg applies (coast eases into it). 0 = no
    //! clamp: a fling tumbles through the poles and a reset takes the short
    //! way back.
    void setPitchLimit(float limitRad) {
        pitchLimited_ = limitRad > 0.f;
        pitch_ = {-limitRad, limitRad};
    }
    //! The same with its own end each way (OrbitPitchRange).
    void setPitchRange(const PitchRange& r) {
        pitchLimited_ = true;
        pitch_ = r;
    }

    void beginDrag(OrbitSource src, double t, float yaw, float pitch);
    void dragSample(double t, float yaw, float pitch);
    //! Returns true when the release was a throw and a coast started.
    bool endDrag(double t, float yaw, float pitch);
    void cancelDrag() { dragging_ = false; dragSuppressed_ = false; }

    //! Kill any coast and glide (a programmatic pose change, a model load).
    void stop();

    //! Glide from `current` to `target`. Inherits the coast velocity.
    void startReset(const OrbitPose& current, const OrbitPose& target);

    //! Advance by dt seconds. Writes the channels it drives into `pose` and
    //! returns true while a coast or a glide is in flight (including the frame
    //! it lands).
    bool step(float dt, OrbitPose& pose);

    bool dragging() const { return dragging_; }
    OrbitSource dragSource() const { return src_; }
    bool coasting() const { return coasting_; }
    bool resetting() const { return resetting_; }
    bool active() const { return coasting_ || resetting_; }
    //! A drag that was already in flight when the reset began is ignored
    //! (beginDrag is a no-op) until it ends, so holding the mouse or a pinch
    //! through a Space press cannot cancel the glide. A NEW grab still does.
    bool inputSuppressed() const { return dragSuppressed_ && resetting_; }
    const FlingVerdict& lastVerdict() const { return verdict_; }
    //! Current coast velocity (rad/s); zero when not coasting.
    float coastYawRate() const { return coasting_ ? vel_[0] : 0.f; }
    float coastPitchRate() const { return coasting_ ? vel_[1] : 0.f; }

private:
    struct Sample { double t; float yaw, pitch; };
    static constexpr int kMaxSamples = 256;  // >= 0.5 s at the 2 ms decimation

    bool fitSpeed(double t0, double t1, float out[2], int* count) const;
    bool fitEndVelocity(double t0, double t1, float out[2]) const;
    FlingVerdict evaluate(double tRelease, float vel[2]) const;

    OrbitMotionConfig cfg_;
    bool pitchLimited_ = true;
    PitchRange pitch_;

    // Drag history (ring buffer, oldest first via head_).
    Sample samples_[kMaxSamples];
    int head_ = 0, count_ = 0;
    bool dragging_ = false;
    bool dragSuppressed_ = false;
    OrbitSource src_ = OrbitSource::Mouse;
    float travel_ = 0.f;
    float lastYaw_ = 0.f, lastPitch_ = 0.f;

    // Coast.
    bool coasting_ = false;
    float vel_[2] = {0.f, 0.f};

    // Reset glide: per channel error-to-target + velocity, 7 channels:
    // yaw, pitch, roll, log zoom, pos xyz. Target held so the landing is exact.
    static constexpr int kCh = 7;
    bool resetting_ = false;
    float target_[kCh] = {};
    float err_[kCh] = {};
    float err0_[kCh] = {};
    float rvel_[kCh] = {};
    float resetT_ = 0.f;
    float targetZoom_ = 1.f;   //!< the landing writes this, not exp(log(zoom))

    FlingVerdict verdict_;
};

} // namespace gsorbit
