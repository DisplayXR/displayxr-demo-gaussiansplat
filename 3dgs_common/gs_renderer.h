// Copyright 2025, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  3DGS renderer — embedded compute pipeline for Gaussian splatting
 *
 * Manages 8 compute shaders (precomp_cov3d, preprocess, prefix_sum,
 * preprocess_sort, hist, sort, tile_boundary, render) to splat Gaussians
 * loaded from a .ply file.  Renders to an internal UNORM storage image,
 * then copies to the swapchain viewport region.
 *
 * GsRenderer manages its own command buffers because the 3DGS pipeline
 * requires a CPU readback between preprocess and sort stages.
 */

#pragma once

#include <vulkan/vulkan.h>
#include <string>
#include <cstdint>
#include <vector>
#include "gs_perf_knobs.h"
#include "gs_render_quality.h"
#include "gs_reveal.h"      // GsRevealBlock
#include "gs_vulkan_utils.h"
#include "gs_scene_loader.h"
#include "gs_camera_rig.h"  // GsSceneMeasurements
#include "gs_scene_fit.h"   // GsFitBounds  // GsVertex (used by filterFloaters signature)
#include "gs_raycast.h"     // GsSplatRayCaster (depth-aware cursor)
#include "gs_scene_prepare.h" // GsPreparedScene, GsPickData

#include <memory>

struct GsRenderer {
    // Initialize with the OpenXR runtime's Vulkan resources.
    bool init(VkInstance instance,
              VkPhysicalDevice physicalDevice,
              VkDevice device,
              VkQueue queue,
              uint32_t queueFamilyIndex,
              uint32_t renderWidth,
              uint32_t renderHeight);

    // Load a scene file synchronously, on the render thread: prepareScene() +
    // beginAdopt() + adoptStep() in one call. Kept for the MCP tool, deterministic
    // runs and tests; the legs load through GsLoadQueue (gs_load_queue.h).
    bool loadScene(const char* plyPath);

    // ── Loading in two halves (gs_scene_prepare.h, gs_load_queue.h) ──────────
    // 1. prepareScene(), ANY thread: parse + every CPU derivation, into a
    //    GsPreparedScene. `config` is prepareConfig() of the renderer that will
    //    adopt it, taken on the render thread. Null on failure, with `error` set.
    // 2. beginAdopt() + adoptStep(), render thread, outside a frame: upload the
    //    vertices into a new buffer, at most `byteBudget` bytes a call, while the old
    //    scene keeps rendering (unless the memory rule frees it first:
    //    GsKeepOldSceneWhileLoading), then swap the new scene in. adoptStep: 1 = the
    //    new scene is loaded, 0 = call again (next frame), -1 = failed
    //    (lastLoadError()). A failure before the swap leaves the old scene. abortAdopt()
    //    drops an adoption in progress; cleanup() does too.
    GsPrepareConfig prepareConfig() const;
    static std::unique_ptr<GsPreparedScene> prepareScene(const char* path, const GsPrepareConfig& config,
                                                         std::string* error = nullptr);
    bool beginAdopt(std::unique_ptr<GsPreparedScene> prepared);
    int adoptStep(uint64_t byteBudget);
    void abortAdopt();
    bool adopting() const { return adoptScene_ != nullptr; }
    //! About what the loaded scene holds on the GPU (0: none).
    uint64_t sceneGpuBytes() const;

    // Load a debug scene: single red splat at the given position/radius.
    bool loadDebugScene(float x, float y, float z, float radius);

    // Returns true if a scene is currently loaded.
    bool hasScene() const;

    //! Leave the loaded scene out of the picture: renderEye() still draws the background
    //! (and the backdrop wall when it is on) but no splat, and pickGaussian() hits
    //! nothing. The scene stays loaded, so showing it again costs nothing. GsLoadQueue
    //! sets it while another scene loads (gs_load_wait.h).
    void setSceneHidden(bool hidden) { sceneHidden_ = hidden; }
    bool sceneHidden() const { return sceneHidden_; }
    //! Draw the scene part-way through its reveal (gs_reveal.h) from the next renderEye() on;
    //! nullptr: as it is. The block is copied. GsLoadQueue::UpdateReveal sets it every frame.
    void setReveal(const GsRevealBlock* block)
    {
        revealOn_ = block != nullptr && block->amount < 1.0f;
        if (revealOn_) reveal_ = *block;
    }
    bool revealing() const { return revealOn_; }

