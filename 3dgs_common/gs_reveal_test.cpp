// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for gs_reveal.h: when the reveal runs, the frame it is taken in, and
 *         where the dots are. No GPU, no OpenXR. Exit code 0 = all passed.
 */

#include "gs_reveal.h"

#include <cmath>
#include <cstdio>
#include <cstring>

using gsreveal::V3;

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

// A view from (x, y, z), turned by `yaw` about +Y, with the frustum edges at depth 1.
struct Eye {
    float view[16], proj[16];
    Eye(float x, float y, float z, float yaw, float l, float r, float d, float u) {
        const float c = std::cos(yaw), s = std::sin(yaw);
        const float R[9] = {c, 0, s, 0, 1, 0, -s, 0, c};  // rows: right, up, back
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) view[j * 4 + i] = R[i * 3 + j];
            view[12 + i] = -(R[i * 3] * x + R[i * 3 + 1] * y + R[i * 3 + 2] * z);
            view[i * 4 + 3] = 0;
        }
        view[15] = 1;
        std::memset(proj, 0, sizeof(proj));
        proj[0] = 2 / (r - l); proj[5] = 2 / (u - d);
        proj[8] = (r + l) / (r - l); proj[9] = (u + d) / (u - d);
        proj[10] = proj[11] = -1; proj[14] = -0.1f;
    }
};

// Two eyes 6 cm apart, 2 m from a canvas 1.6 m x 0.9 m around the origin: off-axis frusta.
struct Pair {
    Eye a{-0.03f, 0, 2, 0, -0.385f, 0.415f, -0.225f, 0.225f};
    Eye b{0.03f, 0, 2, 0, -0.415f, 0.385f, -0.225f, 0.225f};
    GsRevealView v[2] = {{a.view, a.proj}, {b.view, b.proj}};
};

void TestStart() {
    Pair p;
    GsRevealBlock b;
    float sep = 0;
    CHECK(gsreveal::Start(p.v, 2, GsRevealFocus::At(0, 0, 0), b, sep));
    CHECK_NEAR(b.eye[0], 0, 1e-6); CHECK_NEAR(b.eye[2], 2, 1e-6);
    CHECK_NEAR(b.fwd[2], -1, 1e-6); CHECK_NEAR(b.right[0], 1, 1e-6); CHECK_NEAR(b.up[1], 1, 1e-6);
    CHECK_NEAR(b.tanX, 0.4, 1e-5);
    CHECK_NEAR(b.rmax, std::hypot(0.4, 0.225), 1e-5);
    CHECK_NEAR(sep, 0.06, 1e-5);
    CHECK_NEAR(b.capK, 0.004 * 0.8 / 0.06, 1e-5);
    CHECK_NEAR(b.dotK, 0.0007 * 0.8, 1e-8);

    // Straight ahead is the middle of the canvas, also for a viewer off to the side.
    Eye side(0.5f, 0, 2, 0, -0.65f, 0.15f, -0.225f, 0.225f);
    const GsRevealView one = {side.view, side.proj};
    CHECK(gsreveal::Start(&one, 1, GsRevealFocus::Ahead(2.0f), b, sep));
    CHECK_NEAR(b.focus[0], 0, 1e-5); CHECK_NEAR(b.focus[2], 0, 1e-5);
    CHECK_NEAR(b.focusInView[0], -0.25, 1e-5);
    CHECK_NEAR(b.rmax, std::hypot(0.4, 0.225), 1e-5);
    CHECK_NEAR(sep, 2.0 * 0.064 / 1.7, 1e-5);  // one view: the nominal pair

    // A turned view.
    Eye turned(1, 2, 3, 0.7f, -0.4f, 0.4f, -0.3f, 0.3f);
    const GsRevealView t = {turned.view, turned.proj};
    CHECK(gsreveal::Start(&t, 1, GsRevealFocus::Ahead(1.0f), b, sep));
    CHECK_NEAR(b.eye[0], 1, 1e-5); CHECK_NEAR(b.eye[1], 2, 1e-5); CHECK_NEAR(b.eye[2], 3, 1e-5);
    CHECK_NEAR(gsreveal::Dot(gsreveal::Load(b.fwd), gsreveal::Load(b.right)), 0, 1e-6);
    // right x up = back
    CHECK_NEAR(gsreveal::Dot(gsreveal::Cross(gsreveal::Load(b.right), gsreveal::Load(b.up)), gsreveal::Load(b.fwd)), -1, 1e-5);

    CHECK(!gsreveal::Start(p.v, 0, GsRevealFocus::At(0, 0, 0), b, sep));
    float zero[16] = {};
    const GsRevealView bad = {zero, zero};
    CHECK(!gsreveal::Start(&bad, 1, GsRevealFocus::At(0, 0, 0), b, sep));
}

