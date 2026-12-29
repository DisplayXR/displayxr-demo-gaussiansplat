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
 * The old scene stays loaded until the new one is swapped in, unless the memory rule
 * frees it first (GsKeepOldSceneWhileLoading; then OldSceneDropped() is true), but it is
 * not drawn: from Load() on, the HUD shows a wait animation in its place (gs_load_wait.h,
 * UpdateWait()). Where the HUD cannot draw one, the old scene stays on screen instead.
 * A newer Load() replaces an older one: the older is cancelled where its parser lets it
 * stop, its result is dropped, and its `done` never runs. A failure shows the old scene
 * again (if it was not dropped) and runs `done` with ok = false, where the leg shows its
 * message.
 * A scene that lands assembles from a swarm of dots (gs_reveal.h, UpdateReveal()).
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

#include "gs_load_wait.h"
#include "gs_reveal.h"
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
        if (adopting_) renderer.abortAdopt();
        Drop();  // not Cancel(): a wait already on goes on
        Submit(path, renderer.prepareConfig(), &R::prepareScene, std::move(done), std::move(stage));
        wait_.Begin(NowSeconds());
        renderer.setSceneHidden(wait_.HidesScene());
    }
    // Load now, on this thread, waiting for it (the MCP tool, deterministic capture
    // runs). Drops any background request first. Returns loadScene()'s result; nothing
    // else runs.
    template <class R>
    bool LoadNow(R& renderer, const std::string& path)
    {
        Cancel(renderer);
        reveal_.Cancel();  // the picture is the finished scene from its first frame
        renderer.setReveal(nullptr);
        return renderer.loadScene(path.c_str());
    }
    // Once a frame on the render thread, outside the renderer's beginFrame/endFrame:
    // adopts a finished scene over a few frames and runs its `done`.
    template <class R>
    void Pump(R& renderer);
    // Drop the request in flight (no `done` runs), e.g. before the device goes. The scene
    // on screen before it is drawn again.
    template <class R>
    void Cancel(R& renderer)
    {
        if (adopting_) renderer.abortAdopt();
        Drop();
        EndWait(renderer);
    }

    // A load is in flight (on the worker or uploading).
    bool Busy() const { return active_ != nullptr; }
    // Once a frame on the render thread, before the HUD and the views are drawn: the wait
    // animation's opacity now (gsbrowser::ViewerState::loading), 0 = none. `canShow`: the
    // HUD can draw it this frame; false (see-through, no HUD) keeps the old scene on
    // screen. LoadNow() hides nothing.
    template <class R>
    float UpdateWait(R& renderer, bool canShow)
    {
        wait_.SetCanShow(canShow);
        renderer.setSceneHidden(wait_.HidesScene());
        return wait_.Alpha(NowSeconds());
    }
    // Once a frame on the render thread, just before the scene's views are drawn: the
    // reveal of a scene that Pump() brought in (gs_reveal.h). `views` are the matrices
    // renderEye() is about to get. `drawn`: this frame shows the scene; the reveal starts
    // on the first one that does. `still`: the platform asks for reduced motion. True
    // while it plays or waits to.
    template <class R>
    bool UpdateReveal(R& renderer, const GsRevealView* views, int count, const GsRevealFocus& focus, bool drawn,
                      bool still)
    {
        const bool shows = drawn && renderer.hasScene() && !renderer.sceneHidden();
        renderer.setReveal(reveal_.Update(NowSeconds(), views, count, focus, shows, still));
        return reveal_.Active();
    }
    // A scene that landed assembles, or is about to.
    bool Revealing() const { return reveal_.Active(); }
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
    // The scene on screen (the new one, or the old one again) is drawn. Before `done`.
    template <class R>
    void EndWait(R& renderer)
    {
        wait_.End();
        renderer.setSceneHidden(false);
    }
    // Not in a DXR_GS_DUMP run: it saves a frame by its number, and that frame is the scene.
    static bool RevealWanted();
    static double NowSeconds()
    {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    std::shared_ptr<Shared> shared_;
    std::shared_ptr<Job> active_;  // the request in flight (render thread's view)
    bool adopting_ = false;        // active_'s scene is uploading into the renderer
    bool oldDropped_ = false;
    GsLoadWait wait_;
    GsReveal reveal_;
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
            EndWait(renderer);
            Finish(false, error);
            return;
        }
        const bool had = renderer.hasScene();
        if (!renderer.beginAdopt(std::move(prepared))) {
            if (had && !renderer.hasScene()) oldDropped_ = true;
            EndWait(renderer);
            Finish(false, renderer.lastLoadError());
            return;
        }
        adopting_ = true;
        if (had && !renderer.hasScene()) oldDropped_ = true;
    }
    const int r = renderer.adoptStep(uploadBudget_);
    if (r == 0) return;
    adopting_ = false;
    EndWait(renderer);
    if (r == 1 && RevealWanted()) reveal_.Arm();
    Finish(r == 1, r == 1 ? std::string() : renderer.lastLoadError());
}

// End the process now, without static destructors (stdout and stderr flushed): for a
// desktop leg whose loader Shutdown() returned false, so a parse still on the worker
// cannot run into a library's statics as they are destroyed.
[[noreturn]] void GsQuitWithoutWaiting(int code);