    // Returns the loaded scene file path.
    const std::string& scenePath() const;

    //! One-line reason the last loadScene() returned false (empty after a
    //! success). Never a crash substitute for logging: the caller is expected
    //! to surface this to the user, since a chrome-free transparent window has
    //! no other way to say why nothing appeared.
    const std::string& lastLoadError() const { return lastLoadError_; }

    //! The recording camera the CURRENT scene declared, or a default-constructed
    //! (`present == false`) one when it declared none. Only a SOG bundle with a
    //! `camera` block fills it; its presence is what selects the viewer's
    //! camera rig. Valid from the moment loadScene() returns until the next load.
    const GsSceneCamera& sceneCamera() const { return sceneCamera_; }

    //! What the current cloud says about itself — recovered intrinsics and
    //! median-disparity depth — measured before decimation. Feeds the camera
    //! rig's waterfall; `valid == false` when nothing could be measured.
    //! Where the DISPLAY rig should centre, and how big the subject is, from
    //! the shared scene-fit module. Measured once at load (see the note at
    //! the call site); `valid == false` when there was nothing to measure.
    const GsFitBounds& fitBounds() const { return fitBounds_; }

    //! The same, computed the way THIS leg historically did it — the
    //! `--fit=legacy` A/B. Equal to fitBounds() on the compute leg; the
    //! [5%, 95%] percentile box on the graphics leg.
    const GsFitBounds& fitBoundsLegacy() const { return fitBoundsLegacy_; }

    const GsSceneMeasurements& sceneMeasurements() const { return sceneMeasurements_; }

    //! Median-disparity depth in metres, 0 when unknown. Shorthand for the
    //! field of sceneMeasurements() the rig uses most.
    float sceneMedianForwardDepthM() const { return sceneMeasurements_.medianDepthM; }

    // Returns the number of Gaussians in the loaded scene.
    uint32_t gaussianCount() const;

    // Raycast pick: find the nearest visible gaussian along a ray.
    // Returns true if a hit was found, with the gaussian center written to hitPos.
    // When viewMatrix != nullptr and clipNear/clipFar > 0, candidates whose
    // view-space forward depth (dot(center - eye, viewForward)) falls outside
    // [clipNear, clipFar] are rejected — the SAME visibility window the renderer
    // clips to (see renderEye), so splats clipped in front of the near plane (or
    // behind the far plane in foreground mode) can never be picked/recentered.
    // viewMatrix is the column-major world->view matrix used to build the ray.
    bool pickGaussian(const float rayOrigin[3], const float rayDir[3],
                      float hitPos[3], float maxDistance = 100.0f,
                      const float viewMatrix[16] = nullptr,
                      float clipNear = 0.0f, float clipFar = 0.0f) const;

    // Depth-aware cursor (XR_DXR_cursor_depth): arm BEFORE loadScene() and each
    // load hands its CPU vertex copy (which it would otherwise drop after the
    // upload) to a worker that builds the splat ray cast — the cursor's depth
    // source (gs_raycast.h). Unlike pickGaussian, which returns the splat
    // CENTRE nearest the ray, it returns where the front-to-back composite
    // turns opaque: the surface the viewer sees. Off (default) = no extra
    // memory and no work.
    void setCursorRayCast(bool on) { cursorRayCast_ = on; }
    const GsSplatRayCaster& rayCaster() const { return rayCaster_; }

    // World-space axis-aligned bounding box of loaded splat centers.
    // Returns false if no scene is loaded; otherwise writes min/max xyz.
    bool getSceneBBox(float outMin[3], float outMax[3]) const;