void TestTiming() {
    Pair p;
    const GsRevealFocus f = GsRevealFocus::At(0, 0, 0);
    GsReveal r;
    CHECK(!r.Active() && !r.Update(1.0, p.v, 2, f, true, false));
    r.Arm();
    CHECK(r.Active());
    CHECK(!r.Update(2.0, p.v, 2, f, false, false) && r.Active());  // not on screen yet: waits
    const GsRevealBlock* b = r.Update(9.0, p.v, 2, f, true, false);
    CHECK(b && b->amount == 0.0f && b->time == 0.0f);  // starts on the frame that shows it
    b = r.Update(9.0 + 1.3, p.v, 2, f, true, false);
    CHECK(b && std::fabs(b->amount - 0.5f) < 1e-5f && std::fabs(b->time - 1.3f) < 1e-5f);
    // The viewer moves: the frame does not.
    const GsRevealBlock before = *b;
    Eye moved(0.4f, 0.1f, 1.5f, 0.3f, -0.4f, 0.4f, -0.2f, 0.2f);
    const GsRevealView m = {moved.view, moved.proj};
    b = r.Update(9.0 + 1.3, &m, 1, GsRevealFocus::At(5, 5, 5), true, false);
    CHECK(b && std::memcmp(b, &before, sizeof(before)) == 0);
    // Covered while it plays: the clock goes on.
    b = r.Update(9.0 + 2.0, p.v, 2, f, false, false);
    CHECK(b && b->amount > 0.7f);
    CHECK(!r.Update(9.0 + kGsRevealSeconds + 1e-3, p.v, 2, f, true, false) && !r.Active());
    CHECK(!r.Update(9.0, p.v, 2, f, true, false));  // over is over

    r.Arm();
    CHECK(r.Update(20.0, p.v, 2, f, true, false) && r.Update(21.0, p.v, 2, f, true, false));
    r.Arm();  // another scene landed: from the start again
    b = r.Update(21.5, p.v, 2, f, true, false);
    CHECK(b && b->amount == 0.0f);
    r.Cancel();
    CHECK(!r.Active() && !r.Update(21.6, p.v, 2, f, true, false));

    r.Arm();  // reduced motion
    CHECK(!r.Update(30.0, p.v, 2, f, true, true) && !r.Active());

    // 3D eases in after the start: the comfort limit follows the eyes apart, never back.
    r.Arm();
    Eye e(0, 0, 2, 0, -0.4f, 0.4f, -0.225f, 0.225f);
    const GsRevealView flat[2] = {{e.view, e.proj}, {e.view, e.proj}};
    b = r.Update(40.0, flat, 2, f, true, false);
    CHECK(b != nullptr);
    const float nominal = b->capK;
    CHECK_NEAR(nominal, 0.004 * 0.8 / (2.0 * 0.064 / 1.7), 1e-5);
    Eye wl(-0.1f, 0, 2, 0, -0.35f, 0.45f, -0.225f, 0.225f), wr(0.1f, 0, 2, 0, -0.45f, 0.35f, -0.225f, 0.225f);
    const GsRevealView wide[2] = {{wl.view, wl.proj}, {wr.view, wr.proj}};
    b = r.Update(40.5, wide, 2, f, true, false);
    CHECK(b && std::fabs(b->capK - 0.004f * 0.8f / 0.2f) < 1e-5f);
    b = r.Update(41.0, flat, 2, f, true, false);
    CHECK(b && std::fabs(b->capK - 0.004f * 0.8f / 0.2f) < 1e-5f);
}

void TestPath() {
    Pair p;
    GsRevealBlock b;
    float sep = 0;
    CHECK(gsreveal::Start(p.v, 2, GsRevealFocus::At(0, 0, 0), b, sep));
    const float tolerance = 1e-5f;
    int home0 = 0, moved0 = 0, innerHome = 0, inner = 0, outerHome = 0, outer = 0;
    for (int i = 0; i < 4000; i++) {
        const float x = (float)(i % 20) * 0.08f - 0.76f;
        const float y = (float)(i / 20 % 20) * 0.045f - 0.43f;
        const float z = (float)(i / 400) * 0.1f - 0.5f;
        const V3 c = {x + 0.0013f * (float)(i % 7), y, z};
        float last = -1.0f;
        for (float amount : {0.0f, 0.25f, 0.5f, 0.75f, 0.999f, 1.0f}) {
            b.amount = amount;
            b.time = amount * (float)kGsRevealSeconds;
            const V3 q = gsreveal::Center(b, c);
            const float lp = gsreveal::Local(b, c);
            CHECK(std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z));
            CHECK(lp >= last);
            last = lp;
            if (lp >= 1.0f || amount >= 1.0f) CHECK(q.x == c.x && q.y == c.y && q.z == c.z);
            // Never nearer than the comfort limit: at most maxDisparity more than at home.
            const float dh = gsreveal::DepthOf(b, c), d = gsreveal::DepthOf(b, q);
            const float extra = sep * (1.0f / d - 1.0f / dh) / (2.0f * b.tanX);
            CHECK(extra <= kGsRevealMaxDisparity + tolerance);
            if (amount == 0.0f) {
                CHECK(lp == 0.0f);
                (gsreveal::Length(q - c) > 0.01f ? moved0 : home0)++;
            }
            if (amount == 0.5f) {
                const float k = std::hypot(c.x / dh, c.y / dh) / b.rmax;
                if (k < 0.3f) { inner++; innerHome += lp > 0.8f; }
                if (k > 0.8f) { outer++; outerHome += lp > 0.8f; }
            }
        }
        CHECK(last == 1.0f);
    }
    CHECK(moved0 > 50 * home0);  // a swarm at the start
    // From the focus outward.
    CHECK(inner > 100 && outer > 100);
    CHECK((float)innerHome / (float)inner > 0.5f && (float)outerHome / (float)outer < 0.05f);

    // The random numbers are the shader's: fract / hash stay in [0, 1).
    for (int i = -50; i < 50; i++) {
        const float h = gsreveal::Random({0.37f * (float)i, 1.1f, -0.2f * (float)i}, 3);
        const float n = gsreveal::Noise({0.37f * (float)i, 1.1f, -0.2f * (float)i});
        CHECK(h >= 0.0f && h <= 1.0f && n >= 0.0f && n <= 1.0f);
    }
}

}  // namespace

int main() {
    TestStart();
    TestTiming();
    TestPath();
    if (g_failures) {
        std::printf("gs_reveal_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gs_reveal_test: all passed\n");
    return 0;
}
