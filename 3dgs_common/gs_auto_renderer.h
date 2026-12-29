// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Run-time splat-renderer selection: one of the two renderers, chosen
 *         from the ACTUAL GPU once the VkPhysicalDevice is known.
 *
 * gs_renderer_select.h used to pick at COMPILE time from the CPU architecture.
 * That is the wrong key: the shipped Windows build is x64, and an x64 exe runs
 * under emulation on Windows-on-ARM, where the GPU is an Adreno. It got the
 * compute compositor there, the path gs_renderer_select.h itself calls
 * "exactly wrong" for a tile-based GPU. The compute dispatches monopolised the
 * GPU, the runtime's 60 Hz re-weave queued behind them, and head tracking and
 * the transparent-window silhouette fell out of step with the content. A
 * native ARM64 exe is not the way out: the (x64) runtime loads in-process.
 *
 * GsAutoRenderer owns exactly one of GsRenderer / GsAdrenoRenderer and forwards
 * the API the desktop legs use. The choice is made once, in init(), by
 * gsChooseRendererKindFor() (gs_renderer_choice.h):
 *
 *   1. DXR_GS_RENDERER=compute|graphics   (environment; A/B and escape hatch)
 *   2. the GPU lacks something the graphics renderer needs -> compute
 *      (gsGraphicsRendererMissing below names it in the log line)
 *   3. anything else -> graphics          (desktop GPUs included, since the
 *                                          measurement in gs_renderer_choice.h)
 *
 * If the graphics renderer's init() still fails, init() logs it and brings
 * the compute renderer up instead, so a device the capability check let
 * through never ends with no renderer at all.
 *
 * A compile-time pin (GS_RENDERER_GRAPHICS / GS_RENDERER_COMPUTE, i.e. CMake
 * -DGS_RENDERER=GRAPHICS|COMPUTE) bypasses this type altogether (see
 * gs_renderer_select.h), so a pinned build ignores the environment variable.
 *
 * One contract through the wrapper, whichever renderer is behind it:
 * renderEye()'s `transparentBg` decides the output alpha (false -> 1
 * everywhere, true -> coverage 1 - T). That is GsRenderer's native behaviour;
 * the graphics renderer only does it when asked (setHonorTransparentBg), so
 * init() asks. Without that an opaque-mode frame would carry coverage alpha
 * into a transparent-capable session and show the desktop through the gaps.
 *
 * Not used on Android (its harness includes gs_adreno_renderer.h directly).
 */
#pragma once

#include "gs_renderer.h"
#include "gs_adreno_renderer.h"
#include "gs_render_quality.h"
#include "gs_renderer_choice.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

//! The first thing `physicalDevice` lacks that the graphics renderer needs, or
//! nullptr when it has all of it. The graphics renderer needs, beyond what the
//! compute one does: R8G8B8A8_UNORM as a BLENDABLE colour attachment (the
//! splats are composited by the blend unit), sampled with LINEAR filtering and
//! as a blit source (the upscale onto the swapchain), and push constants big
//! enough for its draws. All of these are required by the Vulkan spec for that
//! format, so a conformant driver passes; the check is for the one that is not.
const char* gsGraphicsRendererMissing(VkPhysicalDevice physicalDevice);

//! Pick the renderer for this device. `envOverride` is the value of
//! DXR_GS_RENDERER (nullptr / empty / unrecognised = no override). `outWhy`
//! receives a one-line human-readable reason naming the device.
GsRendererKind gsChooseRendererKind(VkPhysicalDevice physicalDevice,
                                    const char* envOverride,
                                    std::string& outWhy);

struct GsAutoRenderer {
    // Chooses the renderer (see the file comment), then initialises it. Every
    // other method is a harmless no-op / default before it.
    bool init(VkInstance instance,
              VkPhysicalDevice physicalDevice,
              VkDevice device,
              VkQueue queue,
              uint32_t queueFamilyIndex,
              uint32_t renderWidth,
              uint32_t renderHeight);

    //! Which renderer init() chose. Compute before init().
    GsRendererKind kind() const { return kind_; }
    //! "Splat renderer: graphics (...why...)", the line the app logs once.
    //! Empty before init().
    const std::string& selectionSummary() const { return summary_; }