    // Find the display yaw (radians, around world +Y) that maximises the
    // opacity-weighted mass of gaussians in front of the viewer. Tests
    // numCandidates evenly-spaced yaws from 0 to 2π. Used by demos for
    // initial framing so the user starts facing the captured side of the
    // object rather than its back.
    //
    // displayCenter[3] = world position of the display rig (typically the
    //                    robust scene centroid).
    // viewerOffsetLocal[3] = viewer position in display-local coords (e.g.
    //                       {0, 0.1, 0.6} matching nominalViewer).
    // Returns 0.0 if no scene is loaded.
    float findBestYaw(const float displayCenter[3],
                      const float viewerOffsetLocal[3],
                      uint32_t numCandidates = 8) const;


    // Robust scene centroid + per-axis extent, excluding outlier gaussians.
    // For each axis, takes the positions at the loPct / hiPct quantiles
    // (e.g. 0.05 / 0.95) and returns center = midpoint, extent = hi − lo.
    // Splat PLYs commonly contain stray gaussians far from the main cluster;
    // a raw AABB is dominated by them. Percentile trimming matches what
    // mature splat viewers do for auto-framing.
    // Returns false if no scene is loaded.
    bool getRobustSceneBounds(float loPct, float hiPct,
                              float outCenter[3], float outExtent[3]) const;

    // Render one eye's view to a region of a Vulkan swapchain image.
    // Manages its own command buffers internally (allocate, record, submit, wait).
    // viewMatrix and projMatrix are column-major float[16].
    // transparentBg=true makes the render shader output premultiplied alpha
    // (1 - T) so background-uncovered pixels are 0 — the runtime then strips
    // them on the chroma-key pass for desktop see-through.
    // clipNearViewSpace>0 culls splats whose view-space forward distance is LESS
    // than it (near plane: hide content popping toward the viewer). 0=off.
    // clipFarViewSpace>0 culls splats whose view-space forward distance exceeds
    // it (foreground-only mode: hide content behind the display plane). 0=off.
    // NOTE: this splat rasterizer does NOT clip against the projection matrix's
    // near/far planes (only ndc.xy + p_view.z are used downstream), so geometric
    // near/far clipping MUST come through these explicit view-space culls.
    // clipFadeFrac>0 softens the NEAR cut into an opacity rolloff over the band
    // [clipNearViewSpace, clipNearViewSpace*(1+frac)] instead of a hard discard,
    // removing the pop as a splat center crosses the near plane. 0=hard near cut.
    // The FAR cut is always hard (no fade) regardless of clipFadeFrac.
    // Frame bracket, API-compatible with GsAdrenoRenderer's per-frame ring so
    // the desktop legs can bracket their views the same way whichever renderer
    // gs_renderer_select.h picked. No-ops here: this compute compositor reads
    // the prefix-sum total back mid-eye to size its sort, so it cannot batch a
    // frame into one submit without moving that sizing onto the GPU
    // (indirect dispatch) — a separate change. It is the desktop-x64 default;
    // Adreno / Apple Silicon / Windows-on-ARM / Linux use GsAdrenoRenderer.
    bool beginFrame() { return true; }
    void endFrame() {}

    void renderEye(VkImage swapchainImage,
                   VkFormat swapchainFormat,
                   uint32_t imageWidth,
                   uint32_t imageHeight,
                   uint32_t viewportX,
                   uint32_t viewportY,
                   uint32_t viewportWidth,
                   uint32_t viewportHeight,
                   const float viewMatrix[16],
                   const float projMatrix[16],
                   bool transparentBg = false,
                   float clipNearViewSpace = 0.0f,
                   float clipFarViewSpace = 0.0f,
                   float clipFadeFrac = 0.0f);

    // ── Pre-cull silhouette coverage (#112, XR_DXR_depth_budget v4) ──────
    //
    // A small occupancy raster of where this scene's gaussians land on screen
    // **as they would render at UNRESTRICTED rear-depth budget** — i.e. with
    // the far cull (clipFarViewSpace) taken out of the picture. It is written
    // by the preprocess compute stage, before that cull, so it costs no extra
    // dispatch, no second sort and no second render pass.
    //
    // It exists because the depth-budget content MASK must not be derived from
    // the rendered alpha. Here the far clip is a per-splat cull in preprocess,
    // so the rendered silhouette is a smooth monotone function of the budget
    // the runtime published last frame; feeding that back as the runtime's
    // analysis ROI makes the rear clip oscillate (#112, runtime#1470). The
    // app's click-through window region keeps using the CLIPPED alpha — that
    // one really is a visual clip — and only the budget mask comes from here.
    //
    // Armed per session, not per frame: a source that switched rasterisation
    // when the clip engaged would jitter on its own. Unarmed, the shader takes
    // one uniform branch per gaussian and writes nothing.
    void setSilhouetteCoverage(bool on) { silhouetteOn_ = on; }

