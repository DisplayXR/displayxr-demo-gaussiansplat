// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "gs_thumbnail.h"

#include "gs_perf_knobs.h"   // gsperf::writePng
#include "gs_vulkan_utils.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <system_error>

#if defined(__ANDROID__)
#include <android/log.h>
#include <sys/system_properties.h>
#define THUMB_LOG(...) __android_log_print(ANDROID_LOG_INFO, "gausssplat_vk_android", __VA_ARGS__)
#else
#define THUMB_LOG(...)                                                                                       \
    do {                                                                                                     \
        std::printf(__VA_ARGS__);                                                                            \
        std::printf("\n");                                                                                   \
        std::fflush(stdout);                                                                                 \
    } while (0)
#endif

namespace fs = std::filesystem;

namespace {

// Memory for the readback: host-cached where the device has it. A CPU read of uncached
// (write-combined) memory is slow, and the copy out of it runs on the render thread.
VkMemoryPropertyFlags ReadbackMemoryFlags(VkPhysicalDevice phys)
{
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    const VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((mp.memoryTypes[i].propertyFlags & cached) == cached) return cached;
    }
    return VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
}

// The live path's matrices (common/view_rig_math.h: mat4_view_from_xr_pose,
// mat4_from_xr_fov), over displayxr-common's plain types.
void Identity(float* m)
{
    std::memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

void Multiply(float* out, const float* a, const float* b)
{
    float t[16];
    for (int col = 0; col < 4; col++)
        for (int row = 0; row < 4; row++)
            t[col * 4 + row] = a[0 * 4 + row] * b[col * 4 + 0] + a[1 * 4 + row] * b[col * 4 + 1] +
                               a[2 * 4 + row] * b[col * 4 + 2] + a[3 * 4 + row] * b[col * 4 + 3];
    std::memcpy(out, t, sizeof(t));
}

void ViewFromPose(float* view, const dxr_quat& q, const dxr_vec3& p)
{
    const float qx = q.x, qy = q.y, qz = q.z, qw = q.w;
    float rot[16];
    Identity(rot);
    rot[0] = 1 - 2 * (qy * qy + qz * qz);
    rot[1] = 2 * (qx * qy + qz * qw);
    rot[2] = 2 * (qx * qz - qy * qw);
    rot[4] = 2 * (qx * qy - qz * qw);
    rot[5] = 1 - 2 * (qx * qx + qz * qz);
    rot[6] = 2 * (qy * qz + qx * qw);
    rot[8] = 2 * (qx * qz + qy * qw);
    rot[9] = 2 * (qy * qz - qx * qw);
    rot[10] = 1 - 2 * (qx * qx + qy * qy);
    float inv[16];
    Identity(inv);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) inv[j * 4 + i] = rot[i * 4 + j];
    float trans[16];
    Identity(trans);
    trans[12] = -p.x;
    trans[13] = -p.y;
    trans[14] = -p.z;
    Multiply(view, inv, trans);
}

void ProjFromFov(float* m, const dxr_fov& fov, float nearZ, float farZ)
{
    const float tanL = std::tan(fov.angle_left), tanR = std::tan(fov.angle_right);
    const float tanU = std::tan(fov.angle_up), tanD = std::tan(fov.angle_down);
    const float w = tanR - tanL, h = tanU - tanD;
    std::memset(m, 0, 16 * sizeof(float));
    m[0] = 2.0f / w;
    m[5] = 2.0f / h;
    m[8] = (tanR + tanL) / w;
    m[9] = (tanU + tanD) / h;
    m[10] = -(farZ + nearZ) / (farZ - nearZ);
    m[11] = -1.0f;
    m[14] = -(2.0f * farZ * nearZ) / (farZ - nearZ);
}

bool EnvSet(const char* name)
{
    const char* v = std::getenv(name);
    return v != nullptr && v[0] != '\0';
}

} // namespace

