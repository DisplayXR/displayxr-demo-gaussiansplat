// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0

#include "gs_roam.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "gs_camera_rig.h"
#include "gs_comfort.h"
#include "gs_scene_fit.h"
#include "gs_scene_loader.h"
#include "gs_viewpoints.h"  // GsQuatFromYawPitch

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kIpdM = 0.063f;
constexpr float kMinAlpha = 0.1f;
constexpr int   kSolid = 100;          // coverage of a voxel's face, of 255 = full
constexpr float kReachOfObject = 1.5f; // the grid's width, of the main object's
constexpr float kStep = 0.45f;         // what a walker steps onto, eye heights
constexpr float kLow = 0.65f;          // up to here a few cells are grass or a twig, not a wall
constexpr int   kLowCells = 4;
constexpr float kMaxSlope = 1.0f;      // rise over run a walker climbs: 45 degrees
constexpr float kRise = 2.5f;          // the most the ground lifts the eye, eye heights a second
constexpr float kHead = 1.15f;         // free height a walker needs
constexpr float kBodyRadius = 0.125f;  // 0.2 m
constexpr float kRoomLow = 2.0f, kRoomHigh = 4.5f;  // floor to ceiling, metres
constexpr float kGravity = 9.81f;      // metres a second squared
constexpr float kFocusM = 2.0f;        // the display's plane, 0.5 dioptres; it never moves with the view
constexpr float kNearIpd = 0.5f;       // in front of the display, at most this share of the eyes' distance

}  // namespace

GsWalkGrid GsWalkGrid::Build(const std::vector<GsVertex>& vertices, const GsFitBounds& b, float eyeHeight) {
    GsWalkGrid g;
    const float size = std::max(b.extent[0], b.extent[2]);
    if (vertices.empty() || !b.valid || !(size > 0.0f) || !std::isfinite(size)) return g;
    g.eye_ = eyeHeight > 0.0f ? eyeHeight : size >= kGsRoamMetricSize ? kGsRoamEyeM : size * kGsRoamEyeShare;
    const float coarse = g.eye_ / kGsRoamVoxelsPerEye;
    // At most 640 coarse cells across, around the object's middle.
    // A home's main part can be one room of it, so not less than 8 eye heights to each side.
    const float half = std::min(std::max(0.5f * size * kReachOfObject, eyeHeight == kGsRoamEyeM ? 8.0f * g.eye_ : 0.0f), 320.0f * coarse);
    // The ground is often below the main object (a statue on a square); trees and towers above.
    const float below = 0.5f * b.extent[1] + 4.0f * g.eye_, above = 0.5f * b.extent[1] + 4.0f * g.eye_;
    const float lo[3] = {b.center[0] - half, b.center[1] - below, b.center[2] - half};
    const float hi[3] = {b.center[0] + half, b.center[1] + above, b.center[2] + half};
    const float budget = std::cbrt((hi[0] - lo[0]) * (hi[1] - lo[1]) * (hi[2] - lo[2]) / kGsRoamMaxVoxels);
    g.res_ = std::max(g.eye_ / kGsRoamFineVoxelsPerEye, std::min(coarse, budget));
    for (int k = 0; k < 3; k++) {
        g.min_[k] = lo[k];
        g.n_[k] = std::max(1, std::min(1600, (int)std::ceil((hi[k] - lo[k]) / g.res_)));
    }
    g.object_[0] = b.center[0];
    g.object_[1] = b.center[2];
    g.objectHalf_[0] = 0.5f * b.extent[0];
    g.objectHalf_[1] = 0.5f * b.extent[2];
    g.objectY_[0] = b.center[1] - 0.5f * b.extent[1];
    g.objectY_[1] = b.center[1];
    const size_t cells = (size_t)g.n_[0] * (size_t)g.n_[1] * (size_t)g.n_[2];
    std::vector<uint8_t> cover(cells, 0);
    const float inv = 1.0f / g.res_;
    const auto add = [&](float x, float y, float z, int amount) {
        const int ix = (int)std::floor((x - g.min_[0]) * inv), iy = (int)std::floor((y - g.min_[1]) * inv),
                  iz = (int)std::floor((z - g.min_[2]) * inv);
        if (ix < 0 || iy < 0 || iz < 0 || ix >= g.n_[0] || iy >= g.n_[1] || iz >= g.n_[2]) return;
        uint8_t& c = cover[((size_t)iz * (size_t)g.n_[1] + (size_t)iy) * (size_t)g.n_[0] + (size_t)ix];
        c = (uint8_t)std::min(255, (int)c + amount);
    };
    for (const GsVertex& v : vertices) {
        const float a = v.scale_opacity[3];
        if (!(a >= kMinAlpha)) continue;
        // Its two largest axes span the surface it paints.
        int s = 0;
        for (int k = 1; k < 3; k++) if (v.scale_opacity[k] < v.scale_opacity[s]) s = k;
        const int i1 = (s + 1) % 3, i2 = (s + 2) % 3;
        const float r1 = v.scale_opacity[i1], r2 = v.scale_opacity[i2];
        if (!std::isfinite(r1 * r2) || std::max(r1, r2) > 4.0f * g.eye_) continue;  // haze, sky
        const float* p = v.position;
        const float rad = 1.5f * std::max(r1, r2);
        bool out = false;
        for (int k = 0; k < 3; k++)
            out = out || !(p[k] + rad > g.min_[k]) || !(p[k] - rad < g.min_[k] + (float)g.n_[k] * g.res_);
        if (out) continue;
        if (std::max(r1, r2) <= 0.5f * g.res_) {
            const float area = 2.0f * kPi * r1 * r2 * inv * inv;
            add(p[0], p[1], p[2], std::max(1, (int)(255.0f * a * std::min(1.0f, area))));
            continue;
        }
        const float w = v.rotation[0], x = v.rotation[1], y = v.rotation[2], z = v.rotation[3];
        const float R[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
                               {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
                               {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)}};
        const int m1 = std::min(24, (int)std::ceil(1.5f * r1 * inv)), m2 = std::min(24, (int)std::ceil(1.5f * r2 * inv));
        // A thin gaussian covers its cells only partly.
        const float thin = std::min(1.0f, 2.5f * r1 * inv) * std::min(1.0f, 2.5f * r2 * inv);
        for (int i = -m1; i <= m1; i++) {
            for (int j = -m2; j <= m2; j++) {
                const float u = m1 ? 1.5f * r1 * (float)i / (float)m1 : 0.0f, t = m2 ? 1.5f * r2 * (float)j / (float)m2 : 0.0f;
                const float e = (u * u) / (r1 * r1) + (t * t) / (r2 * r2);
                if (e > 2.25f) continue;
                add(p[0] + R[0][i1] * u + R[0][i2] * t, p[1] + R[1][i1] * u + R[1][i2] * t,
                    p[2] + R[2][i1] * u + R[2][i2] * t, (int)(255.0f * a * thin * std::exp(-0.5f * e)));
            }
        }
    }
    g.bits_.assign((cells + 63) / 64, 0);
    for (size_t i = 0; i < cells; i++) if (cover[i] >= kSolid) g.bits_[i >> 6] |= 1ull << (i & 63);
    return g;
}

