// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The Library's picture of a user scene, made the first time it opens.
 *
 * After a user scene (not a bundled sample) has loaded and settled, the leg hands this one
 * view pair of the scene's OPENING view, rendered offscreen at 2 x 512 x 512: the left
 * view on the left, as the bundled samples' thumbs/<stem>_2x1.png. It is saved as
 * <thumbs dir>/<ThumbnailKey>_2x1.png (browser/library_cache.h) and the Library shows it,
 * in 3D too, from then on.
 *
 * What the picture is:
 *   - the rig the leg submitted on the first frame after the load (its opening pose and
 *     fit; the chrome's safe-area shift left out: a thumbnail has no chrome), never where
 *     the user has moved since;
 *   - seen from a fixed, centred nominal viewer (two eyes kGsThumbnailIpdM apart at the
 *     display's nominal distance), never the tracked eyes, and always two views, also
 *     while the display is in 2D;
 *   - a square crop of the window's canvas about its centre, framed like the window;
 *   - opaque, with the normal backdrop, also when the app runs see-through. No UI.
 *
 * Flow, all on the render thread except the read-back and the PNG encode:
 *   arm(path)     a user scene loaded; its picture is missing: make one at `path`.
 *                 Replaces a pending one (the file was replaced before it settled).
 *   offerRig(r)   each frame while wantsRig(): the first one offered is kept.
 *   tick(render)  each frame after xrEndFrame: once kGsThumbnailSettleFrames have passed
 *                 since the rig was taken, `render` draws the two views into this class's
 *                 image and the copy into a host buffer is submitted; the render thread
 *                 never waits for it. A later tick sees its fence signalled and hands it
 *                 to a worker thread, which copies the pixels out, makes them RGBA and
 *                 opaque, and encodes the PNG (written to a temp name, then renamed). One
 *                 picture is in flight at a time. One try per arm: a failure
 *                 leaves the plain icon, logged once, never retried in that run.
 *   cancel()      the scene was closed or replaced before it settled.
 */
#pragma once

#include <vulkan/vulkan.h>

#include "dxr_view_math.h"  // dxr_rig (displayxr-common)

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

//! One view's side, pixels (the picture is 2 x this by this).
constexpr uint32_t kGsThumbnailViewSize = 512;
//! Frames between taking the opening rig and rendering: the load's GPU work, the first
//! frames and any opening move are over by then.
constexpr uint32_t kGsThumbnailSettleFrames = 45;
//! The nominal viewer's eye separation, metres.
constexpr float kGsThumbnailIpdM = 0.063f;

//! The opening rig, as the leg submitted it, plus what the views are resolved against.
struct GsThumbnailRig {
    dxr_rig rig = {};            //!< display or camera rig (its pose WITHOUT the chrome's safe-area shift)
    float canvasWidthM = 0.0f;   //!< the window's canvas on the display, metres
    float canvasHeightM = 0.0f;
    float nominalZ = 0.5f;       //!< the display's nominal viewing distance, metres
    float cameraNearM = 0.02f;   //!< camera rig: its clip planes (kGsCameraRigNearM / FarM)
    float cameraFarM = 5000.0f;
};

//! One view: column-major view and projection (the live path's conventions: clean +Y-up
//! world, the renderer owns the Vulkan flip), and the view-space clip planes renderEye takes.
struct GsThumbnailView {
    float view[16];
    float proj[16];
    float clipNear = 0.0f;
    float clipFar = 0.0f;
};

//! The two views of `rig` for a square tile. False when the rig cannot make one (no canvas).
bool GsThumbnailViews(const GsThumbnailRig& rig, GsThumbnailView out[2]);

//! What the leg renders into: views[0] at x = 0, views[1] at x = viewSize, both viewSize
//! square, in `image` (width x height, `format`; enters undefined, leave it in
//! COLOR_ATTACHMENT_OPTIMAL as renderEye does). transparentBg false; the backdrop on for a
//! display rig (displayRig), as the leg draws it in an opaque window.
struct GsThumbnailTarget {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0;
    uint32_t viewSize = 0;
    bool displayRig = true;
    GsThumbnailView views[2];
};

class GsThumbnailMaker {
public:
    using RenderFn = std::function<void(const GsThumbnailTarget&)>;
    //! Called on the writer thread after each write: ok and the file written.
    using WrittenFn = std::function<void(bool ok, const std::string& path)>;

    ~GsThumbnailMaker();

    //! `swapchainFormat`: the projection swapchain's (the picture is made in its UNORM
    //! sibling, the format the renderers' transfer pass is built for). `maxViewW/H`: the
    //! renderer's render size (a view never exceeds it). False: no thumbnails this run.
    bool init(VkPhysicalDevice physicalDevice, VkDevice device, VkQueue queue, uint32_t queueFamily,
              VkFormat swapchainFormat, uint32_t maxViewW, uint32_t maxViewH);
    //! Before the device is destroyed (the destructor touches no Vulkan object).
    void shutdown();

    void setEnabled(bool on) { enabled_ = on; }
    bool enabled() const { return enabled_; }
    void setOnWritten(WrittenFn fn);

    //! Any thread (a load may run off the render thread): the picture to make next ("" =
    //! none: a sample, or a scene closed). Taken by the render thread's next call below.
    void arm(const std::string& path);
    void cancel(const char* why) { (void)why; arm(std::string()); }
    //! Render thread from here on.
    bool wantsRig();
    void offerRig(const GsThumbnailRig& rig);
    //! True when it rendered this call.
    bool tick(const RenderFn& render);

private:
    bool ensureTarget();
    void writerLoop();
    void takeArm();  // render thread: apply the last arm()
    bool armed() const { return !path_.empty(); }

    bool enabled_ = true;
    bool ready_ = false;
    bool failed_ = false;  // a GPU step failed: no more tries this run
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t queueFamily_ = 0;
    VkFormat format_ = VK_FORMAT_R8G8B8A8_UNORM;
    uint32_t viewSize_ = kGsThumbnailViewSize;

    VkImage image_ = VK_NULL_HANDLE;
    VkDeviceMemory imageMem_ = VK_NULL_HANDLE;
    VkBuffer readback_ = VK_NULL_HANDLE;
    VkDeviceMemory readbackMem_ = VK_NULL_HANDLE;
    bool readbackCoherent_ = true;  // else the mapping is invalidated before it is read
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;

    std::mutex armMutex_;
    bool armPending_ = false;
    std::string armPath_;
    std::string path_;
    bool haveRig_ = false;
    GsThumbnailRig rig_;
    uint32_t frames_ = 0;

    struct Job {
        std::string path;
        std::vector<uint8_t> rgba;  // as read back; the writer makes it RGBA and opaque
        uint32_t width = 0, height = 0;
        bool bgra = false;
        bool fromReadback = false;  // the writer copies `rgba` out of the readback buffer first
    };
    // The picture in flight: submitted, its fence not yet seen signalled (render thread).
    bool pending_ = false;
    std::string pendingPath_;
    uint32_t pendingWidth_ = 0, pendingHeight_ = 0;
    std::chrono::steady_clock::time_point pendingSince_;
    std::atomic<bool> readbackInUse_{false};  // the writer has not copied the readback out yet
    void pollPending();
    bool copyReadback(Job& job);
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Job> jobs_;
    bool stop_ = false;
    WrittenFn onWritten_;
    std::thread writer_;
};

//! Thumbnails on or off for this run, desktop: DXR_GS_THUMBS=0 turns them off, =1 on; unset,
//! they are off in the deterministic / capture runs (DXR_GS_CAPTURE_FRAME, DXR_GS_VIEW_PROBE,
//! DXR_GS_FOCUS_PROBE, DXR_GS_CHIP_PROBE, DXR_GS_DUMP) and on otherwise. `why` names the reason.
bool GsThumbnailsEnabledFromEnv(const char** why);