bool GsThumbnailViews(const GsThumbnailRig& r, GsThumbnailView out[2])
{
    const float W = r.canvasWidthM, H = r.canvasHeightM;
    if (!(W > 0.0f) || !(H > 0.0f) || !(r.nominalZ > 0.0f)) return false;
    // A square about the canvas centre, as wide as its shorter side: the window's framing,
    // the longer side cropped.
    const float side = std::min(W, H);
    const dxr_screen screen = {side, side};
    const float half = 0.5f * kGsThumbnailIpdM;
    const dxr_vec3 eyes[2] = {{-half, 0.0f, r.nominalZ}, {half, 0.0f, r.nominalZ}};
    const dxr_vec3 nominal = {0.0f, 0.0f, r.nominalZ};

    if (r.rig.type == DXR_RIG_DISPLAY) {
        const dxr_display_rig& d = r.rig.u.display;
        if (!(d.virtual_display_height > 0.0f)) return false;
        dxr_display3d_tunables t = dxr_display3d_default_tunables();
        t.ipd_factor = d.ipd_factor;
        t.parallax_factor = d.parallax_factor;
        t.perspective_factor = d.perspective_factor > 0.0f ? d.perspective_factor : 1.0f;
        // The square's virtual height: the same metres-to-virtual scale as the window's.
        t.virtual_display_height = d.virtual_display_height * side / H;
        dxr_display3d_view v[2];
        // Clip as the live display rig does: near = ez - vH, far = ez + 1000 vH (opaque).
        const float vH = d.virtual_display_height;
        dxr_display3d_compute_views(eyes, 2, &nominal, &screen, &t, &d.pose, vH, 1000.0f * vH,
                                    /*vulkan_flip_y=*/0, v);
        for (int i = 0; i < 2; i++) {
            float nearZ = v[i].near_z > 1.0e-4f ? v[i].near_z : 1.0e-4f;
            float farZ = v[i].far_z > nearZ + 1.0e-4f ? v[i].far_z : nearZ + 1.0e-4f;
            ViewFromPose(out[i].view, v[i].orientation, v[i].eye_world);
            ProjFromFov(out[i].proj, v[i].fov, nearZ, farZ);
            out[i].clipNear = nearZ;
            out[i].clipFar = farZ;
        }
        return true;
    }

    const dxr_camera_rig& c = r.rig.u.camera;
    if (!(c.half_tan_vfov > 0.0f)) return false;
    dxr_camera3d_tunables t = dxr_camera3d_default_tunables();
    t.ipd_factor = c.ipd_factor;
    t.parallax_factor = c.parallax_factor;
    t.inv_convergence_distance = c.inv_convergence_distance;
    // A portrait canvas keeps its width: the square's vertical extent is the width's.
    t.half_tan_vfov = c.half_tan_vfov * (W < H ? W / H : 1.0f);
    t.m2v = c.m2v > 0.0f ? c.m2v : 1.0f;
    dxr_camera3d_view v[2];
    const float nearZ = r.cameraNearM > 0.0f ? r.cameraNearM : 0.02f;
    const float farZ = r.cameraFarM > nearZ ? r.cameraFarM : nearZ * 1000.0f;
    dxr_camera3d_compute_views(eyes, 2, &nominal, &screen, &t, &c.pose, nearZ, farZ, v);
    for (int i = 0; i < 2; i++) {
        ViewFromPose(out[i].view, v[i].orientation, v[i].eye_world);
        ProjFromFov(out[i].proj, v[i].fov, nearZ, farZ);
        out[i].clipNear = nearZ;
        out[i].clipFar = farZ;
    }
    return true;
}

bool GsThumbnailsEnabledFromEnv(const char** why)
{
#if defined(__ANDROID__)
    // Android has no environment for an app: the debug property, the same 0 / 1.
    {
        char prop[PROP_VALUE_MAX] = {0};
        if (__system_property_get("debug.dxr.gs.thumbs", prop) > 0 && prop[0] != '\0') {
            const bool on = prop[0] != '0';
            if (why) *why = on ? "debug.dxr.gs.thumbs=1" : "debug.dxr.gs.thumbs=0";
            return on;
        }
    }
#endif
    const char* e = std::getenv("DXR_GS_THUMBS");
    if (e != nullptr && e[0] != '\0') {
        const bool on = e[0] != '0';
        if (why) *why = on ? "DXR_GS_THUMBS=1" : "DXR_GS_THUMBS=0";
        return on;
    }
    static const char* const kCaptureRuns[] = {"DXR_GS_CAPTURE_FRAME", "DXR_GS_VIEW_PROBE", "DXR_GS_FOCUS_PROBE",
                                               "DXR_GS_CHIP_PROBE", "DXR_GS_DUMP"};
    for (const char* name : kCaptureRuns) {
        if (EnvSet(name)) {
            if (why) *why = name;
            return false;
        }
    }
    if (why) *why = "default";
    return true;
}

