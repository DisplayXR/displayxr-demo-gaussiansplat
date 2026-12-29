// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Roaming (gs_roam.h) on a synthetic square with walls, a step, a wall too high
 *         to step on and a hole. With scene files as arguments it prints what the grid
 *         and the spot look like for each, and writes a map (PGM) beside --map=<prefix>.
 */
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gs_comfort.h"
#include "gs_roam.h"
#include "gs_scene_fit.h"
#include "gs_scene_loader.h"
#include "gs_scene_prepare.h"

namespace {

int g_failed = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); g_failed++; } } while (0)

//! A box face of gaussians: `n` is the axis it faces.
void Plate(std::vector<GsVertex>& out, int n, float at, float a0, float a1, float b0, float b1, float s = 0.1f) {
    const int u = (n + 1) % 3, w = (n + 2) % 3;
    for (float a = a0; a < a1; a += s) {
        for (float b = b0; b < b1; b += s) {
            GsVertex v;
            std::memset(&v, 0, sizeof(v));
            v.position[n] = at; v.position[u] = a; v.position[w] = b; v.position[3] = 1.0f;
            v.scale_opacity[n] = 0.05f * s; v.scale_opacity[u] = v.scale_opacity[w] = 0.7f * s;
            v.scale_opacity[3] = 0.95f;
            v.rotation[0] = 1.0f;
            out.push_back(v);
        }
    }
}

GsFitBounds Box(float x, float y, float z, float ex, float ey, float ez) {
    GsFitBounds b;
    b.valid = true;
    const float c[3] = {x, y, z}, e[3] = {ex, ey, ez};
    for (int k = 0; k < 3; k++) { b.center[k] = c[k]; b.extent[k] = e[k]; }
    return b;
}

