// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Automatic render scale: lowers the scale each view renders at until the
 *         frames arrive in time (then caps the splat size), and carefully tries to raise it again.
 *
 * Fed once per rendered frame with the time, the display period and, when known,
 * the GPU time of one view. The answer, scale(), is a multiple of 0.05 in [0.5, 1].
 *
 * Measuring. The mean frame interval over a window of 30 frames (or half a second,
 * at least 6 frames, on a slow device), against the display period:
 *   up to 1.06x  on target        above 1.12x  missing frames
 * A single frame above 4x the period is a hitch, not a measurement: it is dropped.
 *
 * Lowering. Two missing windows in a row lower the scale. The cost is taken as
 * proportional to scale squared, so a large miss takes a large step.
 *
 * The cap. Where a few very large splats are the cost, fewer pixels are not enough.
 * Two more missing windows AT the floor turn on capped(): the caller then limits how
 * large one splat may be drawn (kSplatCap). It is one more step below the floor scale,
 * so it is only ever on there, and the first raise from it is "cap off, same scale",
 * a trial like every other.
 *
 * Raising. Vsync hides how much time is left over, so a raise is a trial. After
 * `wait` seconds on target (4 at first) the scale goes one step up; if frames are
 * then missed, it goes back at once and `wait` doubles, up to 60 s. A raise that
 * holds halves it again. While nothing has failed yet a step is 0.10, else 0.05.
 * A GPU time that says the higher scale cannot fit (both views above 70% of the
 * period) puts the trial off, but only by 60 s: a GPU that is not busy lowers its
 * clock, and then its times read longer than they would be.
 *
 * A new scene (reset()) KEEPS the scale and starts the wait over. Going back to 1
 * would show a slower GPU's user a sharp, stuttering second at every scene; from
 * the kept scale a lighter scene climbs in a few small steps instead.
 *
 * Pure C++ (no Vulkan, no platform): gs_adaptive_scale_test simulates devices.
 */
#pragma once

class GsAdaptiveScale {
public:
    struct Frame {
        double nowS = 0.0;       //!< monotonic time, seconds
        double periodMs = 0.0;   //!< the display period; <= 0 = unknown (ignored)
        double gpuViewMs = 0.0;  //!< GPU time of ONE view; <= 0 = unknown
        float gpuScale = 0.0f;   //!< the scale that GPU time was measured at
    };

    //! The cap that goes with capped(): a splat's radius, as a fraction of the view height.
    static constexpr float kSplatCap = 0.10f;

    //! Once per rendered frame. True when scale() or capped() changed.
    bool frame(const Frame& f);

    //! Ignore everything until `nowS + forS`. Call it every frame while something
    //! other than the splats decides the frame rate (a load, a covered scene), and
    //! once after a resume. What was learned so far is kept.
    void pause(double nowS, double forS = 1.0);

    //! A new scene: keep the scale, measure afresh, try to raise soon.
    void reset();

    //! Start from a remembered state (then as reset()). A scale out of range is clamped.
    void restore(float scale, bool capped);

    //! False: never cap (the user fixed the cap by hand). Default true.
    void allowCap(bool on);

    float scale() const { return scaleOf(idx_); }
    bool capped() const { return idx_ == kCapIdx; }
    //! The last raise is still being tried out: not a state worth remembering.
    bool onTrial() const { return trial_; }
    //! The scale before the last change, and the mean interval that caused it.
    float previousScale() const { return scaleOf(prevIdx_); }
    double intervalMs() const { return intervalMs_; }

private:
    static constexpr int kStepsPerUnit = 20;  // steps of 0.05
    static constexpr int kMaxIdx = 20;        // 1.0
    static constexpr int kFloorIdx = 10;      // 0.5
    static constexpr int kCapIdx = 9;         // 0.5 and the cap
    static constexpr double kMinWaitS = 4.0;
    static constexpr double kMaxWaitS = 60.0;

    static float scaleOf(int idx) { return (float)(idx < kFloorIdx ? kFloorIdx : idx) / kStepsPerUnit; }
    bool evaluate(double ratio, double seconds, const Frame& f);
    bool raise(const Frame& f);
    void raiseFailed();
    bool moveTo(int idx);
    void clearWindow();

    bool capAllowed_ = true;
    int idx_ = kMaxIdx;
    int prevIdx_ = kMaxIdx;
    double intervalMs_ = 0.0;

    // The open window
    double lastS_ = -1.0;
    double pausedUntilS_ = -1.0;
    double sumMs_ = 0.0;
    int frames_ = 0;
    int settle_ = 0;           // frames still in flight at the previous scale
    bool lastWasLong_ = false;

    // Between windows
    int badWindows_ = 0;       // in a row
    double stableS_ = 0.0;     // time on target at this scale

    // Raising
    double waitS_ = kMinWaitS;
    bool coarse_ = true;       // nothing has failed: raise by 0.10
    bool trial_ = false;       // the last raise is still on probation
    double trialS_ = 0.0;
    int trialFrom_ = kMaxIdx;
    bool raised_ = false;      // this scale was reached by a raise...
    double sinceRaiseS_ = 0.0; // ...this long ago
};