GsThumbnailMaker::~GsThumbnailMaker()
{
    // Static teardown: the device is gone by now, so only the writer is stopped (the leg
    // calls shutdown() before it destroys the device).
    if (writer_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        writer_.join();
    }
}

bool GsThumbnailMaker::init(VkPhysicalDevice physicalDevice, VkDevice device, VkQueue queue,
                            uint32_t queueFamily, VkFormat swapchainFormat, uint32_t maxViewW,
                            uint32_t maxViewH)
{
    shutdown();
    phys_ = physicalDevice;
    device_ = device;
    queue_ = queue;
    queueFamily_ = queueFamily;
    // The UNORM sibling of the swapchain's format: the bytes the renderers hand the
    // swapchain are display-referred already, exactly what a PNG holds.
    const VkFormat f = gsUnormSiblingOf(swapchainFormat);
    format_ = (f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_R8G8B8A8_UNORM) ? f : VK_FORMAT_R8G8B8A8_UNORM;
    viewSize_ = std::min<uint32_t>(kGsThumbnailViewSize, std::min(maxViewW, maxViewH));
    if (device_ == VK_NULL_HANDLE || queue_ == VK_NULL_HANDLE || viewSize_ < 64) {
        THUMB_LOG("thumbnail: off (no device, or a render size under 64 px)");
        return false;
    }
    stop_ = false;
    writer_ = std::thread([this] { writerLoop(); });
    ready_ = true;
    failed_ = false;
    return true;
}

void GsThumbnailMaker::shutdown()
{
    // A picture still in flight: let its readback finish, so the writer can take it and
    // nothing is destroyed under the GPU.
    if (pending_ && device_ != VK_NULL_HANDLE && fence_ != VK_NULL_HANDLE) {
        vkWaitForFences(device_, 1, &fence_, VK_TRUE, 2000ull * 1000 * 1000);
        pollPending();
    }
    if (writer_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        writer_.join();  // finishes the queued writes first
    }
    if (device_ != VK_NULL_HANDLE) {
        if (fence_ != VK_NULL_HANDLE) vkDestroyFence(device_, fence_, nullptr);
        if (pool_ != VK_NULL_HANDLE) vkDestroyCommandPool(device_, pool_, nullptr);
        if (readback_ != VK_NULL_HANDLE) vkDestroyBuffer(device_, readback_, nullptr);
        if (readbackMem_ != VK_NULL_HANDLE) vkFreeMemory(device_, readbackMem_, nullptr);
        if (image_ != VK_NULL_HANDLE) vkDestroyImage(device_, image_, nullptr);
        if (imageMem_ != VK_NULL_HANDLE) vkFreeMemory(device_, imageMem_, nullptr);
    }
    fence_ = VK_NULL_HANDLE;
    pool_ = VK_NULL_HANDLE;
    cmd_ = VK_NULL_HANDLE;
    readback_ = VK_NULL_HANDLE;
    readbackMem_ = VK_NULL_HANDLE;
    image_ = VK_NULL_HANDLE;
    imageMem_ = VK_NULL_HANDLE;
    ready_ = false;
    pending_ = false;
    readbackInUse_.store(false);
    path_.clear();
    haveRig_ = false;
}

void GsThumbnailMaker::setOnWritten(WrittenFn fn)
{
    std::lock_guard<std::mutex> lock(mutex_);
    onWritten_ = std::move(fn);
}

void GsThumbnailMaker::arm(const std::string& path)
{
    std::lock_guard<std::mutex> lock(armMutex_);
    armPending_ = true;
    armPath_ = path;
}