    //! The backdrop wall behind an object scene (gs_backdrop.h): drawn under the
    //! splats in opaque mode while on. The leg turns it on under the display rig
    //! and off for the camera rig (a photo-lifted scene fills the frame itself);
    //! renderEye's transparentBg always turns it off. Off by default.
    void setBackdrop(bool on) { backdropOn_ = on; }
    //! 0..1: the wall faded toward black (a viewpoint move across rig types).
    void setBackdropStrength(float s) { backdropStrength_ = s; }
    //! The tint the loaded scene's wall uses (display-referred sRGB, 0..1).
    const float* backdropTint() const { return backdropTint_; }
    bool silhouetteCoverage() const { return silhouetteOn_; }
    //! API parity with GsAdrenoRenderer::setHonorTransparentBg. This renderer
    //! always honours `transparentBg` (render.comp writes alpha 1 when opaque),
    //! so it is a no-op here.
    void setHonorTransparentBg(bool) {}
    //! API parity with GsAdrenoRenderer::setSwapchainMutableFormat (#143).
    //! This renderer keeps its blit transfer, so it is a no-op here.
    void setSwapchainMutableFormat(bool) {}
    uint32_t silhouetteCoverageWidth() const { return coverageW_; }
    uint32_t silhouetteCoverageHeight() const { return coverageH_; }

    // Read the accumulated coverage and clear it for the next frame, in one
    // submission. `out` is resized to width*height bytes, row-major, TOP-LEFT
    // origin, nonzero = covered — the exact shape dxr::ContentMaskFromCoverage
    // takes. Because the clear is part of the same readback, the image holds
    // the UNION over every renderEye call since the last read: call this once
    // per frame, after the last view. Returns false when no scene is loaded or
    // the coverage was never armed (chain no mask then; the runtime falls back
    // to the clip-independent XrContentBoundsDXR rect).
    //
    // Synchronises with the GPU. That is free on this renderer (renderEye
    // already wait-idles twice per eye) and NOT free on GsAdrenoRenderer,
    // whose frame ring it collapses — which is why nothing calls it unless the
    // app actually needs a mask.
    bool readSilhouetteCoverage(std::vector<uint8_t>& out);

    // Render-scale: run the entire compute pipeline (projection, tile grid,
    // sort, per-pixel composite) at scale*viewport dims, then upscale-blit the
    // result to the full viewport. Splats are soft so moderate downscale costs
    // little visually, while it cuts the per-pixel render cost AND shrinks the
    // tile grid → fewer (gaussian,tile) instances → less sort/preSort work.
    // 1.0 = native (default, desktop). Clamped to (0.05, 1.0].
    void setRenderScale(float s) { renderScale_ = (s > 0.05f && s <= 1.0f) ? s : 1.0f; }
    float renderScale() const { return renderScale_; }

    //! Render quality (gs_render_quality.h): under Balanced / Performance the
    //! scale comes from each view's size instead of renderScale_. Read per
    //! renderEye; nothing is re-created (renderImage_ and the tile grid are
    //! sized to the full view). DXR_GS_SCALE, when set, wins. Default Full,
    //! which keeps renderScale_ (1 unless DXR_GS_SCALE / setRenderScale).
    void setRenderQuality(GsRenderQuality q) { quality_ = q; }
    GsRenderQuality renderQuality() const { return quality_; }
    //! The scale the last renderEye() rendered at (1 before the first).
    float lastRenderScale() const { return lastScale_; }

    // Load-time opacity cull: drop gaussians whose (already sigmoid'd) opacity is
    // below this before upload. Near-transparent splats still expand into
    // (gaussian,tile) fragments that get sorted + composited every eye but
    // contribute almost nothing — culling them cuts preprocess + sort + render
    // together (the GPU-bound cost on mobile). 0 = off (keep all). Must be set
    // BEFORE loadScene(). Typical 0.02–0.1.
    void setCullMinOpacity(float a) { cullMinOpacity_ = (a >= 0.0f && a < 1.0f) ? a : 0.0f; }
    float cullMinOpacity() const { return cullMinOpacity_; }