    bool loadScene(const char* scenePath);
    //! The two-half load (gs_scene_prepare.h): see GsRenderer.
    GsPrepareConfig prepareConfig() const;
    static std::unique_ptr<GsPreparedScene> prepareScene(const char* path, const GsPrepareConfig& config,
                                                         std::string* error = nullptr);
    bool beginAdopt(std::unique_ptr<GsPreparedScene> prepared);
    int adoptStep(uint64_t byteBudget);
    void abortAdopt();
    bool adopting() const;
    uint64_t sceneGpuBytes() const;
    //! Compute renderer only; false (nothing loaded) on the graphics renderer,
    //! which renders from a loaded scene file only.
    bool loadDebugScene(float x, float y, float z, float radius);
    bool hasScene() const;
    //! Leave the loaded scene out of the picture: see GsRenderer. A no-op before init().
    void setSceneHidden(bool hidden);
    bool sceneHidden() const;
    //! Draw the scene part-way through its reveal (gs_reveal.h): see GsRenderer.
    void setReveal(const GsRevealBlock* block);
    bool revealing() const;
    const std::string& scenePath() const;
    const std::string& lastLoadError() const;
    const GsSceneCamera& sceneCamera() const;
    const GsFitBounds& fitBounds() const;
    const GsFitBounds& fitBoundsLegacy() const;
    const GsSceneMeasurements& sceneMeasurements() const;
    float sceneMedianForwardDepthM() const { return sceneMeasurements().medianDepthM; }
    uint32_t gaussianCount() const;

    bool getSceneBBox(float outMin[3], float outMax[3]) const;
    bool getRobustSceneBounds(float loPct, float hiPct,
                              float outCenter[3], float outExtent[3]) const;
    bool pickGaussian(const float rayOrigin[3], const float rayDir[3],
                      float hitPos[3], float maxDistance = 100.0f,
                      const float viewMatrix[16] = nullptr,
                      float clipNear = 0.0f, float clipFar = 0.0f) const;

    void setCursorRayCast(bool on);
    //! Valid until cleanup() once init() has run (the caller may keep the
    //! reference). Before init() it is a shared empty caster.
    const GsSplatRayCaster& rayCaster() const;

    // Frame bracket: the graphics renderer's per-frame ring; a no-op on compute.
    bool beginFrame();
    void endFrame();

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

    void setSilhouetteCoverage(bool on);
    //! The backdrop wall behind an object scene (gs_backdrop.h); kept across init.
    void setBackdrop(bool on);
    void setBackdropStrength(float s);
    const float* backdropTint() const;
    bool silhouetteCoverage() const { return silhouetteOn_; }
    //! Render quality (gs_render_quality.h): how many pixels a view renders
    //! at. Takes effect on the next renderEye(), on either renderer; kept
    //! across init(). DXR_GS_SCALE, when set, wins.
    void setRenderQuality(GsRenderQuality q);
    GsRenderQuality renderQuality() const { return quality_; }
    //! The scale the last renderEye() rendered at (1 before the first).
    float lastRenderScale() const;
    //! On by default here (see the file comment); a no-op on compute, which
    //! always honours the flag.
    void setHonorTransparentBg(bool on);
    //! Graphics renderer only (present pass, #143); a no-op on compute.
    void setSwapchainMutableFormat(bool on);
    uint32_t silhouetteCoverageWidth() const;
    uint32_t silhouetteCoverageHeight() const;
    bool readSilhouetteCoverage(std::vector<uint8_t>& out);

    void cleanup();

private:
    GsRendererKind kind_ = GsRendererKind::Compute;
    std::string summary_;
    // Exactly one is non-null after init(); both null before.
    std::unique_ptr<GsRenderer> compute_;
    std::unique_ptr<GsAdrenoRenderer> graphics_;
    // Setters called before init() are replayed onto the chosen renderer.
    bool cursorRayCast_ = false;
    bool silhouetteOn_ = false;
    bool backdropOn_ = false;
    float backdropStrength_ = 1.0f;
    bool honorTransparentBg_ = true;
    bool swapchainMutable_ = false;
    GsRenderQuality quality_ = GsRenderQuality::Full;
};