void GsThumbnailMaker::takeArm()
{
    std::string path;
    {
        std::lock_guard<std::mutex> lock(armMutex_);
        if (!armPending_) return;
        armPending_ = false;
        path.swap(armPath_);
    }
    if (!path_.empty() && path_ != path)
        THUMB_LOG("thumbnail: %s skipped (the scene was replaced or closed before it settled)", path_.c_str());
    path_.clear();
    haveRig_ = false;
    frames_ = 0;
    if (!enabled_ || !ready_ || failed_ || path.empty()) return;
    std::error_code ec;
    if (fs::exists(fs::path(path), ec)) return;  // made before: nothing to do
    path_ = path;
}

bool GsThumbnailMaker::wantsRig()
{
    takeArm();
    return armed() && !haveRig_;
}

void GsThumbnailMaker::offerRig(const GsThumbnailRig& rig)
{
    if (!wantsRig()) return;
    rig_ = rig;
    haveRig_ = true;
    frames_ = 0;
}

bool GsThumbnailMaker::ensureTarget()
{
    if (image_ != VK_NULL_HANDLE) return true;
    const uint32_t w = viewSize_ * 2, h = viewSize_;
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format_;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &ici, nullptr, &image_) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device_, image_, &req);
    uint32_t type = 0;
    if (!gsTryFindMemoryType(phys_, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type)) return false;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (vkAllocateMemory(device_, &mai, nullptr, &imageMem_) != VK_SUCCESS) return false;
    if (vkBindImageMemory(device_, image_, imageMem_, 0) != VK_SUCCESS) return false;

    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = (VkDeviceSize)w * h * 4;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device_, &bci, nullptr, &readback_) != VK_SUCCESS) return false;
    vkGetBufferMemoryRequirements(device_, readback_, &req);
    VkMemoryPropertyFlags want = ReadbackMemoryFlags(phys_);
    if (!gsTryFindMemoryType(phys_, req.memoryTypeBits, want, &type)) {
        want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (!gsTryFindMemoryType(phys_, req.memoryTypeBits, want, &type)) return false;
    }
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys_, &mp);
    readbackCoherent_ = (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (vkAllocateMemory(device_, &mai, nullptr, &readbackMem_) != VK_SUCCESS) return false;
    if (vkBindBufferMemory(device_, readback_, readbackMem_, 0) != VK_SUCCESS) return false;

    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queueFamily_;
    if (vkCreateCommandPool(device_, &pci, nullptr, &pool_) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device_, &cai, &cmd_) != VK_SUCCESS) return false;
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateFence(device_, &fci, nullptr, &fence_) != VK_SUCCESS) return false;
    return true;
}

bool GsThumbnailMaker::tick(const RenderFn& render)
{
    takeArm();
    pollPending();
    // One picture at a time: the last one's readback is still in flight or being copied.
    if (pending_ || readbackInUse_.load()) return false;
    if (!armed() || !haveRig_) return false;
    if (++frames_ < kGsThumbnailSettleFrames) return false;
    const std::string path = path_;
    path_.clear();  // one try per arm
    haveRig_ = false;

    GsThumbnailTarget target;
    if (!GsThumbnailViews(rig_, target.views)) {
        THUMB_LOG("thumbnail: %s skipped (no canvas to frame the views on)", path.c_str());
        return false;
    }
    if (!ensureTarget()) {
        THUMB_LOG("thumbnail: off for this run (could not make its %ux%u image)", viewSize_ * 2, viewSize_);
        failed_ = true;
        return false;
    }
    const auto t0 = std::chrono::steady_clock::now();
    target.image = image_;
    target.format = format_;
    target.width = viewSize_ * 2;
    target.height = viewSize_;
    target.viewSize = viewSize_;
    target.displayRig = rig_.rig.type == DXR_RIG_DISPLAY;
    render(target);

    // Read it back. Same queue, later in submission order: the barrier's first scope takes
    // in the renderer's writes.
    vkResetCommandBuffer(cmd_, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd_, &bi);
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image_;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
    VkBufferImageCopy region = {};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {target.width, target.height, 1};
    vkCmdCopyImageToBuffer(cmd_, image_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback_, 1, &region);
    VkBufferMemoryBarrier hb = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    hb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hb.buffer = readback_;
    hb.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb, 0,
                         nullptr);
    vkEndCommandBuffer(cmd_);
    vkResetFences(device_, 1, &fence_);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    if (vkQueueSubmit(queue_, 1, &si, fence_) != VK_SUCCESS) {
        THUMB_LOG("thumbnail: %s skipped and thumbnails off for this run (the readback was not submitted)", path.c_str());
        failed_ = true;
        return true;
    }
    // The render thread does not wait for it: later ticks poll the fence (pollPending), and
    // the writer thread copies the pixels out and encodes them.
    pending_ = true;
    pendingPath_ = path;
    pendingWidth_ = target.width;
    pendingHeight_ = target.height;
    pendingSince_ = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(pendingSince_ - t0).count();
    THUMB_LOG("thumbnail: rendered %ux%u (%s rig) in %.1f ms -> %s", target.width, target.height,
              target.displayRig ? "display" : "camera", ms, path.c_str());
    return true;
}

