// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The wait while a scene the user opened loads: when the old scene is
 *         hidden, and how the wait animation looks at a given time.
 *
 * GsLoadQueue owns a GsLoadWait and drives it; the viewer HUD (browser/browser_hud.cpp)
 * draws the ring from GsLoadDotAlpha(). Everything is a function of wall-clock seconds,
 * never of a frame count: the frame rate can be low while a scene loads. The same rules
 * and numbers as the Model Viewer's load_wait.h.
 *
 * Header-only and free of Vulkan and OpenXR; unit test: gs_load_wait_test.cpp.
 */
#pragma once

#include <algorithm>
#include <cmath>

constexpr double kGsLoadFadeSeconds = 0.25;  //!< the animation fades in: a fast load shows none of it
constexpr double kGsLoadTurnSeconds = 1.2;   //!< one turn of the ring
constexpr int kGsLoadDots = 8;

//! The animation's opacity `seconds` after the load began: 0 at the start, 1 from
//! kGsLoadFadeSeconds on, eased at both ends.
inline float GsLoadFade(double seconds) {
    const float t = (float)std::clamp(seconds / kGsLoadFadeSeconds, 0.0, 1.0);
    return t * t * (3.0f - 2.0f * t);
}

//! The opacity of dot `i` of `count` at `seconds` on any steady clock. A bright head
//! runs round the ring once per kGsLoadTurnSeconds with a tail fading out behind it; the
//! dot just ahead of the head comes up smoothly, so nothing pops at any frame rate.
//! `still` (the platform asks for reduced motion): every dot the same, no turning.
inline float GsLoadDotAlpha(int i, int count, double seconds, bool still = false) {
    constexpr float kLow = 0.2f;
    if (still || count <= 0) return 0.7f;
    const double turn = seconds / kGsLoadTurnSeconds;
    // How far the head is past this dot, in turns, 0..1.
    double behind = turn - std::floor(turn) - (double)i / count;
    behind -= std::floor(behind);
    const float tail = (float)((1.0 - behind) * (1.0 - behind));
    const float lead = (float)((behind - 1.0) * count + 1.0);  // over the last step before the head
    // fmax, not std::max: <windows.h> makes `max` a macro in the Windows leg.
    return kLow + (1.0f - kLow) * std::clamp(std::fmax(tail, lead), 0.0f, 1.0f);
}

//! Whether a wait is on, since when, and whether the old scene is hidden for it.
class GsLoadWait {
public:
    //! A scene load began. A load that replaces one still in flight goes on with the
    //! same wait, so the animation does not fade out and in again between the two.
    void Begin(double now) {
        if (!active_) since_ = now;
        active_ = true;
    }
    //! The load landed, failed or was cancelled.
    void End() { active_ = false; }
    //! Whether the HUD can draw the animation. While it cannot (a see-through window,
    //! no HUD at all) the old scene stays: hiding it would leave the window empty with
    //! nothing to say why. False until the leg says otherwise.
    void SetCanShow(bool can) { canShow_ = can; }

    bool Active() const { return active_; }
    bool HidesScene() const { return active_ && canShow_; }
    //! The animation's opacity now; 0 = draw nothing.
    float Alpha(double now) const { return HidesScene() ? GsLoadFade(now - since_) : 0.0f; }

private:
    bool active_ = false;
    bool canShow_ = false;
    double since_ = 0.0;
};

//! Draws a renderer's scene for the length of a scope although it is hidden, and whole
//! although it is still assembling: around an offscreen picture of it (gs_thumbnail.h).
//! The reveal is not put back: GsLoadQueue::UpdateReveal sets it before each frame's views.
template <class R>
class GsShowSceneScope {
public:
    explicit GsShowSceneScope(R& renderer) : renderer_(renderer), was_(renderer.sceneHidden()) {
        renderer_.setSceneHidden(false);
        renderer_.setReveal(nullptr);
    }
    ~GsShowSceneScope() { renderer_.setSceneHidden(was_); }
    GsShowSceneScope(const GsShowSceneScope&) = delete;
    GsShowSceneScope& operator=(const GsShowSceneScope&) = delete;

private:
    R& renderer_;
    const bool was_;
};
