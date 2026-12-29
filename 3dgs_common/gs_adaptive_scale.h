// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Automatic render scale for splats: displayxr-common's dxr::AutoRenderScale with
 *         this viewer's settings, the splat cap as its extra step.
 *
 * The rules (measuring, lowering, raising, what to remember, the time after a load) are in
 * displayxr-common's common/auto_render_scale.h. Fed once per rendered frame; scale() is a
 * multiple of 0.05 in [0.5, 1]. It runs in the shared class's default mode, which lowers and
 * raises exactly as this viewer's own controller did up to v1.34.0; the experimental judging
 * of whether lowering pays (Config::judgeLowering) stays off.
 *
 * The cap. Where a few very large splats are the cost, fewer pixels are not enough. Two
 * more missing windows AT the floor turn on capped(): the caller then limits how large one
 * splat may be drawn (kSplatCap). The first raise from there is "cap off, same scale".
 *
 * Pure C++ (no Vulkan, no platform): gs_adaptive_scale_test simulates devices.
 */
#pragma once

#include "auto_render_scale.h"  // displayxr-common

class GsAdaptiveScale {
public:
    using Frame = dxr::AutoRenderScale::Frame;

    //! The cap that goes with capped(): a splat's radius, as a fraction of the view height.
    static constexpr float kSplatCap = 0.10f;

    //! Once per rendered frame. True when it changed scale() or capped(); lastChange() says why.
    //! `apply`, if given: the caller has to put scale() and capped() in force. That is every
    //! change, and also the first frame after the start or a restore(), which changes nothing.
    bool frame(const Frame& f, bool* apply = nullptr)
    {
        const float scaleBefore = scale();
        const bool capBefore = capped();
        const bool report = ctl_.frame(f);
        if (apply) *apply = report;
        return scale() != scaleBefore || capped() != capBefore;
    }

    //! Ignore everything until `nowS + forS`. Call it every frame while something
    //! other than the splats decides the frame rate (a load, a covered scene), and
    //! once after a resume. What was learned so far is kept.
    void pause(double nowS, double forS = 1.0) { ctl_.pause(nowS, forS); }

    //! Keep the scale, measure afresh, try to raise soon.
    void reset() { ctl_.reset(); }

    //! A new scene was swapped in. It is not whole yet (its reveal, the Library over it):
    //! pause() until it is, then call sceneShown().
    void sceneLanded() { landed_ = true; }
    //! The scene is drawn whole in this frame. The first call after sceneLanded() is
    //! dxr::AutoRenderScale::loaded(): a reset(), and the time after a load starts.
    void sceneShown(double nowS)
    {
        if (landed_) ctl_.loaded(nowS);
        landed_ = false;
    }

    //! Start from a remembered state (then as reset()). A scale out of range is clamped.
    void restore(float scale, bool capped)
    {
        ctl_.restore(scale, capped, /*ageSeconds=*/0.0);  // viewer.txt has no age: never too old
        storedScale_ = ctl_.scale();
        storedCap_ = ctl_.extraStep();
    }
    //! True when there is a new state to remember, once for each: one that has held, never
    //! a passing one (dxr::AutoRenderScale::stateToSave()). When a stored state no longer
    //! holds there is nothing to save, and what is stored stays.
    bool takeStateToSave(float& scale, bool& capped)
    {
        const dxr::AutoRenderScale::SavedState s = ctl_.stateToSave();
        if (!s.held || (s.scale == storedScale_ && s.extraStep == storedCap_)) return false;
        scale = storedScale_ = s.scale;
        capped = storedCap_ = s.extraStep;
        return true;
    }

    //! False: never cap (the user fixed the cap by hand). Default true.
    void allowCap(bool on) { ctl_.allowExtraStep(on); }

    float scale() const { return ctl_.scale(); }
    bool capped() const { return ctl_.extraStep(); }
    //! The last change: the scale before it, and why.
    const dxr::AutoRenderScale::Change& lastChange() const { return ctl_.lastChange(); }
    //! The mean frame interval of the last full window.
    double intervalMs() const { return ctl_.intervalMs(); }

private:
    static dxr::AutoRenderScaleConfig config()
    {
        dxr::AutoRenderScaleConfig c;
        c.floor = 0.5;
        c.extraStep = true;         // the cap...
        c.extraStepFirst = false;   // ...below the floor scale
        c.targetRatio = 1.12;
        c.minWaitS = 4.0;
        c.maxWaitS = 60.0;
        c.minPeriodMs = 0.0;        // the display's own period is the target, also above 60 Hz
        return c;
    }

    dxr::AutoRenderScale ctl_{config()};
    bool landed_ = false;
    float storedScale_ = 1.0f;  // what the settings file says
    bool storedCap_ = false;
};
