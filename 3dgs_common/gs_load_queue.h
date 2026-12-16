// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Scenes load in the background, on every leg.
 *
 * A scene used to be read, parsed and prepared on the thread that renders: a large
 * file froze the window for as long as it took (and on Android, Home during it ended
 * in "app not responding", since the activity waits for that thread). GsLoadQueue
 * splits a load in two (gs_scene_prepare.h):
 *
 *   1. on its own worker thread: an optional staging step (Android copies an APK asset
 *      out first), then <Renderer>::prepareScene(): read, parse, decode and every CPU
 *      derivation, into a GsPreparedScene;
 *   2. on the render thread, in Pump(): the vertex upload into a new buffer, at most a
 *      budget of bytes a frame, then the swap.
 *
 * The scene on screen stays there, and usable, until the new one is swapped in, unless
 * the memory rule frees it first (GsKeepOldSceneWhileLoading; then OldSceneDropped()
 * is true and the leg shows its backdrop with "Loading..."). A newer Load() replaces
 * an older one: the older is cancelled where its parser lets it stop, its result is
 * dropped, and its `done` never runs. A failure leaves the old scene (if it was not
 * dropped) and runs `done` with ok = false, where the leg shows its message.
 * Everything that depends on "loaded" (framing, viewpoints, the backdrop, the
 * thumbnail, Recent, the title, the MCP state) goes in `done`, which runs on the
 * render thread right after the swap, in the order it always ran.
 *
 * Shutdown() does not wait for a long parse: the worker owns nothing but its own job,
 * so it is left to finish by itself (desktop legs then end the process without running
 * static destructors under it; see QuitWithoutWaiting()).
 *
 * The same structure and names as the Model Viewer's ModelLoadQueue. The renderer
 * methods are templates, so one queue serves GsRenderer, GsAdrenoRenderer and
 * GsAutoRenderer alike.
 *
 * Threads: everything is render-thread only, except where noted.
 */
#pragma once

#include "gs_scene_prepare.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

struct GsLoadOutcome {
    bool ok = false;
    std::string requested;  // the path or name Load() was given
    std::string path;       // the file that was read (after a staging step)
    std::string error;      // why it failed (empty on success)
};

class GsLoadQueue {
public:
    // On the worker, before the parse: may replace `path` (e.g. with a copy it made)
    // and should give up when `cancel` becomes true. False: the load fails.
    using Stage = std::function<bool(std::string& path, const std::atomic<bool>& cancel)>;
    using Done = std::function<void(const GsLoadOutcome& outcome)>;
    using Prepare = std::unique_ptr<GsPreparedScene> (*)(const char* path, const GsPrepareConfig& config,
                                                         std::string* error);

    GsLoadQueue() = default;
    ~GsLoadQueue();  // Shutdown(0)
    GsLoadQueue(const GsLoadQueue&) = delete;
    GsLoadQueue& operator=(const GsLoadQueue&) = delete;

    // Bytes uploaded per Pump(). Default 48 MB.
    void SetUploadBudget(uint64_t bytes) { uploadBudget_ = bytes ? bytes : 1; }

    // Load `path` into `renderer`, in the background. Replaces any earlier request that
    // is not on screen yet.
    template <class R>
    void Load(R& renderer, const std::string& path, Done done, Stage stage = Stage())
    {
        Cancel(renderer);
        Submit(path, renderer.prepareConfig(), &R::prepareScene, std::move(done), std::move(stage));
    }
    // Load now, on this thread, waiting for it (the MCP tool, deterministic capture
    // runs). Drops any background request first. Returns loadScene()'s result; nothing
    // else runs.
    template <class R>
    bool LoadNow(R& renderer, const std::string& path)
    {
        Cancel(renderer);
        return renderer.loadScene(path.c_str());
    }
    // Once a frame on the render thread, outside the renderer's beginFrame/endFrame:
    // adopts a finished scene over a few frames and runs its `done`.
    template <class R>
    void Pump(R& renderer);
    // Drop the request in flight (no `done` runs), e.g. before the device goes.
    template <class R>
    void Cancel(R& renderer)
    {
        if (adopting_) renderer.abortAdopt();
        Drop();
    }

    // A load is in flight (on the worker or uploading).
    bool Busy() const { return active_ != nullptr; }
    // Busy for longer than `afterSeconds`: time to say "Loading...".
    bool ShowLoading(double afterSeconds = 0.3) const;
    // The memory rule freed the old scene for the load in flight: nothing is on screen
    // until it lands.
    bool OldSceneDropped() const { return active_ != nullptr && oldDropped_; }
    // The path or name the load in flight was given ("" when none).
    std::string Requested() const;

    // Stop the worker. Waits up to `waitMs` for it to notice; true when it ended. False:
    // a parse is still running and was left to end by itself. A later Load() starts a
    // new worker (Android's activity can come back in the same process).
    bool Shutdown(int waitMs);

private:
    struct Job;
    struct Shared;
    void Submit(const std::string& path, const GsPrepareConfig& config, Prepare prepare, Done done, Stage stage);
    void Drop();
    // Render thread: the worker's result, once it finished. 0 = not yet, 1 = `out` holds
    // it, -1 = it failed (`error`).
    int Take(std::unique_ptr<GsPreparedScene>& out, std::string& error);
    void Finish(bool ok, const std::string& error);
    std::shared_ptr<Shared> shared_;
    std::shared_ptr<Job> active_;  // the request in flight (render thread's view)
    bool adopting_ = false;        // active_'s scene is uploading into the renderer
    bool oldDropped_ = false;
    uint64_t uploadBudget_ = 48ull << 20;
    std::chrono::steady_clock::time_point activeSince_;
};

template <class R>
void GsLoadQueue::Pump(R& renderer)
{
    if (!active_) return;
    if (!adopting_) {
        std::unique_ptr<GsPreparedScene> prepared;
        std::string error;
        const int t = Take(prepared, error);
        if (t == 0) return;
        if (t < 0) {
            Finish(false, error);
            return;
        }
        const bool had = renderer.hasScene();
        if (!renderer.beginAdopt(std::move(prepared))) {
            if (had && !renderer.hasScene()) oldDropped_ = true;
            Finish(false, renderer.lastLoadError());
            return;
        }
        adopting_ = true;
        if (had && !renderer.hasScene()) oldDropped_ = true;
    }
    const int r = renderer.adoptStep(uploadBudget_);
    if (r == 0) return;
    adopting_ = false;
    Finish(r == 1, r == 1 ? std::string() : renderer.lastLoadError());
}

// End the process now, without static destructors (stdout and stderr flushed): for a
// desktop leg whose loader Shutdown() returned false, so a parse still on the worker
// cannot run into a library's statics as they are destroyed.
[[noreturn]] void GsQuitWithoutWaiting(int code);