bool GsWalkGrid::Solid(float x, float y, float z) const {
    if (!Valid()) return false;
    return At((int)std::floor((x - min_[0]) / res_), (int)std::floor((y - min_[1]) / res_),
              (int)std::floor((z - min_[2]) / res_));
}

bool GsWalkGrid::FloorBelow(float x, float fromY, float z, float reach, float& outY) const {
    if (!Valid()) return false;
    const int ix = (int)std::floor((x - min_[0]) / res_), iz = (int)std::floor((z - min_[2]) / res_);
    int iy = std::min(n_[1] - 1, (int)std::floor((fromY - min_[1]) / res_));
    const int last = std::max(0, (int)std::floor((fromY - reach - min_[1]) / res_));
    for (; iy >= last; iy--) {
        if (At(ix, iy, iz)) {
            outY = min_[1] + (float)(iy + 1) * res_;
            return true;
        }
    }
    return false;
}

float GsWalkGrid::Ray(const float from[3], const float dir[3], float reach) const {
    const float step = 0.7f * res_;
    for (float t = 0.0f; t < reach; t += step)
        if (Solid(from[0] + dir[0] * t, from[1] + dir[1] * t, from[2] + dir[2] * t)) return t;
    return reach;
}

GsWalkGrid GsWalkGrid::Coarser(int by) const {
    GsWalkGrid g;
    if (!Valid() || by < 1) return g;
    g.eye_ = eye_;
    g.res_ = res_ * (float)by;
    for (int k = 0; k < 3; k++) { g.min_[k] = min_[k]; g.n_[k] = (n_[k] + by - 1) / by; }
    for (int k = 0; k < 2; k++) { g.object_[k] = object_[k]; g.objectHalf_[k] = objectHalf_[k]; g.objectY_[k] = objectY_[k]; }
    g.indoor_ = indoor_;
    g.bits_.assign(((size_t)g.n_[0] * (size_t)g.n_[1] * (size_t)g.n_[2] + 63) / 64, 0);
    size_t i = 0;
    for (int z = 0; z < n_[2]; z++) {
        for (int y = 0; y < n_[1]; y++) {
            const size_t row = ((size_t)(z / by) * (size_t)g.n_[1] + (size_t)(y / by)) * (size_t)g.n_[0];
            for (int x = 0; x < n_[0];) {
                const uint64_t rest = bits_[i >> 6] >> (i & 63);
                if (rest == 0) {  // nothing up to the end of this word
                    const int skip = std::min(64 - (int)(i & 63), n_[0] - x);
                    x += skip;
                    i += (size_t)skip;
                    continue;
                }
                if (rest & 1) {
                    const size_t j = row + (size_t)(x / by);
                    g.bits_[j >> 6] |= 1ull << (j & 63);
                }
                x++;
                i++;
            }
        }
    }
    return g;
}

