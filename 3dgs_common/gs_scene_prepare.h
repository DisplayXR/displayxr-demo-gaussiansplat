// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  A scene read and prepared off the render thread, waiting for its upload.
 *
 * A load is split in two (gs_load_queue.h):
 *   1. any thread: <Renderer>::prepareScene() reads and parses the file and does every
 *      CPU derivation the renderer needs (measurements, culls, the fit, the backdrop
 *      tint, the pick set or the centre arrays, the depth-quantisation box) into a
 *      GsPreparedScene. It touches no Vulkan object and no renderer member.
 *   2. render thread: <Renderer>::beginAdopt() + adoptStep() upload it into a new
 *      vertex buffer over a few frames while the old scene keeps rendering, then swap.
 *
 * The parts here are plain C++ (no Vulkan), so the memory rule is unit-tested.
 */
#pragma once

#include "gs_scene_loader.h"  // GsVertex, GsSceneCamera
#include "gs_camera_rig.h"    // GsSceneMeasurements
#include "gs_scene_fit.h"     // GsFitBounds

#include <cstdint>
#include <string>
#include <vector>

//! One splat of the compute renderer's CPU pick set (GsRenderer::pickGaussian).
struct GsPickData {
    float px, py, pz;   // world-space position
    float maxScale;      // max(sx, sy, sz) — sphere radius for ray test
    float opacity;       // for scoring (favor visible splats)
};

//! Which renderer a scene is prepared for: each keeps different CPU arrays.
enum class GsPrepareKind { Compute, Graphics };

//! What prepareScene() needs from the renderer that will adopt the scene, taken on the
//! render thread (<Renderer>::prepareConfig()) and copied to the worker.
struct GsPrepareConfig {
    GsPrepareKind kind = GsPrepareKind::Graphics;
    float cullMinOpacity = 0.0f;  // load-time opacity cull (0 = off)
    float keepFraction = 1.0f;    // load-time decimation (1 = keep all)
};

//! A scene read and prepared, not yet on the GPU. Plain CPU memory: it may be freed on
//! any thread.
struct GsPreparedScene {
    GsPrepareKind kind = GsPrepareKind::Graphics;
    std::string path;
    std::vector<GsVertex> vertices;  // after the culls; what the upload sends
    GsSceneCamera camera;
    GsSceneMeasurements measurements;
    GsFitBounds fitBounds;
    GsFitBounds fitBoundsLegacy;
    float backdropTint[3] = {0.5f, 0.5f, 0.5f};
    // The outlier-trimmed box the per-view sort depth is quantised over.
    float bboxMin[3] = {0, 0, 0};
    float bboxMax[3] = {0, 0, 0};
    bool bboxValid = false;
    // Compute renderer: the pick set (floaters trimmed).
    std::vector<GsPickData> pick;
    // Graphics renderer: the centres (auto-framing, robust bounds).
    std::vector<float> posX, posY, posZ;
    // getRobustSceneBounds() answers the legs ask for at every load, measured here so the
    // render thread does not sort the centres again (graphics renderer).
    struct RobustBounds {
        float loPct = 0.0f, hiPct = 0.0f;
        float center[3] = {0, 0, 0}, extent[3] = {0, 0, 0};
    };
    std::vector<RobustBounds> robust;

    uint64_t uploadBytes() const { return (uint64_t)vertices.size() * sizeof(GsVertex); }
};

//! Read and parse a scene file by its extension (.spz, .sog, else PLY) into `vertices`,
//! and its `camera` block (SOG only; cleared otherwise). False with `error` set on a
//! failure, a scene with no gaussians, or a cancel (GsLoadCancelScope; error
//! "cancelled"). Never throws.
bool GsParseSceneFile(const std::string& path, std::vector<GsVertex>& vertices, GsSceneCamera& camera,
                      std::string& error);

// ── Keep the old scene while the new one uploads? ─────────────────────────────
//
// The scene on screen stays there, and usable, until the new one is swapped in. While
// the new vertex buffer uploads, both live on the GPU (the new scene's other buffers
// are made only after the old ones are freed). On a memory-poor device that is too much,
// so the rule frees the old scene's GPU data first when
//
//     old scene's GPU bytes + new vertex bytes (+ the new CPU copy, where CPU and GPU
//     share one memory: Android)  >  the budget,
//
// budget = `fraction` of the largest device-local heap (Android 0.4, desktop 0.75;
// GsOldSceneBudgetFraction), and, where the free system memory is known (Linux and
// Android: MemAvailable), the new vertex bytes must also leave 512 MB of it free.
// The leg then shows the backdrop with "Loading..." until the new scene is on screen.
// A vertex buffer that still cannot be had with the old scene alive frees it and
// tries once more (the renderers do that themselves).
struct GsSceneMemory {
    uint64_t oldSceneGpuBytes = 0;  // 0: no scene on screen
    uint64_t newVertexBytes = 0;
    uint64_t newCpuBytes = 0;       // the prepared copy, counted only when `unified`
    uint64_t heapBytes = 0;         // largest DEVICE_LOCAL heap; 0 = unknown (no heap test)
    uint64_t availableBytes = 0;    // free system memory; 0 = unknown (no test)
    bool unified = false;           // CPU and GPU share one memory (Android)
};
constexpr uint64_t kGsMinFreeAfterUploadBytes = 512ull << 20;
double GsOldSceneBudgetFraction(bool unified);
//! True: upload the new scene with the old one still on screen.
bool GsKeepOldSceneWhileLoading(const GsSceneMemory& m);
//! Free system memory from /proc/meminfo (MemAvailable); 0 where unknown.
uint64_t GsAvailableSystemMemory();
