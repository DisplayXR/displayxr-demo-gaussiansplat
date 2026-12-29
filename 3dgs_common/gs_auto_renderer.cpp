// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Run-time splat-renderer selection. See gs_auto_renderer.h.
 */

#include "gs_auto_renderer.h"

#include <cstdio>
#include <cstdlib>

const char* gsGraphicsRendererMissing(VkPhysicalDevice physicalDevice)
{
    if (physicalDevice == VK_NULL_HANDLE) return nullptr;  // nothing to ask
    VkFormatProperties fp = {};
    vkGetPhysicalDeviceFormatProperties(physicalDevice, VK_FORMAT_R8G8B8A8_UNORM, &fp);
    const VkFormatFeatureFlags f = fp.optimalTilingFeatures;
    if (!(f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return "R8G8B8A8_UNORM colour attachments";
    if (!(f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) return "blending into R8G8B8A8_UNORM";
    if (!(f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) return "linear filtering of R8G8B8A8_UNORM";
    if (!(f & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) return "R8G8B8A8_UNORM as a blit source";
    VkPhysicalDeviceProperties props = {};
    vkGetPhysicalDeviceProperties(physicalDevice, &props);
    // The largest push-constant block the graphics renderer uses is well under
    // the spec minimum of 128 bytes; a device reporting less is not conformant.
    if (props.limits.maxPushConstantsSize < 128) return "128 bytes of push constants";
    return nullptr;
}

GsRendererKind gsChooseRendererKind(VkPhysicalDevice physicalDevice,
                                    const char* envOverride,
                                    std::string& outWhy)
{
    VkPhysicalDeviceProperties props = {};
    if (physicalDevice != VK_NULL_HANDLE) vkGetPhysicalDeviceProperties(physicalDevice, &props);
    char gpu[320];
    snprintf(gpu, sizeof(gpu), "GPU '%s', vendor 0x%04X", props.deviceName, props.vendorID);
    return gsChooseRendererKindFor(props.vendorID, gpu, envOverride,
                                   gsGraphicsRendererMissing(physicalDevice), outWhy);
}

// Forward to whichever renderer exists; `fallback` before init().
#define GS_AUTO_FWD(call, fallback)            \
    do {                                       \
        if (graphics_) return graphics_->call; \
        if (compute_) return compute_->call;   \
        return fallback;                       \
    } while (0)
#define GS_AUTO_FWD_VOID(call)                 \
    do {                                       \
        if (graphics_) graphics_->call;        \
        else if (compute_) compute_->call;     \
    } while (0)

bool GsAutoRenderer::init(VkInstance instance,
                          VkPhysicalDevice physicalDevice,
                          VkDevice device,
                          VkQueue queue,
                          uint32_t queueFamilyIndex,
                          uint32_t renderWidth,
                          uint32_t renderHeight)
{
    cleanup();
    graphics_.reset();
    compute_.reset();

    std::string why;
    kind_ = gsChooseRendererKind(physicalDevice, std::getenv("DXR_GS_RENDERER"), why);
    summary_ = std::string("Splat renderer: ") + gsRendererKindName(kind_) + " (" + why + ")";
    printf("%s\n", summary_.c_str());

    if (kind_ == GsRendererKind::Graphics) {
        graphics_ = std::make_unique<GsAdrenoRenderer>();
        graphics_->setCursorRayCast(cursorRayCast_);
        graphics_->setSilhouetteCoverage(silhouetteOn_);
        graphics_->setBackdrop(backdropOn_);
        graphics_->setBackdropStrength(backdropStrength_);
        graphics_->setHonorTransparentBg(honorTransparentBg_);
        graphics_->setSwapchainMutableFormat(swapchainMutable_);
        graphics_->setRenderQuality(quality_);
        if (graphics_->init(instance, physicalDevice, device, queue, queueFamilyIndex,
                            renderWidth, renderHeight)) {
            return true;
        }
        // The capability check let this device through and init still failed:
        // bring the compute renderer up rather than leave the app with none.
        graphics_->cleanup();
        graphics_.reset();
        kind_ = GsRendererKind::Compute;
        summary_ += "; graphics renderer init FAILED, falling back to compute";
        printf("Splat renderer: graphics renderer init failed, falling back to compute\n");
    }
    compute_ = std::make_unique<GsRenderer>();
    compute_->setCursorRayCast(cursorRayCast_);
    compute_->setSilhouetteCoverage(silhouetteOn_);
    compute_->setBackdrop(backdropOn_);
    compute_->setBackdropStrength(backdropStrength_);
    compute_->setRenderQuality(quality_);
    return compute_->init(instance, physicalDevice, device, queue, queueFamilyIndex,
                          renderWidth, renderHeight);
}

bool GsAutoRenderer::loadScene(const char* scenePath) { GS_AUTO_FWD(loadScene(scenePath), false); }

GsPrepareConfig GsAutoRenderer::prepareConfig() const
{
    if (graphics_) return graphics_->prepareConfig();
    if (compute_) return compute_->prepareConfig();
    GsPrepareConfig c;
    c.kind = kind_ == GsRendererKind::Graphics ? GsPrepareKind::Graphics : GsPrepareKind::Compute;
    return c;
}

std::unique_ptr<GsPreparedScene> GsAutoRenderer::prepareScene(const char* path, const GsPrepareConfig& config,
                                                              std::string* error)
{
    return config.kind == GsPrepareKind::Graphics ? GsAdrenoRenderer::prepareScene(path, config, error)
                                                  : GsRenderer::prepareScene(path, config, error);
}

bool GsAutoRenderer::beginAdopt(std::unique_ptr<GsPreparedScene> prepared)
{
    if (graphics_) return graphics_->beginAdopt(std::move(prepared));
    if (compute_) return compute_->beginAdopt(std::move(prepared));
    return false;
}

int GsAutoRenderer::adoptStep(uint64_t byteBudget) { GS_AUTO_FWD(adoptStep(byteBudget), -1); }
void GsAutoRenderer::abortAdopt() { GS_AUTO_FWD_VOID(abortAdopt()); }
bool GsAutoRenderer::adopting() const { GS_AUTO_FWD(adopting(), false); }
uint64_t GsAutoRenderer::sceneGpuBytes() const { GS_AUTO_FWD(sceneGpuBytes(), (uint64_t)0); }

bool GsAutoRenderer::loadDebugScene(float x, float y, float z, float radius)
{
    return compute_ ? compute_->loadDebugScene(x, y, z, radius) : false;
}

bool GsAutoRenderer::hasScene() const { GS_AUTO_FWD(hasScene(), false); }
void GsAutoRenderer::setSceneHidden(bool hidden) { GS_AUTO_FWD_VOID(setSceneHidden(hidden)); }
bool GsAutoRenderer::sceneHidden() const { GS_AUTO_FWD(sceneHidden(), false); }
void GsAutoRenderer::setReveal(const GsRevealBlock* block) { GS_AUTO_FWD_VOID(setReveal(block)); }
bool GsAutoRenderer::revealing() const { GS_AUTO_FWD(revealing(), false); }

const std::string& GsAutoRenderer::scenePath() const
{
    static const std::string kEmpty;
    GS_AUTO_FWD(scenePath(), kEmpty);
}

const std::string& GsAutoRenderer::lastLoadError() const
{
    static const std::string kNotInit = "splat renderer not initialised";
    GS_AUTO_FWD(lastLoadError(), kNotInit);
}

const GsSceneCamera& GsAutoRenderer::sceneCamera() const
{
    static const GsSceneCamera kNone{};
    GS_AUTO_FWD(sceneCamera(), kNone);
}

const GsFitBounds& GsAutoRenderer::fitBounds() const
{
    static const GsFitBounds kNone{};
    GS_AUTO_FWD(fitBounds(), kNone);
}

const GsFitBounds& GsAutoRenderer::fitBoundsLegacy() const
{
    static const GsFitBounds kNone{};
    GS_AUTO_FWD(fitBoundsLegacy(), kNone);
}

const GsSceneMeasurements& GsAutoRenderer::sceneMeasurements() const
{
    static const GsSceneMeasurements kNone{};
    GS_AUTO_FWD(sceneMeasurements(), kNone);
}

uint32_t GsAutoRenderer::gaussianCount() const { GS_AUTO_FWD(gaussianCount(), 0u); }

bool GsAutoRenderer::getSceneBBox(float outMin[3], float outMax[3]) const
{
    GS_AUTO_FWD(getSceneBBox(outMin, outMax), false);
}

bool GsAutoRenderer::getRobustSceneBounds(float loPct, float hiPct,
                                          float outCenter[3], float outExtent[3]) const
{
    GS_AUTO_FWD(getRobustSceneBounds(loPct, hiPct, outCenter, outExtent), false);
}

bool GsAutoRenderer::pickGaussian(const float rayOrigin[3], const float rayDir[3],
                                  float hitPos[3], float maxDistance,
                                  const float viewMatrix[16],
                                  float clipNear, float clipFar) const
{
    GS_AUTO_FWD(pickGaussian(rayOrigin, rayDir, hitPos, maxDistance, viewMatrix, clipNear, clipFar),
                false);
}

void GsAutoRenderer::setCursorRayCast(bool on)
{
    cursorRayCast_ = on;
    GS_AUTO_FWD_VOID(setCursorRayCast(on));
}

const GsSplatRayCaster& GsAutoRenderer::rayCaster() const
{
    static const GsSplatRayCaster kEmpty;
    GS_AUTO_FWD(rayCaster(), kEmpty);
}

bool GsAutoRenderer::beginFrame() { GS_AUTO_FWD(beginFrame(), false); }
void GsAutoRenderer::endFrame() { GS_AUTO_FWD_VOID(endFrame()); }

void GsAutoRenderer::renderEye(VkImage swapchainImage, VkFormat swapchainFormat,
                               uint32_t imageWidth, uint32_t imageHeight,
                               uint32_t viewportX, uint32_t viewportY,
                               uint32_t viewportWidth, uint32_t viewportHeight,
                               const float viewMatrix[16], const float projMatrix[16],
                               bool transparentBg, float clipNearViewSpace,
                               float clipFarViewSpace, float clipFadeFrac)
{
    GS_AUTO_FWD_VOID(renderEye(swapchainImage, swapchainFormat, imageWidth, imageHeight,
                               viewportX, viewportY, viewportWidth, viewportHeight,
                               viewMatrix, projMatrix, transparentBg,
                               clipNearViewSpace, clipFarViewSpace, clipFadeFrac));
}

void GsAutoRenderer::setBackdrop(bool on)
{
    backdropOn_ = on;
    GS_AUTO_FWD_VOID(setBackdrop(on));
}

void GsAutoRenderer::setBackdropStrength(float s)
{
    backdropStrength_ = s;
    GS_AUTO_FWD_VOID(setBackdropStrength(s));
}

const float* GsAutoRenderer::backdropTint() const
{
    static const float kGrey[3] = {0.5f, 0.5f, 0.5f};
    GS_AUTO_FWD(backdropTint(), kGrey);
}

void GsAutoRenderer::setSilhouetteCoverage(bool on)
{
    silhouetteOn_ = on;
    GS_AUTO_FWD_VOID(setSilhouetteCoverage(on));
}

void GsAutoRenderer::setRenderQuality(GsRenderQuality q)
{
    quality_ = q;
    GS_AUTO_FWD_VOID(setRenderQuality(q));
}

float GsAutoRenderer::lastRenderScale() const { GS_AUTO_FWD(lastRenderScale(), 1.0f); }

void GsAutoRenderer::setHonorTransparentBg(bool on)
{
    honorTransparentBg_ = on;
    if (graphics_) graphics_->setHonorTransparentBg(on);
}

void GsAutoRenderer::setSwapchainMutableFormat(bool on)
{
    swapchainMutable_ = on;
    if (graphics_) graphics_->setSwapchainMutableFormat(on);
}

uint32_t GsAutoRenderer::silhouetteCoverageWidth() const { GS_AUTO_FWD(silhouetteCoverageWidth(), 0u); }
uint32_t GsAutoRenderer::silhouetteCoverageHeight() const { GS_AUTO_FWD(silhouetteCoverageHeight(), 0u); }

bool GsAutoRenderer::readSilhouetteCoverage(std::vector<uint8_t>& out)
{
    GS_AUTO_FWD(readSilhouetteCoverage(out), false);
}

void GsAutoRenderer::cleanup()
{
    // The renderer object itself is kept: callers hold references into it
    // (rayCaster()), exactly as they did when it was a plain global.
    GS_AUTO_FWD_VOID(cleanup());
}