float GsWalkGrid::CeilingShare() const {
    if (!Valid()) return 0.0f;
    const int lo = (int)std::ceil(kRoomLow / res_), hi = (int)(kRoomHigh / res_);
    int rooms = 0, all = 0;
    for (int z = 0; z < n_[2]; z += 2) {
        if (std::fabs(min_[2] + ((float)z + 0.5f) * res_ - object_[1]) > objectHalf_[1]) continue;
        for (int x = 0; x < n_[0]; x += 2) {
            if (std::fabs(min_[0] + ((float)x + 0.5f) * res_ - object_[0]) > objectHalf_[0]) continue;
            int last = -1;
            bool any = false, room = false;
            for (int y = 0; y < n_[1]; y++) {
                if (!At(x, y, z)) continue;
                const int gap = y - last - 1;
                room = room || (last >= 0 && gap >= lo && gap <= hi);
                last = y;
                any = true;
            }
            all += any;
            rooms += room;
        }
    }
    return all ? (float)rooms / (float)all : 0.0f;
}

float GsWalkGrid::GroundAround() const {
    if (!Valid()) return 0.0f;
    constexpr int kSide = 32;
    const float hx = 1.1f * objectHalf_[0], hz = 1.1f * objectHalf_[1];
    const float reach = objectY_[1] - objectY_[0] + 2.0f * eye_;  // a little below its bottom too
    int found = 0;
    for (int i = 0; i < kSide; i++) {
        const float u = 2.0f * ((float)i + 0.5f) / (float)kSide - 1.0f;
        const float at[4][2] = {{u, -1.0f}, {1.0f, u}, {-u, 1.0f}, {-1.0f, -u}};
        float y;
        for (const auto& p : at)
            found += FloorBelow(object_[0] + p[0] * hx, objectY_[1], object_[1] + p[1] * hz, reach, y);
    }
    return (float)found / (float)(4 * kSide);
}

bool GsSceneHasGround(const GsSceneCamera& camera, const GsSceneMeasurements& measurements) {
    if (camera.present && camera.authored) return true;
    return measurements.walk && measurements.walk->grid.GroundAround() >= kGsRoamGroundShare;
}

GsWalkGrid::Spot GsWalkGrid::SpotAt(const float eye[3], const float forward[3]) const {
    Spot s;
    if (!Valid() || Solid(eye[0], eye[1], eye[2])) return s;
    float ground;
    if (!FloorBelow(eye[0], eye[1], eye[2], 2.0f * eye_, ground)) return s;
    for (int k = 0; k < 8; k++) {  // room for the body, from the knees to the head
        const float a = 0.25f * kPi * (float)k, r = kBodyRadius * eye_;
        for (float h = kLow; h <= kHead; h += 0.1f)
            if (Solid(eye[0] + r * std::cos(a), ground + h * eye_, eye[2] + r * std::sin(a))) return s;
    }
    s.valid = true;
    s.eye[0] = eye[0];
    s.eye[1] = ground + eye_;
    s.eye[2] = eye[2];
    s.yaw = std::atan2(-forward[0], -forward[2]);
    return s;
}