void GsThumbnailMaker::pollPending()
{
    if (!pending_) return;
    const VkResult r = vkGetFenceStatus(device_, fence_);
    if (r == VK_NOT_READY) {
        if (std::chrono::steady_clock::now() - pendingSince_ < std::chrono::seconds(2)) return;
    }
    pending_ = false;
    if (r != VK_SUCCESS) {
        // A fence that never signalled may still have work in flight on the buffer:
        // stop using it for the rest of the run.
        THUMB_LOG("thumbnail: %s skipped and thumbnails off for this run (the readback did not finish)",
                  pendingPath_.c_str());
        failed_ = true;
        return;
    }
    Job job;
    job.path = pendingPath_;
    job.width = pendingWidth_;
    job.height = pendingHeight_;
    job.bgra = format_ == VK_FORMAT_B8G8R8A8_UNORM;
    job.fromReadback = true;
    readbackInUse_.store(true);  // the writer copies it out, then clears this
    {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_.push_back(std::move(job));
    }
    wake_.notify_all();
}

// Writer thread: the pixels of a finished readback, out of the mapped buffer.
bool GsThumbnailMaker::copyReadback(Job& job)
{
    job.rgba.resize((size_t)job.width * job.height * 4);
    void* mapped = nullptr;
    bool ok = vkMapMemory(device_, readbackMem_, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS && mapped != nullptr;
    if (ok) {
        if (!readbackCoherent_) {
            VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
            range.memory = readbackMem_;
            range.offset = 0;
            range.size = VK_WHOLE_SIZE;
            vkInvalidateMappedMemoryRanges(device_, 1, &range);
        }
        std::memcpy(job.rgba.data(), mapped, job.rgba.size());
        vkUnmapMemory(device_, readbackMem_);
    }
    readbackInUse_.store(false);
    return ok;
}

void GsThumbnailMaker::writerLoop()
{
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        wake_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
        if (jobs_.empty()) {
            if (stop_) return;
            continue;
        }
        Job job = std::move(jobs_.front());
        jobs_.pop_front();
        WrittenFn done = onWritten_;
        lock.unlock();

        // Off the render thread: the pixels, RGBA, opaque whatever the window does.
        if (job.fromReadback && !copyReadback(job)) {
            THUMB_LOG("thumbnail: %s skipped (could not map the readback)", job.path.c_str());
            if (done) done(false, job.path);
            lock.lock();
            continue;
        }
        for (size_t i = 0; i + 3 < job.rgba.size(); i += 4) {
            if (job.bgra) std::swap(job.rgba[i], job.rgba[i + 2]);
            job.rgba[i + 3] = 255;
        }
        bool ok = false;
        std::error_code ec;
        const fs::path dst(job.path);
        fs::create_directories(dst.parent_path(), ec);
        const std::string tmp = job.path + ".tmp";
        if (gsperf::writePng(tmp.c_str(), job.rgba.data(), job.width, job.height)) {
            fs::rename(fs::path(tmp), dst, ec);
            if (ec) {  // a rename over an existing file can fail on Windows: replace it
                std::error_code rec;
                fs::remove(dst, rec);
                ec.clear();
                fs::rename(fs::path(tmp), dst, ec);
            }
            ok = !ec;
        }
        if (!ok) {
            std::error_code rec;
            fs::remove(fs::path(tmp), rec);
            THUMB_LOG("thumbnail: could not write %s", job.path.c_str());
        }
        if (done) done(ok, job.path);
        lock.lock();
    }
}