    // Load-time decimation: keep ~this fraction of gaussians (hash-selected so
    // it's uniform regardless of file ordering), dropping the rest before
    // upload. Unlike the opacity cull this works on dense OPAQUE scenes (e.g.
    // butterfly.spz, ~all splats >0.1 opacity) where opacity culling drops
    // nothing — it cuts the gaussian count, hence the (gaussian,tile) fragment
    // count, hence preprocess + sort + composite, ~linearly. Splats are soft so
    // moderate decimation thins gracefully. 1.0 = off. Set BEFORE loadScene().
    void setKeepFraction(float f) { cullKeepFrac_ = (f > 0.05f && f <= 1.0f) ? f : 1.0f; }
    float keepFraction() const { return cullKeepFrac_; }

    // Clean up all resources.
    void cleanup();

    ~GsRenderer();

private:
    // ── Core Vulkan handles (not owned, from OpenXR runtime) ─────────────
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physDevice_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool cmdPool_ = VK_NULL_HANDLE;
    uint32_t queueFamily_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t subgroupSize_ = 32;
    float renderScale_ = 1.0f;      // see setRenderScale()
    GsRenderQuality quality_ = GsRenderQuality::Full;  // see setRenderQuality()
    float lastScale_ = 1.0f;
    float loggedScale_ = -1.0f;
    GsRenderQuality loggedQuality_ = GsRenderQuality::Full;
    float resolveRenderScale(uint32_t viewW, uint32_t viewH);
    float cullMinOpacity_ = 0.0f;   // see setCullMinOpacity()
    float cullKeepFrac_ = 1.0f;     // see setKeepFraction()

    // Resolved DXR_GS_* levers (gs_perf_knobs.h), read once in init(). The
    // three setters above stay authoritative when a caller uses them — init()
    // only seeds the fields from the environment, so an unset environment is
    // bit-identical to the historical defaults. Nothing per-frame ever touches
    // the environment.
    gsperf::Knobs knobs_;

    // ── One-shot DXR_GS_DUMP capture (see GsAdrenoRenderer for the rationale) ──
    GsBuffer dumpHost_;
    bool dumpDone_ = false;
    uint32_t dumpW_ = 0, dumpH_ = 0;

    // ── GPU timestamp profiling ──────────────────────────────────────────
    // Per-stage VkQueryPool timestamps around each renderEye dispatch group
    // (preprocess / prefix-sum / preprocess-sort / radix-sort / tile-boundary
    // / render / blit) to pinpoint where the per-eye GPU time goes. Logged
    // every kTsLogPeriod renderEye calls via GS_LOGI (logcat on Android,
    // stdout on desktop). timestampPeriod_ == 0 → timestamps unsupported on
    // this queue, profiling disabled.
    static constexpr uint32_t kNumTimestamps = 8;
    VkQueryPool tsPool_ = VK_NULL_HANDLE;
    float timestampPeriod_ = 0.0f;   // ns per tick (0 = unsupported)
    uint32_t tsValidBits_ = 0;       // valid high bits of the queue's timestamp
    uint64_t frameCounter_ = 0;

    bool initialized_ = false;
    bool sceneLoaded_ = false;
    bool sceneHidden_ = false;  // setSceneHidden()
    bool revealOn_ = false;     // setReveal()
    GsRevealBlock reveal_;
    std::string loadedScenePath_;
    std::string lastLoadError_;
    GsSceneCamera sceneCamera_;
    GsSceneMeasurements sceneMeasurements_;
    GsFitBounds fitBounds_;
    GsFitBounds fitBoundsLegacy_;
    uint32_t numGaussians_ = 0;
    bool backdropOn_ = false;
    float backdropStrength_ = 1.0f;
    float backdropTint_[3] = {0.5f, 0.5f, 0.5f};