GsWalkGrid::Spot GsWalkGrid::FindSpot() const {
    Spot best;
    if (!Valid()) return best;
    // Large cells do for choosing a place, and take a fraction of the time.
    const int by = (int)(eye_ / res_ / kGsRoamVoxelsPerEye + 0.1f);
    if (by > 1) return Coarser(by).FindSpot();
    // The ground: per column of `c` cells, the lowest surface with room to stand on it.
    // Lowest, so a roof does not win from the street; the cells under it are no floor,
    // because nothing was scanned beneath the ground.
    const int c = 2;
    const int W = n_[0] / c, D = n_[2] / c;
    const int head = (int)std::ceil(kHead * eye_ / res_);
    const int step = std::max(1, (int)(kStep * eye_ / res_));
    std::vector<int> floor((size_t)W * (size_t)D, -1);
    // Indoors there are stray gaussians under the floor. The floor is the height that has the
    // most ceilings over it; with two storeys, the larger one.
    int level = -1;
    if (indoor_) {
        const int lo = (int)std::ceil(kRoomLow / res_), hi = (int)(kRoomHigh / res_);
        std::vector<int> votes((size_t)n_[1] + 2, 0);
        for (int z = 0; z < n_[2]; z++) {
            for (int x = 0; x < n_[0]; x++) {
                int last = -1;
                for (int y = 0; y < n_[1]; y++) {
                    if (!At(x, y, z)) continue;
                    if (last >= 0 && y - last - 1 >= lo && y - last - 1 <= hi) votes[(size_t)last + 1]++;
                    last = y;
                }
            }
        }
        int most = 0;
        for (int y = 1; y <= n_[1]; y++) {
            const int v = votes[(size_t)y - 1] + votes[(size_t)y] + votes[(size_t)y + 1];
            if (v > most) { most = v; level = y; }
        }
    }
    for (int z = 0; z < D; z++) {
        for (int x = 0; x < W; x++) {
            int free = 0, found = -1;
            for (int y = n_[1] - 1; y >= 0; y--) {
                bool s = false;
                for (int k = 0; k < c * c && !s; k++) s = At(x * c + k % c, y, z * c + k / c);
                if (s) {
                    if (free >= head && (level < 0 || std::abs(y + 1 - level) <= std::max(1, step / 2))) found = y + 1;
                    free = 0;
                } else {
                    free++;
                }
            }
            floor[(size_t)z * (size_t)W + (size_t)x] = found;
        }
    }
    // Connected ground.
    std::vector<int> label(floor.size(), -1), stack;
    std::vector<int> count;
    for (size_t i = 0; i < floor.size(); i++) {
        if (floor[i] < 0 || label[i] >= 0) continue;
        const int id = (int)count.size();
        count.push_back(0);
        label[i] = id;
        stack.push_back((int)i);
        while (!stack.empty()) {
            const int at = stack.back();
            stack.pop_back();
            count[(size_t)id]++;
            const int x = at % W, z = at / W;
            const int nx[4] = {x - 1, x + 1, x, x}, nz[4] = {z, z, z - 1, z + 1};
            for (int k = 0; k < 4; k++) {
                if (nx[k] < 0 || nz[k] < 0 || nx[k] >= W || nz[k] >= D) continue;
                const size_t j = (size_t)nz[k] * (size_t)W + (size_t)nx[k];
                if (floor[j] < 0 || label[j] >= 0 || std::abs(floor[j] - floor[(size_t)at]) > step) continue;
                label[j] = id;
                stack.push_back((int)j);
            }
        }
    }
    if (count.empty()) return best;
    const int big = (int)(std::max_element(count.begin(), count.end()) - count.begin());
    const float cellEyes = (float)c * res_ / eye_;
    best.area = (float)count[(size_t)big] * cellEyes * cellEyes;
    if (best.area < (indoor_ ? 4.0f : 64.0f)) return best;  // outdoors under 8 x 8 eye heights: nowhere to go

    const int every = std::max(1, (int)(0.75f / cellEyes));
    constexpr int kRays = 24;
    const float reach = 25.0f * eye_;
    float bestScore = 0.0f;
    for (int z = every; z < D - every; z += every) {
        for (int x = every; x < W - every; x += every) {
            const size_t i = (size_t)z * (size_t)W + (size_t)x;
            if (label[i] != big) continue;
            const float p[3] = {min_[0] + ((float)x + 0.5f) * (float)c * res_,
                                min_[1] + (float)floor[i] * res_ + eye_,
                                min_[2] + ((float)z + 0.5f) * (float)c * res_};
            int hits = 0;
            float nearest = reach, open = 0.0f;
            float d[kRays];
            for (int k = 0; k < kRays; k++) {
                const float a = 2.0f * kPi * (float)k / (float)kRays;
                const float dir[3] = {-std::sin(a), 0.0f, -std::cos(a)};
                d[k] = Ray(p, dir, reach);
                nearest = std::min(nearest, d[k]);
                if (d[k] < reach) hits++;
                open += d[k] / reach;
            }
            if (nearest < (indoor_ ? 0.5f : 1.5f) * eye_) continue;
            // Ground that can be seen as ground: not between plants or rocks that reach up
            // towards the eye.
            int clear = 0;
            for (int k = 0; k < 24; k++) {
                const float a = 0.25f * kPi * (float)k, q = (float)(1 + k / 8) * eye_;
                float y;
                if (!FloorBelow(p[0] + q * std::cos(a), p[1] + 0.2f * eye_, p[2] + q * std::sin(a), 3.0f * eye_, y) ||
                    y < p[1] - 0.65f * eye_) clear++;
            }
            const float low = (float)clear / 24.0f;
            const float enclosure = (float)hits / (float)kRays;
            // Off the edge of the scan, which is where it is worst.
            const float ex = std::fabs((float)x / (float)W - 0.5f), ez = std::fabs((float)z / (float)D - 0.5f);
            const float central = 1.0f - std::max(ex, ez);
            const float room = std::min(1.0f, nearest / (4.0f * eye_));
            const float score = (0.15f + enclosure) * central * (0.5f + open / (float)kRays) * (0.5f + 0.5f * room) * low * low;
            if (score <= bestScore) continue;
            bestScore = score;
            best.valid = true;
            best.enclosure = enclosure;
            for (int k = 0; k < 3; k++) best.eye[k] = p[k];
            // Face the main object when it can be seen from here, else what stands at a middle
            // distance; not the nearest wall or the void.
            const float tx = object_[0] - p[0], tz = object_[1] - p[2];
            const float tl = std::sqrt(tx * tx + tz * tz);
            float bestLook = -1.0f;
            for (int k = 0; k < kRays; k++) {
                float s = 0.0f;
                for (int j = -2; j <= 2; j++) {
                    const float q = d[(k + j + kRays) % kRays];
                    if (q < reach) s += std::min(q, 10.0f * eye_);
                }
                const float a = 2.0f * kPi * (float)k / (float)kRays;
                if (tl > 2.0f * eye_) s *= 1.0f + 2.0f * std::max(0.0f, (-std::sin(a) * tx - std::cos(a) * tz) / tl);
                if (s > bestLook) { bestLook = s; best.yaw = 2.0f * kPi * (float)k / (float)kRays; }
            }
        }
    }
    return best;
}

