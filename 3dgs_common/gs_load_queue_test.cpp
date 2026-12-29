// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// gs_load_queue_test: loading in the background (gs_load_queue.h) with a stand-in renderer,
// the old-scene memory rule (gs_scene_prepare.h), and a PLY parse that stops when cancelled.
// No Vulkan. Exit 0 = pass.

#include "gs_load_queue.h"
#include "gs_scene_loader.h"
#include "gs_scene_prepare.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool ok, const char* what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        std::printf("FAIL: %s\n", what);
    }
}

// A renderer with the two-half load's shape. A "scene" is a path; "slow*" takes a while to
// prepare (and stops when cancelled), "bad*" fails to prepare, "nogpu*" fails to adopt.
struct FakeRenderer {
    std::string scene;      // on screen
    std::string adopting;   // uploading
    int steps = 0;
    std::string error;
    bool dropOld = false;   // the memory rule frees the old scene at beginAdopt
    bool hidden = false;    // the scene is not drawn
    void setSceneHidden(bool h) { hidden = h; }
    bool sceneHidden() const { return hidden; }
    float reveal = 1.0f;    // how far the scene is assembled in the next picture
    void setReveal(const GsRevealBlock* b) { reveal = b ? b->amount : 1.0f; }

    GsPrepareConfig prepareConfig() const { return GsPrepareConfig(); }
    static std::unique_ptr<GsPreparedScene> prepareScene(const char* path, const GsPrepareConfig&, std::string* err)
    {
        const std::string p = path;
        if (p.rfind("slow", 0) == 0) {
            for (int i = 0; i < 200; i++) {
                if (GsLoadCancelled()) {
                    if (err) *err = "cancelled";
                    return nullptr;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        if (p.rfind("bad", 0) == 0) {
            if (err) *err = "not a scene";
            return nullptr;
        }
        auto s = std::make_unique<GsPreparedScene>();
        s->path = p;
        s->vertices.resize(3);
        return s;
    }
    bool loadScene(const char* path)
    {
        scene = path;
        return true;
    }
    bool hasScene() const { return !scene.empty(); }
    const std::string& lastLoadError() const { return error; }
    bool beginAdopt(std::unique_ptr<GsPreparedScene> p)
    {
        if (dropOld) scene.clear();
        if (p->path.rfind("nogpu", 0) == 0) {
            error = "not enough GPU memory";
            return false;
        }
        adopting = p->path;
        steps = 0;
        return true;
    }
    int adoptStep(uint64_t)
    {
        if (++steps < 3) return 0;  // three frames
        scene = adopting;
        adopting.clear();
        return 1;
    }
    void abortAdopt() { adopting.clear(); }
};

// Pump until `queue` is idle or `ms` passed.
bool PumpUntilIdle(GsLoadQueue& queue, FakeRenderer& r, int ms)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (queue.Busy() && std::chrono::steady_clock::now() < end) {
        queue.Pump(r);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return !queue.Busy();
}

void TestQueue()
{
    FakeRenderer r;
    r.scene = "old";
    GsLoadQueue queue;
    std::vector<std::string> done;
    auto note = [&](const GsLoadOutcome& o) { done.push_back((o.ok ? "ok:" : "fail:") + o.requested); };

    // The old scene stays loaded until the new one is swapped in.
    queue.Load(r, "a", note);
    Check(queue.Busy(), "busy after Load");
    Check(r.scene == "old", "old scene stays while loading");
    Check(PumpUntilIdle(queue, r, 2000), "a lands");
    Check(r.scene == "a" && done.size() == 1 && done[0] == "ok:a", "a on screen, its done ran once");

    // A newer request replaces an older one: the older's done never runs.
    done.clear();
    queue.Load(r, "slow-b", note);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    queue.Pump(r);
    queue.Load(r, "c", note);
    Check(PumpUntilIdle(queue, r, 3000), "c lands");
    Check(r.scene == "c", "c on screen");
    Check(done.size() == 1 && done[0] == "ok:c", "only c's done ran");

    // A failure leaves the scene on screen and says why.
    done.clear();
    std::string why;
    queue.Load(r, "bad-d", [&](const GsLoadOutcome& o) {
        done.push_back((o.ok ? "ok:" : "fail:") + o.requested);
        why = o.error;
    });
    Check(PumpUntilIdle(queue, r, 2000), "bad-d finishes");
    Check(r.scene == "c", "a failed parse keeps the scene");
    Check(done.size() == 1 && done[0] == "fail:bad-d" && why == "not a scene", "failure reported with its reason");

    // A failed adoption keeps it too.
    done.clear();
    queue.Load(r, "nogpu-e", note);
    Check(PumpUntilIdle(queue, r, 2000), "nogpu-e finishes");
    Check(r.scene == "c" && done.size() == 1 && done[0] == "fail:nogpu-e", "a failed upload keeps the scene");

    // The memory rule dropped the old scene: the queue says so while it loads.
    r.dropOld = true;
    queue.Load(r, "f", note);
    bool sawDropped = false;
    for (int i = 0; i < 1000 && queue.Busy(); i++) {
        queue.Pump(r);
        if (queue.OldSceneDropped()) sawDropped = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    Check(sawDropped && r.scene == "f", "OldSceneDropped while the new one uploads");
    r.dropOld = false;

    // Cancel drops a request in flight; nothing runs.
    done.clear();
    queue.Load(r, "slow-g", note);
    queue.Cancel(r);
    Check(!queue.Busy(), "idle after Cancel");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    queue.Pump(r);
    Check(done.empty() && r.scene == "f", "a cancelled load runs no done and changes nothing");

    // A staging step runs on the worker and may replace the path; false fails the load.
    done.clear();
    std::thread::id stageThread;
    queue.Load(r, "asset-h", note, [&](std::string& path, const std::atomic<bool>&) {
        stageThread = std::this_thread::get_id();
        path = "copied-h";
        return true;
    });
    Check(PumpUntilIdle(queue, r, 2000), "asset-h lands");
    Check(r.scene == "copied-h" && stageThread != std::this_thread::get_id(), "the stage ran on the worker");
    queue.Load(r, "asset-i", note, [](std::string&, const std::atomic<bool>&) { return false; });
    Check(PumpUntilIdle(queue, r, 2000), "asset-i finishes");
    Check(r.scene == "copied-h" && done.back() == "fail:asset-i", "a failed stage fails the load");

    // Shutdown does not wait for a long parse.
    queue.Load(r, "slow-j", note);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const auto t0 = std::chrono::steady_clock::now();
    queue.Shutdown(0);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    Check(ms < 200.0, "Shutdown(0) returns at once");
    // A later Load starts a new worker.
    queue.Load(r, "k", note);
    Check(PumpUntilIdle(queue, r, 2000) && r.scene == "k", "a load after Shutdown works");
}

// The old scene is hidden from Load() until the load is over, however it ends.
void TestWait()
{
    FakeRenderer r;
    r.scene = "old";
    GsLoadQueue queue;
    bool hiddenInDone = true;
    auto note = [&](const GsLoadOutcome&) { hiddenInDone = r.hidden; };

    queue.Load(r, "slow-a", note);
    Check(!r.hidden, "no HUD known yet: the old scene stays on screen");
    queue.Cancel(r);

    Check(queue.UpdateWait(r, true) == 0.0f && !r.hidden, "idle: nothing hidden, no animation");
    queue.Load(r, "b", note);
    Check(r.hidden && r.scene == "old", "hidden, and still loaded, from the moment the load begins");
    Check(PumpUntilIdle(queue, r, 2000), "b lands");
    Check(!r.hidden && !hiddenInDone, "the new scene shows, already in done");
    Check(queue.UpdateWait(r, true) == 0.0f, "no animation once it landed");

    hiddenInDone = true;
    queue.Load(r, "bad-c", note);
    Check(r.hidden, "hidden while bad-c loads");
    Check(PumpUntilIdle(queue, r, 2000), "bad-c finishes");
    Check(!r.hidden && !hiddenInDone && r.scene == "b", "a failed parse shows the old scene again");
    hiddenInDone = true;
    queue.Load(r, "nogpu-d", note);
    Check(PumpUntilIdle(queue, r, 2000), "nogpu-d finishes");
    Check(!r.hidden && !hiddenInDone && r.scene == "b", "a failed upload shows the old scene again");

    queue.Load(r, "slow-e", note);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    Check(queue.UpdateWait(r, true) == 1.0f && r.hidden, "the animation is in");
    queue.Load(r, "slow-f", note);
    Check(queue.UpdateWait(r, true) == 1.0f && r.hidden, "a load that replaces another goes on with the same wait");
    Check(queue.UpdateWait(r, false) == 0.0f && !r.hidden, "see-through turned on: the old scene is back");
    Check(queue.UpdateWait(r, true) == 1.0f && r.hidden, "... and off again");
    queue.Cancel(r);
    Check(!r.hidden, "a cancelled load shows the old scene again");

    queue.Load(r, "slow-g", note);
    Check(queue.LoadNow(r, "h") && !r.hidden && r.scene == "h", "LoadNow hides nothing");

    queue.Load(r, "slow-i", note);
    queue.Shutdown(0);
    Check(queue.UpdateWait(r, true) == 0.0f && !r.hidden, "no wait left after Shutdown");
}

// A scene that Load() brought in assembles from the first frame that shows it; one that
// failed, was cancelled or came through LoadNow() is there at once.
void TestReveal()
{
    FakeRenderer r;
    r.scene = "old";
    GsLoadQueue queue;
    queue.UpdateWait(r, true);
    const float view[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, -2, 1};
    const float proj[16] = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, -1, -1, 0, 0, -0.1f, 0};
    const GsRevealView eye = {view, proj};
    const GsRevealFocus focus = GsRevealFocus::At(0, 0, 0);
    auto frame = [&](bool drawn, bool still = false) { return queue.UpdateReveal(r, &eye, 1, focus, drawn, still); };
    auto note = [](const GsLoadOutcome&) {};

    Check(!frame(true) && r.reveal == 1.0f, "nothing landed: the scene is as it is");
    queue.Load(r, "a", note);
    Check(!frame(true) && r.reveal == 1.0f, "nothing assembles while the load is on");
    Check(PumpUntilIdle(queue, r, 2000) && queue.Revealing(), "a lands, ready to assemble");
    Check(frame(false) && r.reveal == 1.0f, "the Library covers it: waiting");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Check(frame(true) && r.reveal == 0.0f, "the first frame that shows it is the start");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Check(frame(true) && r.reveal > 0.0f && r.reveal < 1.0f, "... and it goes on");
    Check(queue.LoadNow(r, "b") && r.reveal == 1.0f && !queue.Revealing(), "LoadNow shows its scene at once");
    Check(!frame(true) && r.reveal == 1.0f, "... in every frame");

    queue.Load(r, "bad-c", note);
    Check(PumpUntilIdle(queue, r, 2000) && !queue.Revealing(), "a failed load: the old scene is just back");
    queue.Load(r, "slow-d", note);
    queue.Cancel(r);
    Check(!queue.Revealing(), "a cancelled load: the same");
    queue.Load(r, "e", note);
    Check(PumpUntilIdle(queue, r, 2000), "e lands");
    Check(!frame(true, true) && r.reveal == 1.0f && !queue.Revealing(), "reduced motion: there at once");
}

void TestMemoryRule()
{
    const uint64_t MB = 1ull << 20, GB = 1ull << 30;
    GsSceneMemory m;
    m.heapBytes = 8 * GB;
    m.newVertexBytes = 500 * MB;
    m.newCpuBytes = 500 * MB;
    Check(GsKeepOldSceneWhileLoading(m), "no old scene: nothing to free");
    m.oldSceneGpuBytes = 1 * GB;
    Check(GsKeepOldSceneWhileLoading(m), "desktop: 1.5 GB of 8 keeps the old scene");
    m.oldSceneGpuBytes = 6 * GB;
    Check(!GsKeepOldSceneWhileLoading(m), "desktop: 6.5 GB of 8 frees it");
    m.unified = true;
    m.oldSceneGpuBytes = 2 * GB;
    Check(GsKeepOldSceneWhileLoading(m), "unified: 3 GB of 8 (budget 3.2) keeps it");
    m.oldSceneGpuBytes = 2 * GB + 300 * MB;
    Check(!GsKeepOldSceneWhileLoading(m), "unified: the CPU copy counts too");
    m.oldSceneGpuBytes = 100 * MB;
    m.availableBytes = 900 * MB;
    Check(!GsKeepOldSceneWhileLoading(m), "the upload must leave 512 MB free");
    m.availableBytes = 2 * GB;
    Check(GsKeepOldSceneWhileLoading(m), "enough free memory");
    m.heapBytes = 0;
    m.availableBytes = 0;
    m.oldSceneGpuBytes = 100 * GB;
    Check(GsKeepOldSceneWhileLoading(m), "nothing known: keep it (allocation failure frees it)");
}

// A standard 62-float little-endian PLY of `n` gaussians.
std::string WritePly(size_t n)
{
    const std::string path = (std::filesystem::temp_directory_path() / "gs_load_queue_test.ply").string();
    std::ofstream f(path, std::ios::binary);
    f << "ply\nformat binary_little_endian 1.0\nelement vertex " << n << "\n";
    const char* names[] = {"x", "y", "z", "nx", "ny", "nz", "f_dc_0", "f_dc_1", "f_dc_2"};
    for (const char* p : names) f << "property float " << p << "\n";
    for (int i = 0; i < 45; i++) f << "property float f_rest_" << i << "\n";
    f << "property float opacity\nproperty float scale_0\nproperty float scale_1\nproperty float scale_2\n";
    f << "property float rot_0\nproperty float rot_1\nproperty float rot_2\nproperty float rot_3\nend_header\n";
    std::vector<float> rec(62, 0.0f);
    rec[58] = 1.0f;  // rot_0
    for (size_t i = 0; i < n; i++) f.write(reinterpret_cast<const char*>(rec.data()), sizeof(float) * rec.size());
    return path;
}

void TestPlyCancel()
{
    const std::string path = WritePly(200000);
    std::vector<GsVertex> v;
    std::string err;
    Check(ParsePlyFile(path, v, &err) && v.size() == 200000, "the PLY parses");
    std::atomic<bool> cancel{true};
    {
        GsLoadCancelScope scope(&cancel);
        v.clear();
        Check(!ParsePlyFile(path, v, &err) && err == "cancelled" && v.empty(), "a cancelled parse stops");
        GsSceneCamera cam;
        Check(!GsParseSceneFile(path, v, cam, err) && err == "cancelled", "GsParseSceneFile says cancelled");
    }
    Check(!GsLoadCancelled(), "the scope ends with its block");
    // Another thread's flag is not this one's.
    std::atomic<bool> other{true};
    bool seenThere = false;
    std::thread t([&] {
        GsLoadCancelScope scope(&other);
        seenThere = GsLoadCancelled();
    });
    t.join();
    Check(seenThere && !GsLoadCancelled(), "the flag is per thread");
    std::filesystem::remove(path);
}

}  // namespace

int main()
{
    TestQueue();
    TestWait();
    TestReveal();
    TestMemoryRule();
    TestPlyCancel();
    std::printf("gs_load_queue_test: %d/%d checks passed\n", g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
