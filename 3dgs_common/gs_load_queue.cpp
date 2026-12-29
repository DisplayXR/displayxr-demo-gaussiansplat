// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "gs_load_queue.h"
#include "gs_perf_knobs.h"

#include "gs_scene_loader.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#if defined(__ANDROID__)
#  include <android/log.h>
#  define GSQ_LOG(...) __android_log_print(ANDROID_LOG_INFO, "gausssplat_vk_android", __VA_ARGS__)
#else
#  define GSQ_LOG(...) do { printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)
#endif

struct GsLoadQueue::Job {
    std::string requested;
    Stage stage;
    Done done;
    GsPrepareConfig config;
    Prepare prepare = nullptr;
    std::atomic<bool> cancel{false};
    // Written by the worker under Shared::mutex.
    bool finished = false;
    bool ok = false;
    std::string path;
    std::string error;
    std::unique_ptr<GsPreparedScene> prepared;
};

struct GsLoadQueue::Shared {
    std::mutex mutex;
    std::condition_variable wake;     // a job was queued, or stop
    std::condition_variable changed;  // a job finished, or the worker ended
    std::shared_ptr<Job> queued;      // queued, not started (the newest request)
    bool stop = false;
    bool exited = false;
    std::thread thread;

    void Run()
    {
        for (;;) {
            std::shared_ptr<Job> job;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [&] { return stop || queued; });
                if (stop) break;
                job = std::move(queued);
                queued.reset();
            }
            std::string path = job->requested;
            std::string error;
            bool ok = false;
            std::unique_ptr<GsPreparedScene> prepared;
            if (!job->cancel.load()) {
                GsLoadCancelScope scope(&job->cancel);
                ok = !job->stage || job->stage(path, job->cancel);
                if (!ok && error.empty()) error = "the file could not be read";
                if (ok && !job->cancel.load()) {
                    prepared = job->prepare(path.c_str(), job->config, &error);
                    ok = prepared != nullptr;
                }
            }
            if (job->cancel.load()) {
                ok = false;
                error = "cancelled";
                prepared.reset();  // a dropped result is freed here, not on the render thread
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                job->path = path;
                job->ok = ok;
                job->error = error;
                job->prepared = std::move(prepared);
                job->finished = true;
            }
            changed.notify_all();
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            exited = true;
        }
        changed.notify_all();
    }
};

GsLoadQueue::~GsLoadQueue() { Shutdown(0); }

void GsLoadQueue::Submit(const std::string& path, const GsPrepareConfig& config, Prepare prepare, Done done,
                         Stage stage)
{
    auto job = std::make_shared<Job>();
    job->requested = path;
    job->stage = std::move(stage);
    job->done = std::move(done);
    job->config = config;
    job->prepare = prepare;
    active_ = job;
    oldDropped_ = false;
    activeSince_ = std::chrono::steady_clock::now();
    GSQ_LOG("GsLoadQueue: loading %s in the background", path.c_str());
    if (!shared_) {
        shared_ = std::make_shared<Shared>();
        std::shared_ptr<Shared> s = shared_;
        s->thread = std::thread([s] { s->Run(); });  // the worker starts with the first job
    }
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        if (shared_->queued) shared_->queued->cancel.store(true);
        shared_->queued = job;
    }
    shared_->wake.notify_one();
}

void GsLoadQueue::Drop()
{
    adopting_ = false;
    oldDropped_ = false;
    if (!active_) return;
    active_->cancel.store(true);
    if (shared_) {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        if (shared_->queued == active_) shared_->queued.reset();
    }
    active_.reset();
}

int GsLoadQueue::Take(std::unique_ptr<GsPreparedScene>& out, std::string& error)
{
    if (!active_ || !shared_) return 0;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    if (!active_->finished) return 0;
    if (!active_->ok || !active_->prepared) {
        error = active_->error.empty() ? "the scene could not be read" : active_->error;
        return -1;
    }
    out = std::move(active_->prepared);
    return 1;
}

void GsLoadQueue::Finish(bool ok, const std::string& error)
{
    std::shared_ptr<Job> job = std::move(active_);
    active_.reset();
    adopting_ = false;
    GsLoadOutcome out;
    out.ok = ok;
    out.requested = job->requested;
    {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        out.path = job->path;
    }
    out.error = ok ? std::string() : (error.empty() ? std::string("the scene could not be read") : error);
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - activeSince_).count();
    GSQ_LOG("GsLoadQueue: %s %s after %.2f s%s%s", ok ? "on screen:" : "FAILED:", job->requested.c_str(), s,
            ok ? "" : " - ", ok ? "" : out.error.c_str());
    if (job->done) job->done(out);
    // oldDropped_ stays as it was until the next Load(): `done` has run, and a failed
    // load that dropped the old scene leaves nothing on screen.
}

bool GsLoadQueue::RevealWanted()
{
    char path[512] = {0};
    return !gsperf::lookup("DXR_GS_DUMP", "debug.dxr.gs.dump", path, sizeof(path));
}

std::string GsLoadQueue::Requested() const { return active_ ? active_->requested : std::string(); }

bool GsLoadQueue::Shutdown(int waitMs)
{
    wait_.End();  // no renderer here: its cleanup(), or the next UpdateWait(), shows the scene
    if (active_) active_->cancel.store(true);
    active_.reset();
    adopting_ = false;
    oldDropped_ = false;
    if (!shared_) return true;
    std::shared_ptr<Shared> s = std::move(shared_);
    bool ended = false;
    {
        std::unique_lock<std::mutex> lock(s->mutex);
        s->stop = true;
        if (s->queued) s->queued->cancel.store(true);
        s->queued.reset();
        s->wake.notify_all();
        ended = s->changed.wait_for(lock, std::chrono::milliseconds(std::max(0, waitMs)), [&] { return s->exited; });
    }
    if (!s->thread.joinable()) return true;
    if (ended) {
        s->thread.join();
        return true;
    }
    // A parse that cannot stop yet: it holds its own reference to `s` and frees it.
    GSQ_LOG("GsLoadQueue: a load is still being read; not waiting for it");
    s->thread.detach();
    return false;
}

void GsQuitWithoutWaiting(int code)
{
    std::fflush(nullptr);
    std::_Exit(code);
}