std::shared_ptr<const GsWalkScene> GsMeasureWalk(const std::vector<GsVertex>& vertices,
                                                 const GsSceneCamera& camera,
                                                 const GsSceneMeasurements& measurements) {
    const GsFitBounds b = GsResolveFitBounds(vertices.data(), vertices.size(), 64u);
    const GsPhotoLiftSignature sig = GsDetectPhotoLift(measurements, b);
    // A camera someone placed in a scan is a place to walk from, not a photo.
    if (!camera.authored && GsSelectRigKind(camera, GsRigFlags(), nullptr, &sig) == GsRigKind::Camera) return nullptr;
    auto w = std::make_shared<GsWalkScene>();
    const float size = std::max(b.extent[0], b.extent[2]);
    if (size > 3.0f && size < kGsRoamMetricSize) {
        w->grid = GsWalkGrid::Build(vertices, b, kGsRoamEyeM);
        const float rooms = w->grid.CeilingShare();
        printf("Roam: ceilings over %.0f %% of the scene\n", 100.0f * rooms);
        w->grid.SetIndoor(rooms >= kGsRoamIndoorShare);
        if (rooms >= kGsRoamIndoorShare) w->spot = w->grid.FindSpot();
    }
    if (!w->spot.valid) {
        w->grid = GsWalkGrid::Build(vertices, b);
        w->spot = w->grid.FindSpot();
    }
    const float share = std::max(b.extent[0], b.extent[2]) * kGsRoamEyeShare;
    if (!w->spot.valid && share > w->grid.EyeHeight()) {
        // Not in metres after all, or a landscape with no ground for someone that small.
        w->grid = GsWalkGrid::Build(vertices, b, share);
        w->spot = w->grid.FindSpot();
    }
    if (camera.present && camera.hasRest) {
        float at[3], q[4];
        GsCameraRestPoseRub(camera, at, q);
        const float look[3] = {-2.0f * (q[0] * q[2] + q[3] * q[1]), -2.0f * (q[1] * q[2] - q[3] * q[0]),
                               -1.0f + 2.0f * (q[0] * q[0] + q[1] * q[1])};
        const GsWalkGrid::Spot own = w->grid.SpotAt(at, look);
        if (own.valid) { w->spot = own; return w; }  // as the author left it, facing included
    }
    if (!w->spot.valid) return nullptr;
    // Forward has to lead somewhere: turn to the nearest direction with three eye heights to walk.
    for (int k = 0; k <= 12; k++) {
        GsWalkGrid::Spot to = w->spot;
        to.yaw += (float)((k + 1) / 2) * (k % 2 ? 1.0f : -1.0f) * kPi / 12.0f;
        GsRoamer r;
        r.Enter(w->grid, to);
        GsRoamInput in;
        in.forward = 1.0f;
        in.yaw = to.yaw;
        for (int i = 0; i < 60; i++) r.Step(w->grid, in, 1.0f / 30.0f);
        const float dx = r.Eye()[0] - to.eye[0], dz = r.Eye()[2] - to.eye[2];
        if (-std::sin(to.yaw) * dx - std::cos(to.yaw) * dz < 3.0f * w->grid.EyeHeight()) continue;
        w->spot = to;
        break;
    }
    return w;
}

void GsRoamer::Grow(float factor) {
    if (factor > 0.0f) size_ = std::max(0.5f, std::min(8.0f, size_ * factor));
}

void GsRoamer::Enter(const GsWalkGrid& grid, const GsWalkGrid::Spot& spot) {
    for (int k = 0; k < 3; k++) eye_[k] = spot.eye[k];
    vel_[0] = vel_[1] = lift_ = fall_ = 0.0f;
    going_ = false;
    size_ = 1.0f;
    yaw_ = spot.yaw;
    pitch_ = 0.0f;
    metre_ = grid.EyeHeight() / kGsRoamEyeM;
    ground_ = spot.eye[1] - grid.EyeHeight();
    yaw_ = spot.yaw;
    pitch_ = 0.0f;
    float y;
    if (Ground(grid, y)) ground_ = y;  // stand still from the first frame
    eye_[1] = ground_ + grid.EyeHeight();
    near_ = NearDepth(grid);
}