    // ── Derived dimensions ───────────────────────────────────────────────
    uint32_t tileX_ = 0;     // ceil(width/16)
    uint32_t tileY_ = 0;     // ceil(height/16)
    uint32_t maxSortInstances_ = 0;  // grows on overflow via growSortBuffers()
    // Smallest grow capacity that failed to allocate this scene (0 = none).
    // A grow to this size or more is not retried (or re-logged) every frame;
    // reset on each createBuffers().
    uint64_t sortGrowFailedCap_ = 0;
    uint32_t numPrefixSumIter_ = 0;  // ceil(log2(numGaussians))

    // ── GPU Buffers (14 total) ───────────────────────────────────────────
    GsBuffer vertexBuffer_;         // N * 240 bytes
    GsBuffer cov3DBuffer_;          // N * 24 bytes
    GsBuffer uniformBuffer_;        // 176 bytes (host-visible)
    GsBuffer vertexAttrBuffer_;     // N * 64 bytes
    GsBuffer tileOverlapBuffer_;    // N * 4 bytes
    GsBuffer prefixSumPingBuffer_;  // N * 4 bytes
    GsBuffer prefixSumPongBuffer_;  // N * 4 bytes
    GsBuffer totalSumHostBuffer_;   // 4 bytes (host-visible)
    GsBuffer sortKeysEvenBuffer_;   // maxSort * 4 bytes (32-bit packed keys)
    GsBuffer sortKeysOddBuffer_;    // maxSort * 4 bytes
    GsBuffer sortValsEvenBuffer_;   // maxSort * 4 bytes
    GsBuffer sortValsOddBuffer_;    // maxSort * 4 bytes
    GsBuffer sortHistBuffer_;       // numWorkgroups * 256 * 4 bytes
    GsBuffer tileBoundaryBuffer_;   // tileX * tileY * 2 * 4 bytes

    // ── Internal render image ────────────────────────────────────────────
    GsImage renderImage_;  // R8G8B8A8_UNORM, width_ x height_
    GsImage swapScratch_;  // UNORM sibling of an sRGB swapchain (gsCmdBlitToSwapchain); empty otherwise

    // ── Pre-cull silhouette coverage (#112) ──────────────────────────────
    // ~1 texel per 16x16 render pixels, capped at 128 per side, so the stores
    // the preprocess shader does per gaussian stay the same order as the
    // (gaussian,tile) expansion the pipeline already pays for. ~8 KB.
    GsImage coverageImage_;   // R8_UINT, coverageW_ x coverageH_
    GsBuffer coverageHost_;   // host-visible readback staging, same size
    uint32_t coverageW_ = 0;
    uint32_t coverageH_ = 0;
    bool silhouetteOn_ = false;

    // ── Compute pipelines (8) ────────────────────────────────────────────
    VkPipeline pipePrecompCov3d_ = VK_NULL_HANDLE;
    VkPipeline pipePreprocess_ = VK_NULL_HANDLE;
    VkPipeline pipePreprocessReveal_ = VK_NULL_HANDLE;  // while a scene assembles (setReveal)
    VkPipeline pipePrefixSum_ = VK_NULL_HANDLE;
    VkPipeline pipePreprocessSort_ = VK_NULL_HANDLE;
    VkPipeline pipeHist_ = VK_NULL_HANDLE;
    VkPipeline pipeSort_ = VK_NULL_HANDLE;
    VkPipeline pipeTileBoundary_ = VK_NULL_HANDLE;
    VkPipeline pipeRender_ = VK_NULL_HANDLE;

    // ── Pipeline layouts ─────────────────────────────────────────────────
    VkPipelineLayout layoutPrecompCov3d_ = VK_NULL_HANDLE;
    VkPipelineLayout layoutPreprocess_ = VK_NULL_HANDLE;
    VkPipelineLayout layoutPrefixSum_ = VK_NULL_HANDLE;
    VkPipelineLayout layoutPreprocessSort_ = VK_NULL_HANDLE;
    VkPipelineLayout layoutHist_ = VK_NULL_HANDLE;
    VkPipelineLayout layoutSort_ = VK_NULL_HANDLE;
    VkPipelineLayout layoutTileBoundary_ = VK_NULL_HANDLE;
    VkPipelineLayout layoutRender_ = VK_NULL_HANDLE;

