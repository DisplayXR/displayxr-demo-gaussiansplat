// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for gs_load_wait.h: the fade, the ring's phase, and when the old
 *         scene is hidden. No GPU, no OpenXR. Exit code 0 = all passed.
 */

#include "gs_load_wait.h"

#include <cmath>
#include <cstddef>
#include <cstdio>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                               \
        }                                                               \
    } while (0)
#define CHECK_NEAR(a, b, tol) CHECK(std::fabs((double)(a) - (double)(b)) <= (tol))

int Brightest(double t) {
    int best = 0;
    for (int i = 1; i < kGsLoadDots; ++i)
        if (GsLoadDotAlpha(i, kGsLoadDots, t) > GsLoadDotAlpha(best, kGsLoadDots, t)) best = i;
    return best;
}

void TestFade() {
    CHECK(GsLoadFade(-1.0) == 0.0f && GsLoadFade(0.0) == 0.0f);
    CHECK_NEAR(GsLoadFade(kGsLoadFadeSeconds * 0.5), 0.5, 1e-4);
    CHECK(GsLoadFade(kGsLoadFadeSeconds) == 1.0f && GsLoadFade(1000.0) == 1.0f);
    CHECK(GsLoadFade(0.02) < 0.05f);  // a load of a frame or two shows next to nothing
}

void TestRing() {
    // The head visits the dots in order, one turn per period, and the picture repeats.
    for (int i = 0; i < kGsLoadDots; ++i) {
        CHECK(Brightest(kGsLoadTurnSeconds * i / kGsLoadDots + 1e-6) == i);
        CHECK_NEAR(GsLoadDotAlpha(i, kGsLoadDots, 0.37),
                   GsLoadDotAlpha(i, kGsLoadDots, 0.37 + 5 * kGsLoadTurnSeconds), 1e-4);
    }
    // Opacities in range, using it, and no dot pops.
    float jump = 0.0f, low = 1.0f, high = 0.0f;
    const double dt = 1e-4;
    for (double t = 0.0; t < 2.0 * kGsLoadTurnSeconds; t += dt) {
        for (int i = 0; i < kGsLoadDots; ++i) {
            const float a = GsLoadDotAlpha(i, kGsLoadDots, t);
            low = std::fmin(low, a);
            high = std::fmax(high, a);
            jump = std::fmax(jump, std::fabs(a - GsLoadDotAlpha(i, kGsLoadDots, t + dt)));
        }
    }
    CHECK(low >= 0.0f && low < 0.25f);
    CHECK(high > 0.99f && high <= 1.0f);
    CHECK(jump < 0.01f);
    // The clock is a steady clock's seconds since boot: large values must still turn.
    const double weeks = 4.0e6 * kGsLoadTurnSeconds;
    CHECK(Brightest(weeks + 0.55 * kGsLoadTurnSeconds) != Brightest(weeks));
    // Reduced motion: the ring stands still.
    for (int i = 0; i < kGsLoadDots; ++i)
        CHECK(GsLoadDotAlpha(i, kGsLoadDots, 0.1 * i, true) == GsLoadDotAlpha(0, kGsLoadDots, 0.0, true));
}

void TestWait() {
    GsLoadWait w;
    CHECK(!w.Active() && !w.HidesScene() && w.Alpha(5.0) == 0.0f);  // idle
    w.Begin(10.0);
    CHECK(w.Active() && !w.HidesScene() && w.Alpha(11.0) == 0.0f);  // no HUD known yet: the old scene stays
    w.End();

    w.SetCanShow(true);
    CHECK(!w.HidesScene());  // a HUD alone hides nothing
    w.Begin(20.0);
    CHECK(w.HidesScene() && w.Alpha(20.0) == 0.0f);  // hidden at once, the ring not yet seen
    CHECK(w.Alpha(20.0 + kGsLoadFadeSeconds) == 1.0f);
    w.Begin(21.0);
    CHECK(w.HidesScene() && w.Alpha(21.0) == 1.0f);  // a second load goes on with the same wait
    w.SetCanShow(false);
    CHECK(!w.HidesScene() && w.Alpha(21.5) == 0.0f);  // see-through turned on meanwhile: the old scene is back
    w.SetCanShow(true);
    CHECK(w.HidesScene() && w.Alpha(21.5) == 1.0f);  // ... and off again
    w.End();
    CHECK(!w.Active() && !w.HidesScene() && w.Alpha(22.0) == 0.0f);  // landed, failed or cancelled
    w.Begin(30.0);
    CHECK(w.Alpha(30.0) == 0.0f);  // the next load fades in afresh
}

void TestShowScope() {
    struct Renderer {
        bool hidden = false;
        bool revealing = true;
        bool sceneHidden() const { return hidden; }
        void setSceneHidden(bool h) { hidden = h; }
        void setReveal(std::nullptr_t) { revealing = false; }
    } r;
    for (bool before : {true, false}) {
        r.hidden = before;
        r.revealing = true;
        {
            const GsShowSceneScope<Renderer> show(r);
            CHECK(!r.hidden && !r.revealing);  // the picture has its scene, assembled
        }
        CHECK(r.hidden == before);
    }
}

}  // namespace

int main() {
    TestFade();
    TestRing();
    TestWait();
    TestShowScope();
    if (g_failures) {
        std::printf("gs_load_wait_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gs_load_wait_test: all passed\n");
    return 0;
}