bool GsRoamer::Blocked(const GsWalkGrid& g, float x, float feetY, float z) const {
    const float e = g.EyeHeight() * size_, r = kBodyRadius * e;
    int low = 0;
    for (float h = kStep + 0.1f; h <= kHead; h += 0.1f) {
        for (int k = 0; k < 9; k++) {
            const float a = 0.25f * kPi * (float)k, rr = k == 8 ? 0.0f : r;
            if (!g.Solid(x + rr * std::cos(a), feetY + h * e, z + rr * std::sin(a))) continue;
            if (h > kLow || ++low >= kLowCells) return true;
        }
    }
    return false;
}

bool GsRoamer::Steep(const GsWalkGrid& g, float up[2]) const {
    // Follow the ground for one eye height in eight directions. Over that distance a stair
    // or a tuft of grass is not a slope. Measured on the ground's heights: single gaussians
    // face every way.
    const float e = g.EyeHeight() * size_;
    const int n = std::max(1, (int)std::lround(e / g.Resolution()));
    float rise[8];
    up[0] = up[1] = 0.0f;
    for (int k = 0; k < 8; k++) {
        const float dx = std::cos(0.25f * kPi * (float)k), dz = std::sin(0.25f * kPi * (float)k);
        float y = ground_;
        for (int i = 0; i <= n; i++) {
            const float x = eye_[0] + dx * e * (float)i / (float)n, z = eye_[2] + dz * e * (float)i / (float)n;
            if (g.Solid(x, y + kStep * e, z)) break;  // a wall, which Blocked() stops at
            float f;
            if (g.FloorBelow(x, y + kStep * e, z, 2.0f * e, f)) y = f;
        }
        rise[k] = std::max(0.0f, y - ground_) / e;
        up[0] += rise[k] * dx;
        up[1] += rise[k] * dz;
    }
    const float l = std::sqrt(up[0] * up[0] + up[1] * up[1]);
    if (!(l > 1e-3f)) return false;
    up[0] /= l;
    up[1] /= l;
    // The steepest three in a row, so one odd cell decides nothing. A plane has
    // (1 + 2 cos 45) / 3 of its slope there.
    float most = 0.0f;
    for (int k = 0; k < 8; k++) most = std::max(most, (rise[k] + rise[(k + 1) % 8] + rise[(k + 7) % 8]) / 3.0f);
    return most > 0.805f * kMaxSlope;
}

bool GsRoamer::Ground(const GsWalkGrid& g, float& outY) const {
    // Averaged, because a scan's floor is rough.
    const float e = g.EyeHeight() * size_;
    float sum = 0.0f;
    int hits = 0;
    for (int i = 0; i < 9; i++) {
        const float a = 0.25f * kPi * (float)i, rr = i == 8 ? 0.0f : kBodyRadius * e;
        float y;
        if (g.FloorBelow(eye_[0] + rr * std::cos(a), ground_ + lift_ + kStep * e, eye_[2] + rr * std::sin(a), lift_ + 6.0f * e, y)) {
            sum += y;
            hits++;
        }
    }
    outY = hits ? sum / (float)hits : 0.0f;
    return hits >= 5;
}

float GsRoamer::NearDepth(const GsWalkGrid& g) const {
    // A fan over the picture; the second nearest depth, so one stray cell decides nothing.
    float q[4];
    GsQuatFromYawPitch(yaw_, pitch_, q);
    constexpr int kCols = 9, kRows = 5;
    float d[kCols * kRows];
    const float reach = 2.0f * kFocusM / kGsRoamEyeM * g.EyeHeight() * size_;
    for (int j = 0; j < kRows; j++) {
        for (int i = 0; i < kCols; i++) {
            float v[3] = {0.75f * ((float)i / 4.0f - 1.0f), 0.42f * (1.0f - (float)j / 2.0f), -1.0f};
            const float n = 1.0f / std::sqrt(v[0] * v[0] + v[1] * v[1] + 1.0f);
            for (float& c : v) c *= n;
            const float tx = 2 * (q[1] * v[2] - q[2] * v[1]), ty = 2 * (q[2] * v[0] - q[0] * v[2]),
                        tz = 2 * (q[0] * v[1] - q[1] * v[0]);
            const float dir[3] = {v[0] + q[3] * tx + q[1] * tz - q[2] * ty, v[1] + q[3] * ty + q[2] * tx - q[0] * tz,
                                  v[2] + q[3] * tz + q[0] * ty - q[1] * tx};
            d[j * kCols + i] = g.Ray(eye_, dir, reach) * n;  // depth, not distance
        }
    }
    std::nth_element(d, d + 1, d + kCols * kRows);
    return std::max(0.05f * g.EyeHeight() * size_, d[1]);
}