    // ── Descriptor set layouts ───────────────────────────────────────────
    VkDescriptorSetLayout dslPrecompCov3d_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslPreprocessSet0_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslPreprocessSet1_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslPrefixSum_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslPreprocessSort_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslHist_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslSort_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslTileBoundary_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslRenderSet0_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dslRenderSet1_ = VK_NULL_HANDLE;

    // ── Descriptor pool & sets ───────────────────────────────────────────
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;

    VkDescriptorSet dsPrecompCov3d_ = VK_NULL_HANDLE;
    VkDescriptorSet dsPreprocessSet0_ = VK_NULL_HANDLE;
    VkDescriptorSet dsPreprocessSet1_ = VK_NULL_HANDLE;
    VkDescriptorSet dsPrefixSum_ = VK_NULL_HANDLE;
    VkDescriptorSet dsPreprocessSort_ = VK_NULL_HANDLE;
    VkDescriptorSet dsHistEven_ = VK_NULL_HANDLE;
    VkDescriptorSet dsHistOdd_ = VK_NULL_HANDLE;
    VkDescriptorSet dsSortEvenToOdd_ = VK_NULL_HANDLE;
    VkDescriptorSet dsSortOddToEven_ = VK_NULL_HANDLE;
    VkDescriptorSet dsTileBoundary_ = VK_NULL_HANDLE;
    VkDescriptorSet dsRenderSet0_ = VK_NULL_HANDLE;
    VkDescriptorSet dsRenderSet1_ = VK_NULL_HANDLE;

    // ── Radix sort sizing ────────────────────────────────────────────────
    uint32_t numRadixSortBlocksPerWG_ = 256;  // Apple default
    uint32_t numSortWorkgroups_ = 0;

    // ── CPU pick data (compact: 20 bytes/gaussian) ─────────────────────
    std::vector<GsPickData> pickData_;

    // ── Depth-aware cursor ray cast (see setCursorRayCast) ───────────────
    bool cursorRayCast_ = false;
    GsSplatRayCaster rayCaster_;

    // Outlier-trimmed scene bbox (splat centers), cached at scene load.
    // Used per-eye to compute the linear 16-bit sort-depth quantization range
    // (see renderEye) — floaters outside it clamp to the range ends.
    float sceneBBoxMin_[3] = {0, 0, 0};
    float sceneBBoxMax_[3] = {0, 0, 0};
    bool sceneBBoxValid_ = false;

    // ── Private methods ──────────────────────────────────────────────────
    bool createPipelines();
    bool createBuffers();
    bool createDescriptorSets();
    // Reallocate sort buffers + sort histogram to hold at least requiredCapacity
    // tile fragments, and re-write the descriptor sets that bind them. Caller
    // must have wait-idled the queue. No-op (true) if requiredCapacity fits.
    // The new set is allocated beside the old one and swapped in only when
    // every buffer succeeded; on failure the old buffers, maxSortInstances_
    // and numSortWorkgroups_ are kept and it returns false, so the caller
    // must clamp the frame's fragment count to maxSortInstances_. Capacity
    // may also come back below requiredCapacity when it hits
    // maxSortCapacity().
    bool growSortBuffers(uint32_t requiredCapacity);
    // Largest sort capacity (elements) one sort buffer may hold: its byte
    // size must fit the device's maxStorageBufferRange, and the count must
    // fit the shaders' uint.
    uint64_t maxSortCapacity() const;
    void dispatchPrecompCov3d();
    // Record UNDEFINED -> clear-to-zero -> GENERAL for coverageImage_ into an
    // already-begun command buffer (the one-time post-load transition).
    void cmdInitCoverageImage(VkCommandBuffer cmd);
    void updateUniforms(const float viewMatrix[16], const float projMatrix[16],
                        uint32_t vpWidth, uint32_t vpHeight,
                        float clipNear = 0.0f, float clipFar = 0.0f,
                        float clipFadeFrac = 0.0f);
    void cleanupScene();

    // ── An adoption in progress (beginAdopt / adoptStep) ─────────────────
    std::unique_ptr<GsPreparedScene> adoptScene_;
    GsBuffer adoptVertex_;
    GsChunkedUpload adoptUpload_;
    bool commitAdopt();
};