int SelfTest() {
    // A 40 x 40 square, floor at 0, walls 4 high, so the eye height is 1.
    std::vector<GsVertex> v;
    Plate(v, 1, 0.0f, -20, 20, -20, 20);   // floor: axis y, spans z (a) and x (b)
    Plate(v, 0, -18.0f, 0, 4, -18, 18);    // walls facing x: y, z
    Plate(v, 0, 18.0f, 0, 4, -18, 18);
    Plate(v, 2, -18.0f, -18, 18, 0, 4);    // walls facing z: x, y
    Plate(v, 2, 18.0f, -18, 18, 0, 4);
    const GsFitBounds b = Box(0, 2, 0, 40, 4, 40);
    const GsWalkGrid g = GsWalkGrid::Build(v, b, 1.0f);
    CHECK(g.Valid() && std::fabs(g.EyeHeight() - 1.0f) < 1e-3f);
    CHECK(g.Solid(5.0f, 0.0f, 5.0f) && !g.Solid(5.0f, 1.0f, 5.0f));
    const GsWalkGrid::Spot s = g.FindSpot();
    CHECK(s.valid && s.enclosure > 0.9f);
    CHECK(std::fabs(s.eye[1] - 1.1f) < 0.15f && std::fabs(s.eye[0]) < 17 && std::fabs(s.eye[2]) < 17);

    // A click walks to the place seen there, turning towards it, and stops at a wall.
    {
        GsRoamer w;
        GsWalkGrid::Spot from = s;
        from.eye[0] = from.eye[2] = 0.0f;
        from.yaw = 0.0f;
        const auto follow = [&](int frames) {
            GsRoamInput go;
            go.yaw = w.LookYaw();
            for (int i = 0; i < frames && w.Following(); i++) {
                go.forward = 0.0f;
                w.Follow(g, go, 1.0f / 60.0f);
                w.Step(g, go, 1.0f / 60.0f);
            }
        };
        w.Enter(g, from);
        CHECK(w.WalkTo(g, 0.6f, -0.3f, 1.78f, false));  // the floor, ahead on the right
        follow(600);
        CHECK(!w.Following() && std::fabs(w.Eye()[0] - 3.55f) < 0.6f && std::fabs(w.Eye()[2] + 7.1f) < 0.9f);
        w.Enter(g, from);
        CHECK(w.WalkTo(g, 0.0f, 0.05f, 1.78f, true));  // the wall
        follow(900);
        CHECK(!w.Following() && w.Eye()[2] < -16.0f && w.Eye()[2] > -17.4f);
        w.Enter(g, from);
        CHECK(!w.WalkTo(g, 0.0f, 0.9f, 1.78f, false));  // the sky
        CHECK(w.WalkTo(g, 0.0f, -0.3f, 1.78f, false));
        GsRoamInput key;
        key.right = 1.0f;
        w.Follow(g, key, 1.0f / 60.0f);
        CHECK(!w.Following());  // the user takes over
    }

    // The scale: a place in metres has an eye at 1.6, a small or unitless one by its size.
    CHECK(std::fabs(GsWalkGrid::Build(v, b).EyeHeight() - 1.6f) < 1e-4f);
    CHECK(std::fabs(GsWalkGrid::Build(v, Box(0, 2, 0, 10, 4, 10)).EyeHeight() - 0.25f) < 1e-4f);

    // A 0.8 m door in a thin wall, straight and turned: through it, also from beside its middle.
    for (float turn : {0.0f, 0.35f, 0.785f}) {
        std::vector<GsVertex> h;
        const float n = 0.05f, c = std::cos(turn), q = std::sin(turn);
        Plate(h, 1, 0.0f, -6, 6, -6, 6, n);
        Plate(h, 1, 2.6f, -6, 6, -6, 6, n);
        for (float z : {-0.05f, 0.09f}) {
            Plate(h, 2, z, -6, -0.38f, 0, 2.6f, n);
            Plate(h, 2, z, 0.42f, 6, 0, 2.6f, n);
            Plate(h, 2, z, -0.38f, 0.42f, 2.0f, 2.6f, n);
        }
        for (GsVertex& p : h) {
            const float x = p.position[0], z = p.position[2];
            p.position[0] = c * x + q * z;
            p.position[2] = c * z - q * x;
            p.rotation[0] = std::cos(0.5f * turn);
            p.rotation[2] = std::sin(0.5f * turn);
        }
        const GsWalkGrid door = GsWalkGrid::Build(h, Box(0, 1.3f, 0, 20, 3, 20));
        for (float x : {-0.06f, 0.02f, 0.1f, 1.6f}) {
            GsWalkGrid::Spot from;
            from.valid = true;
            from.eye[0] = c * x + q * 2.5f;
            from.eye[1] = 1.6f;
            from.eye[2] = c * 2.5f - q * x;
            from.yaw = turn;
            GsRoamer w;
            w.Enter(door, from);
            GsRoamInput go;
            go.forward = 1.0f;
            go.yaw = turn;
            for (int i = 0; i < 180; i++) w.Step(door, go, 1.0f / 60.0f);
            const float z = q * w.Eye()[0] + c * w.Eye()[2];
            CHECK(x < 1.0f ? z < -1.0f : z > 0.1f);  // the last one meets the wall
        }
    }

    // Walk into the wall ahead: stopped before it. At an angle: slid along it.
    GsRoamer r;
    GsWalkGrid::Spot at = s;
    at.eye[0] = at.eye[2] = 0.0f;
    at.yaw = 0.0f;
    r.Enter(g, at);
    GsRoamInput in;
    in.forward = 1.0f;
    for (int i = 0; i < 1200; i++) r.Step(g, in, 1.0f / 60.0f);
    CHECK(r.Eye()[2] < -17.0f && r.Eye()[2] > -18.0f && std::fabs(r.Eye()[0]) < 0.2f);
    in.yaw = 0.7f;  // half left
    const float x0 = r.Eye()[0];
    for (int i = 0; i < 240; i++) r.Step(g, in, 1.0f / 60.0f);
    CHECK(r.Eye()[0] < x0 - 3.0f && r.Eye()[2] > -18.0f);
    // One long frame does not carry through it either.
    in.yaw = 0.0f;
    in.fast = true;
    for (int i = 0; i < 20; i++) r.Step(g, in, 5.0f);
    CHECK(r.Eye()[2] > -18.0f);

    // A step is climbed, a wall of an eye height is not, over a hole the walker stays level.
    std::vector<GsVertex> w;
    Plate(w, 1, 0.0f, -5, 20, -20, 20);
    Plate(w, 1, 0.25f, -10, -5, -20, 20);
    Plate(w, 1, 0.0f, -20, -12, -20, 20);
    Plate(w, 2, -16.0f, -20, 20, 0, 1);
    const GsWalkGrid h = GsWalkGrid::Build(w, b, 1.0f);
    r.Enter(h, at);
    in = GsRoamInput();
    in.forward = 1.0f;
    float top = 0.0f, hole = 0.0f;
    for (int i = 0; i < 1200; i++) {
        r.Step(h, in, 1.0f / 60.0f);
        if (r.Eye()[2] < -8 && r.Eye()[2] > -9) top = r.Eye()[1];
        if (r.Eye()[2] < -10.8f && r.Eye()[2] > -11.2f) hole = r.Eye()[1];
    }
    CHECK(std::fabs(top - 1.37f) < 0.15f);
    CHECK(std::fabs(hole - top) < 0.15f);
    CHECK(r.Eye()[2] < -15.0f && r.Eye()[2] > -16.0f);
    // Raised, the user passes over it.
    in.up = 1.0f;
    for (int i = 0; i < 200; i++) r.Step(h, in, 1.0f / 60.0f);
    CHECK(r.Eye()[2] < -16.5f);

    // Slopes: 30 degrees is walked up, 60 is not, neither straight nor by creeping up at an
    // angle, but it is walked along and down. Stairs are no slope, and grass is no wall.
    const auto ramp = [&](float degrees) {
        std::vector<GsVertex> s;
        Plate(s, 1, 0.0f, -3, 20, -20, 20, 0.05f);
        const float t = std::tan(degrees * 0.0174533f);
        for (float z = -3.0f; z > -9.0f; z -= 0.04f * std::cos(degrees * 0.0174533f)) {
            std::vector<GsVertex> row;
            Plate(row, 1, (-3.0f - z) * t, 0, 0.01f, -20, 20, 0.05f);
            for (GsVertex& q : row) q.position[2] = z;
            s.insert(s.end(), row.begin(), row.end());
        }
        return GsWalkGrid::Build(s, Box(0, 2, 0, 40, 30, 40), 1.0f);
    };
    const auto walk = [&](const GsWalkGrid& on, float yaw, int frames) {
        in = GsRoamInput();
        in.forward = 1.0f;
        in.yaw = yaw;
        for (int i = 0; i < frames; i++) r.Step(on, in, 1.0f / 60.0f);
    };
    const GsWalkGrid easy = ramp(30.0f), steep = ramp(60.0f);
    r.Enter(easy, at);
    walk(easy, 0.0f, 240);
    CHECK(r.Eye()[2] < -6.5f && r.Eye()[1] > 2.5f);
    r.Enter(steep, at);
    walk(steep, 0.0f, 400);
    CHECK(r.Eye()[2] > -3.7f && r.Eye()[1] < 1.9f);
    const float side = r.Eye()[0];
    walk(steep, 0.6f, 400);
    CHECK(r.Eye()[0] < side - 3.0f && r.Eye()[1] < 1.9f);
    GsWalkGrid::Spot up = at;
    up.eye[1] = 6.2f;
    up.eye[2] = -6.0f;
    r.Enter(steep, up);
    float drop = 0.0f, was = r.Eye()[1];
    for (int i = 0; i < 300; i++) {
        walk(steep, 3.14159f, 1);
        drop = std::max(drop, was - r.Eye()[1]);
        was = r.Eye()[1];
    }
    CHECK(r.Eye()[2] > -2.0f && r.Eye()[1] < 1.4f && drop < 0.12f);

    std::vector<GsVertex> stairs;
    Plate(stairs, 1, 0.0f, -3, 20, -20, 20);
    for (int k = 0; k < 6; k++) Plate(stairs, 1, 0.3f * (float)(k + 1), -3.0f - 0.5f * (float)(k + 1), -3.0f - 0.5f * (float)k, -20, 20, 0.05f);
    Plate(stairs, 1, 1.8f, -20, -6, -20, 20);
    const GsWalkGrid st = GsWalkGrid::Build(stairs, b, 1.0f);
    r.Enter(st, at);
    walk(st, 0.0f, 300);
    CHECK(r.Eye()[2] < -7.0f && std::fabs(r.Eye()[1] - 2.9f) < 0.2f);

    // The starting place keeps out of plants that reach up to the eye.
    std::vector<GsVertex> bushes = v;
    int nth = 0;
    for (float x = -17.0f; x < 6.0f; x += 1.13f)
        for (float z = -17.0f; z < 17.0f; z += 1.13f) Plate(bushes, 1, nth++ % 2 ? 1.1f : 0.5f, z, z + 0.9f, x, x + 0.9f);
    const GsWalkGrid bu = GsWalkGrid::Build(bushes, b, 1.0f);
    CHECK(bu.FindSpot().valid && bu.FindSpot().eye[0] > 7.0f);

    std::vector<GsVertex> grass;
    Plate(grass, 1, 0.0f, -20, 20, -20, 20);
    for (float x = -5.0f; x < 5.0f; x += 0.6f)  // blades up to 0.6
        for (float z = -15.0f; z < -2.0f; z += 0.6f) Plate(grass, 0, x, 0, 0.6f, z, z + 0.05f, 0.03f);
    const GsWalkGrid gr = GsWalkGrid::Build(grass, b, 1.0f);
    CHECK(gr.Solid(-4.99f, 0.5f, -14.98f));
    r.Enter(gr, at);
    walk(gr, 0.0f, 300);
    CHECK(r.Eye()[2] < -8.5f);

    // Off a ledge 3 high: 9.81 m/s2 where the eye height of 1 is 1.6 m, so 0.99 s. Lifted, no fall.
    std::vector<GsVertex> ledge;
    Plate(ledge, 1, 3.0f, -20, 20, -20, 20);
    for (GsVertex& q : ledge) if (q.position[2] < -2.0f) q.position[1] = 0.0f;
    const GsWalkGrid le = GsWalkGrid::Build(ledge, b, 1.0f);
    GsWalkGrid::Spot high = at;
    high.eye[1] = 4.1f;
    r.Enter(le, high);
    int from = 0, to = 0;
    for (int i = 1; i < 300 && !to; i++) {
        walk(le, 0.0f, 1);
        if (!from && r.Eye()[1] < 3.9f) from = i;
        if (r.Eye()[1] < 1.3f) to = i;
    }
    CHECK(from && to - from > 35 && to - from < 65);
    r.Enter(le, high);
    in = GsRoamInput();
    in.up = 1.0f;
    for (int i = 0; i < 60; i++) r.Step(le, in, 1.0f / 60.0f);
    const float air = r.Eye()[1];
    in.up = 0.0f;
    for (int i = 0; i < 60; i++) r.Step(le, in, 1.0f / 60.0f);
    CHECK(std::fabs(r.Eye()[1] - air) < 0.05f);
    walk(le, 0.0f, 300);  // out over the edge: level, and Q lands on the ground below
    CHECK(r.Eye()[2] < -5.0f && std::fabs(r.Eye()[1] - air) < 0.05f);
    in.up = -1.0f;
    for (int i = 0; i < 600; i++) r.Step(le, in, 1.0f / 60.0f);
    CHECK(std::fabs(r.Eye()[1] - 1.1f) < 0.15f);

    // The rig: infinity lands on the comfort limit of any display, never beyond parallel.
    // The display's plane does not move with the walk or the look.
    r.Enter(g, at);
    const float focus = r.Rig(0.194f, 0.6f).convergence, full = r.Rig(0.194f, 0.6f).eyeScale;
    CHECK(std::fabs(focus - 1.25f) < 1e-4f && std::fabs(full - 0.625f) < 1e-4f);  // 2 m, true size
    walk(g, 0.0f, 1200);  // up to the wall
    CHECK(std::fabs(r.Rig(0.194f, 0.6f).convergence - focus) < 1e-4f);
    // Close to it, a large display gives less depth, and gives it back away from it.
    const float wall = r.Rig(0.9f, 1.5f).eyeScale;
    CHECK(wall < 0.6f);
    walk(g, 3.14159f, 300);
    CHECK(std::fabs(r.Rig(0.9f, 1.5f).eyeScale - 0.625f) < 1e-3f);
    r.Enter(g, at);
    for (const float n : {0.4f, 0.6f, 1.0f, 3.0f}) {
        const GsRoamRig rig = r.Rig(0.194f, n);
        CHECK(rig.eyeScale <= 0.625f + 1e-4f);
        const float onDisplay = rig.eyeScale * 0.063f * 0.194f /
                                (2.0f * std::tan(0.5f * rig.verticalFov) * rig.convergence);
        CHECK(onDisplay <= 0.063f * std::min(1.0f, GsComfortFarDioptres(n) * n) + 1e-4f);
    }

    // Open ground with nothing on it, and nothing at all.
    std::vector<GsVertex> flat;
    Plate(flat, 1, 0.0f, -20, 20, -20, 20);
    CHECK(GsWalkGrid::Build(flat, b, 1.0f).FindSpot().enclosure < 0.1f);
    CHECK(!GsWalkGrid::Build({}, b, 1.0f).Valid() && !GsWalkGrid().FindSpot().valid);

    // A home in metres, 8 x 10 with a ceiling at 2.6, and stray gaussians below its floor. It is
    // smaller than the scenes taken for metres by their size.
    {
        std::vector<GsVertex> home;
        Plate(home, 1, 0.0f, -5, 5, -4, 4);
        Plate(home, 1, 2.6f, -5, 5, -4, 4);
        Plate(home, 0, -4.0f, 0, 2.6f, -5, 5);
        Plate(home, 0, 4.0f, 0, 2.6f, -5, 5);
        Plate(home, 2, -5.0f, -4, 4, 0, 2.6f);
        Plate(home, 2, 5.0f, -4, 4, 0, 2.6f);
        Plate(home, 1, -1.9f, -1, 1, -1, 1);
        GsSceneCamera cam;
        const auto w = GsMeasureWalk(home, cam, GsSceneMeasurements());
        CHECK(w && w->grid.CeilingShare() > 0.8f);
        CHECK(w && std::fabs(w->grid.EyeHeight() - 1.6f) < 1e-4f && std::fabs(w->spot.eye[1] - 1.6f) < 0.25f);
        CHECK(w && std::fabs(w->spot.eye[0]) < 4.0f && std::fabs(w->spot.eye[2]) < 5.0f);

        // The file's own camera, in OpenCV's axes: at (2, 1.4, 3), looking along -x.
        cam.present = cam.hasRest = cam.authored = true;
        cam.convention = "opencv";
        cam.restPosition[0] = 2.0f; cam.restPosition[1] = -1.4f; cam.restPosition[2] = -3.0f;
        cam.restRotation[1] = -std::sqrt(0.5f); cam.restRotation[3] = std::sqrt(0.5f);
        const auto o = GsMeasureWalk(home, cam, GsSceneMeasurements());
        CHECK(o && std::fabs(o->spot.eye[0] - 2.0f) < 1e-3f && std::fabs(o->spot.eye[2] - 3.0f) < 1e-3f);
        CHECK(o && std::fabs(std::sin(o->spot.yaw) - 1.0f) < 1e-3f);
        // One that hangs above the house is not a place to stand.
        cam.restPosition[1] = -12.0f;
        const auto h = GsMeasureWalk(home, cam, GsSceneMeasurements());
        CHECK(h && h->spot.eye[1] < 2.0f && w && std::fabs(h->spot.eye[0] - w->spot.eye[0]) < 1e-3f);

        // The same size without a ceiling is an object.
        std::vector<GsVertex> tray(home.begin(), home.begin() + (ptrdiff_t)(home.size() / 8));
        const auto t = GsMeasureWalk(tray, GsSceneCamera(), GsSceneMeasurements());
        CHECK(!t || t->grid.EyeHeight() < 0.5f);
    }

    // A place or an object: whether the ground goes on around it.
    {
        const auto ground = [](const std::vector<GsVertex>& v, const GsSceneCamera& c) {
            GsSceneMeasurements m;
            m.walk = GsMeasureWalk(v, c, m);
            return GsSceneHasGround(c, m);
        };
        const auto block = [](std::vector<GsVertex>& v, float r, float h) {
            Plate(v, 1, 0.0f, -r, r, -r, r, 0.05f);
            Plate(v, 1, h, -r, r, -r, r, 0.05f);
            for (const float s : {-r, r}) {
                Plate(v, 0, s, 0, h, -r, r, 0.05f);
                Plate(v, 2, s, -r, r, 0, h, 0.05f);
            }
        };
        std::vector<GsVertex> box;
        block(box, 1.0f, 2.0f);
        CHECK(!ground(box, GsSceneCamera()));  // closed, with room to stand inside: still an object
        CHECK(!ground({}, GsSceneCamera()));
        std::vector<GsVertex> statue = box;
        Plate(statue, 1, 0.0f, -2.5f, 2.5f, -2.5f, 2.5f);
        const GsFitBounds sb = Box(0, 1, 0, 2, 2, 2);  // the statue, not its floor
        CHECK(GsWalkGrid::Build(statue, sb).GroundAround() > 0.9f);
        CHECK(GsWalkGrid::Build(box, sb).GroundAround() == 0.0f && GsWalkGrid().GroundAround() == 0.0f);
        // The file's word is enough; a photo's camera block says nothing about a ground.
        GsSceneCamera cam;
        cam.present = cam.authored = true;
        CHECK(GsSceneHasGround(cam, GsSceneMeasurements()));
        cam.authored = false;
        CHECK(!GsSceneHasGround(cam, GsSceneMeasurements()));
    }

    std::printf(g_failed ? "gs_roam_test: %d failed\n" : "gs_roam_test: all passed\n", g_failed);
    return g_failed ? 1 : 0;
}