bool GsRoamer::WalkTo(const GsWalkGrid& g, float x, float y, float aspect, bool fast) {
    if (!g.Valid()) return false;
    const float t = std::tan(0.5f * kGsRoamVFovDeg * kPi / 180.0f);
    float v[3] = {x * t * aspect, y * t, -1.0f}, q[4];
    const float n = 1.0f / std::sqrt(v[0] * v[0] + v[1] * v[1] + 1.0f);
    for (float& c : v) c *= n;
    GsQuatFromYawPitch(yaw_, pitch_, q);
    const float tx = 2 * (q[1] * v[2] - q[2] * v[1]), ty = 2 * (q[2] * v[0] - q[0] * v[2]),
                tz = 2 * (q[0] * v[1] - q[1] * v[0]);
    const float dir[3] = {v[0] + q[3] * tx + q[1] * tz - q[2] * ty, v[1] + q[3] * ty + q[2] * tx - q[0] * tz,
                          v[2] + q[3] * tz + q[0] * ty - q[1] * tx};
    const float reach = 80.0f * g.EyeHeight() * size_, d = g.Ray(eye_, dir, reach);
    if (!(d < reach)) return false;
    goal_[0] = eye_[0] + dir[0] * d;
    goal_[1] = eye_[2] + dir[2] * d;
    going_ = true;
    goFast_ = fast;
    turn_ = still_ = 0.0f;
    left_ = 1.0e30f;
    return true;
}

void GsRoamer::Follow(const GsWalkGrid& g, GsRoamInput& in, float dt) {
    if (!going_ || !(dt > 0.0f)) return;
    dt = std::min(0.1f, dt);
    const float e = g.EyeHeight() * size_;
    const float dx = goal_[0] - eye_[0], dz = goal_[1] - eye_[2], left = std::sqrt(dx * dx + dz * dz);
    const bool own = in.forward != 0.0f || in.right != 0.0f || in.up != 0.0f ||
                     std::fabs(in.yaw - yaw_) > 1e-4f || std::fabs(in.pitch - pitch_) > 1e-4f;
    if (own || left < 0.3f * e) { going_ = false; return; }

    float to = std::remainder(std::atan2(-dx, -dz) - in.yaw, 2.0f * kPi);
    // At most a quarter turn a second, starting and ending gently.
    const float rate = std::max(-0.5f * kPi, std::min(0.5f * kPi, 3.0f * to));
    turn_ += (rate - turn_) * (1.0f - std::exp(-dt / 0.1f));
    const float step = turn_ * dt;
    in.yaw += std::fabs(step) > std::fabs(to) && step * to > 0.0f ? to : step;
    // Turn first, then go; slower for the last steps.
    in.forward = std::max(0.0f, std::cos(to)) * std::min(1.0f, 0.2f + left / (1.5f * e));
    in.fast = goFast_;
    const bool facing = std::fabs(to) < 0.5f;
    // Not up against something: a surface that close fills the view and strains the eyes.
    // The middle of three rays, so a door's frame or a twig beside the way does not count.
    if (facing) {
        float a[3];
        for (int i = 0; i < 3; i++) {
            const float side = in.yaw + to + 0.25f * (float)(i - 1);
            const float ahead[3] = {-std::sin(side), 0.0f, -std::cos(side)};
            a[i] = g.Ray(eye_, ahead, e);
        }
        std::sort(a, a + 3);
        if (a[1] < 0.75f * e) { going_ = false; in.forward = 0.0f; return; }
    }
    still_ = facing && left_ - left < 0.15f * kGsRoamSpeed * e * dt ? still_ + dt : 0.0f;
    left_ = left;
    if (still_ > 0.6f) { going_ = false; in.forward = 0.0f; }
}

void GsRoamer::Step(const GsWalkGrid& g, const GsRoamInput& in, float dt) {
    if (!g.Valid()) return;
    dt = std::max(0.0f, std::min(0.1f, dt));
    const float e = g.EyeHeight() * size_;
    yaw_ = in.yaw;
    pitch_ = in.pitch;

    // Walking keeps to the horizontal, wherever the user looks.
    const float speed = kGsRoamSpeed * e * (in.fast ? 3.0f : 1.0f);
    const float sy = std::sin(yaw_), cy = std::cos(yaw_);
    float f = in.forward, r = in.right;
    const float len = std::sqrt(f * f + r * r);
    if (len > 1.0f) { f /= len; r /= len; }
    const float want[2] = {(-sy * f + cy * r) * speed, (-cy * f - sy * r) * speed};
    const float k = 1.0f - std::exp(-dt / 0.12f);
    for (int a = 0; a < 2; a++) vel_[a] += (want[a] - vel_[a]) * k;
    lift_ = std::max(0.0f, std::min(60.0f * e, lift_ + in.up * speed * dt));

    // On ground too steep to climb only the part of the movement that is not uphill is left.
    float up[2];
    if (lift_ == 0.0f && (vel_[0] != 0.0f || vel_[1] != 0.0f) && Steep(g, up)) {
        const float climb = vel_[0] * up[0] + vel_[1] * up[1];
        if (climb > 0.0f) for (int a = 0; a < 2; a++) vel_[a] -= climb * up[a];
    }

    // One axis at a time, in steps no longer than a voxel, so a wall is slid along and
    // never stepped through. Someone already inside something may walk out.
    const float feet = ground_ + lift_;
    const bool stuck = Blocked(g, eye_[0], feet, eye_[2]);
    const float dist = std::sqrt(vel_[0] * vel_[0] + vel_[1] * vel_[1]) * dt;
    const int steps = std::max(1, (int)std::ceil(dist / g.Resolution()));
    for (int s = 0; s < steps; s++) {
        for (int a = 0; a < 2; a++) {
            const float move = vel_[a] * dt / (float)steps;
            const float nx = eye_[0] + (a == 0 ? move : 0.0f), nz = eye_[2] + (a == 1 ? move : 0.0f);
            if (!stuck && Blocked(g, nx, feet, nz)) { vel_[a] = 0.0f; continue; }
            eye_[0] = nx;
            eye_[2] = nz;
        }
    }

    // Caught on an edge, such as a door's frame: slip sideways when it is open just beside.
    const float wish = std::sqrt(want[0] * want[0] + want[1] * want[1]);
    const float along = wish > 0.0f ? (vel_[0] * want[0] + vel_[1] * want[1]) / wish : 0.0f;
    if (!stuck && wish > 0.0f && along < 0.3f * wish) {
        const float d[2] = {want[0] / wish, want[1] / wish}, ahead = 0.25f * e;
        for (int i = 2; i <= 9; i++) {
            const float off = 0.0125f * e * (float)i * (i % 2 ? -1.0f : 1.0f) * 2.0f;
            const float x = eye_[0] - d[1] * off, z = eye_[2] + d[0] * off;
            if (Blocked(g, x, feet, z) || Blocked(g, x + d[0] * ahead, feet, z + d[1] * ahead)) continue;
            const float t = std::min(1.0f, 0.5f * wish * dt / std::fabs(off));
            const float sx = eye_[0] - d[1] * off * t, sz = eye_[2] + d[0] * off * t;
            if (!Blocked(g, sx, feet, sz)) { eye_[0] = sx; eye_[2] = sz; }
            break;
        }
    }

    const float metre = metre_ * size_;
    // With no ground in reach (a hole, the edge of the scan) the walker stays level.
    float y;
    if (Ground(g, y)) {
        float to = y - ground_;
        if (lift_ > 0.0f) {
            // Flying keeps its altitude, whatever passes below, a roof as well.
            const float air = std::min(to, lift_);
            ground_ += air;
            lift_ -= air;
            to -= air;
        }
        if (to > 0.0f) {
            fall_ = 0.0f;
            ground_ += std::min(kRise * e * dt * (in.fast ? 3.0f : 1.0f), to * (1.0f - std::exp(-dt / 0.15f)));
        } else if (fall_ > 0.0f || (to < -kStep * e && lift_ == 0.0f)) {
            // Off an edge: a real fall, in the scene's metres. In the air (lift) nobody falls.
            fall_ += kGravity * metre * dt;
            ground_ += std::max(to, -fall_ * dt);
            if (-to <= fall_ * dt) fall_ = 0.0f;
        } else {
            ground_ += to * (1.0f - std::exp(-dt / 0.08f));  // down a slope or a stair
        }
    } else {
        fall_ = 0.0f;
    }
    eye_[1] = ground_ + e + lift_;

    // Something close takes depth away quickly; it comes back slowly.
    const float near = NearDepth(g);
    near_ *= std::exp(std::log(near / near_) * (1.0f - std::exp(-dt / (near < near_ ? 0.05f : 0.5f))));
}

float GsRoamer::Convergence() const { return kFocusM * metre_ * size_; }

GsRoamRig GsRoamer::Rig(float H, float N) const {
    GsRoamRig rig;
    for (int k = 0; k < 3; k++) rig.position[k] = eye_[k];
    GsQuatFromYawPitch(yaw_, pitch_, rig.rotation);
    rig.convergence = Convergence();
    rig.verticalFov = kGsRoamVFovDeg * kPi / 180.0f;
    if (!(H > 0.0f)) H = 0.2f;
    if (!(N > 0.0f)) N = 0.5f;
    // A camera at the walker's own scale: a metre of the user's is a metre of the scene's,
    // where the eye stands 1.6 m up. The display's plane stays 2 m ahead, so nothing
    // moves in depth because the view does. Two eyes b apart then see infinity
    // b H / (2 tan(fov/2) focus) apart on the display; the comfort limit bounds that, and
    // what is close in front of the display bounds it further.
    const float window = 2.0f * std::tan(0.5f * rig.verticalFov) * rig.convergence;  // the display's height in the scene
    const float metre = rig.convergence / kFocusM;
    float share = metre * H / window;  // of the eyes' distance, at infinity
    share = std::min(share, std::min(1.0f, GsComfortFarDioptres(N) * N));
    const float cross = rig.convergence / near_ - 1.0f;
    if (cross * share > kNearIpd) share = kNearIpd / cross;
    rig.eyeScale = share * window / H;
    return rig;
}