int Report(const std::string& path, const std::string& map) {
    std::vector<GsVertex> v;
    GsSceneCamera cam;
    std::string err;
    if (!GsParseSceneFile(path, v, cam, err)) { std::printf("FAIL %s: %s\n", path.c_str(), err.c_str()); return 1; }
    const GsFitBounds b = GsResolveFitBounds(v.data(), v.size(), 64u);
    const auto t0 = std::chrono::steady_clock::now();
    const auto scene = GsMeasureWalk(v, cam, GsSceneMeasurements());
    const auto t1 = std::chrono::steady_clock::now();
    if (!scene) { std::printf("%s: no walk here\n", path.c_str()); return 0; }
    const GsWalkGrid& g = scene->grid;
    const GsWalkGrid::Spot s = scene->spot;
    const auto ms = [](auto a, auto c) { return std::chrono::duration<double, std::milli>(c - a).count(); };
    const std::string name = path.substr(path.find_last_of("/\\") + 1);
    std::printf("%s: size %.1f x %.1f x %.1f, eye %.3f, grid %.1f MB; spot %s enclosure %.2f area %.0f at "
                "(%.2f %.2f %.2f) yaw %.0f; %.0f ms\n",
                name.c_str(), b.extent[0], b.extent[1], b.extent[2], g.EyeHeight(), (double)g.Bytes() / 1048576.0,
                s.valid ? "yes" : "NO", s.enclosure, s.area, s.eye[0], s.eye[1], s.eye[2], s.yaw * 57.3f,
                ms(t0, t1));
    if (s.valid) {
        // How far three seconds of walking go, in eye heights (6 when nothing is in the way),
        // ahead and then every 45 degrees to the left.
        std::printf("   walks");
        const auto w0 = std::chrono::steady_clock::now();
        for (int k = 0; k < 8; k++) {
            GsRoamer r;
            r.Enter(g, s);
            GsRoamInput in;
            in.forward = 1.0f;
            in.yaw = s.yaw + 0.785398f * (float)k;
            for (int i = 0; i < 180; i++) r.Step(g, in, 1.0f / 60.0f);
            std::printf(" %.1f", std::hypot(r.Eye()[0] - s.eye[0], r.Eye()[2] - s.eye[2]) / g.EyeHeight());
        }
        std::printf(", %.3f ms a frame\n", ms(w0, std::chrono::steady_clock::now()) / (8.0 * 180.0));
    }
    if (!map.empty()) {
        // Heights from above, dark = low; the spot white with a tail where it looks.
        const int n = 480;
        const float half = 0.75f * std::max(b.extent[0], b.extent[2]);
        std::vector<unsigned char> px((size_t)n * n, 0);
        for (int j = 0; j < n; j++) {
            for (int i = 0; i < n; i++) {
                const float x = b.center[0] - half + 2 * half * ((float)i + 0.5f) / (float)n;
                const float z = b.center[2] - half + 2 * half * ((float)j + 0.5f) / (float)n;
                const float top = b.center[1] + 0.5f * b.extent[1] + 4 * g.EyeHeight(), span = b.extent[1] + 8 * g.EyeHeight();
                float y;
                if (g.FloorBelow(x, top, z, span, y)) px[(size_t)(j * n + i)] = (unsigned char)(40 + 170 * (1 - (top - y) / span));
                const float dx = x - s.eye[0], dz = z - s.eye[2];
                const float fw = -std::sin(s.yaw) * dx - std::cos(s.yaw) * dz, sd = std::cos(s.yaw) * dx - std::sin(s.yaw) * dz;
                if (s.valid && (dx * dx + dz * dz < 1.2f * g.EyeHeight() * g.EyeHeight() ||
                                (fw > 0 && fw < 6 * g.EyeHeight() && std::fabs(sd) < 0.3f * g.EyeHeight())))
                    px[(size_t)(j * n + i)] = 255;
            }
        }
        if (FILE* f = std::fopen((map + name + ".pgm").c_str(), "wb")) {
            const float top = b.center[1] + 0.5f * b.extent[1] + 4 * g.EyeHeight();
            std::fprintf(f, "P5\n# x %g z %g half %g top %g span %g\n%d %d\n255\n", b.center[0], b.center[2], half, top,
                         b.extent[1] + 8 * g.EyeHeight(), n, n);
            std::fwrite(px.data(), 1, px.size(), f);
            std::fclose(f);
        }
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string map;
    int failed = 0, files = 0;
    for (int i = 1; i < argc; i++) {
        if (std::strncmp(argv[i], "--map=", 6) == 0) { map = argv[i] + 6; continue; }
        files++;
        failed += Report(argv[i], map);
    }
    return files ? (failed ? 1 : 0) : SelfTest();
}
