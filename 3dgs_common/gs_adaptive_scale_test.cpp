// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//! @file  GsAdaptiveScale against simulated devices. CPU only; exit 0 = pass.

#include "gs_adaptive_scale.h"

#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const std::string& what)
{
    ++g_checks;
    if (!ok) ++g_failures;
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

bool Near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

//! A device whose frame costs `fixed + pixels * scale^2` display periods.
struct Device {
    double periodMs = 1000.0 / 60.0;
    double fixed = 0.0;
    double pixels = 1.0;
    bool vsync = true;     // a late frame waits for the next refresh, else free-running
    double capSaves = 0;   // the part of the pixel cost the splat cap takes away
    double pacing = 1.0;   // the interval of a frame in time, in periods...
    double jitter = 0.0;   // ...give or take this much, slowly

    //! The device that needs exactly one period at `s`.
    static Device FitsAt(double s, bool vsync)
    {
        Device d;
        d.pixels = 1.0 / (s * s);
        d.vsync = vsync;
        return d;
    }
};

struct Change {
    double t;
    float from, to;
};

struct Sim {
    GsAdaptiveScale ctl;
    Device dev;
    double t = 100.0;
    double debt = 0.0;  // render time not yet absorbed, in periods
    std::vector<Change> changes;

    explicit Sim(const Device& d) : dev(d) {}

    void Step(double intervalMs)
    {
        t += intervalMs / 1000.0;
        GsAdaptiveScale::Frame f;
        f.nowS = t;
        f.periodMs = dev.periodMs;
        const float before = ctl.scale();
        const bool capBefore = ctl.capped();
        if (ctl.frame(f)) changes.push_back({t, before, ctl.scale()});
        else if (before != ctl.scale() || capBefore != ctl.capped()) Check(false, "a change frame() did not report");
    }
    double Cost() const
    {
        const double s = ctl.scale();
        return dev.fixed + dev.pixels * s * s * (ctl.capped() ? 1.0 - dev.capSaves : 1.0);
    }
    void Frame()
    {
        const double cost = Cost() - 1e-6;
        double periods = std::max(1.0, cost);
        if (dev.vsync) {
            // Buffered presentation: a frame over budget skips a refresh now and
            // then, so the intervals are whole periods with the right mean.
            debt += periods;
            periods = std::floor(debt + 1e-9);
            debt -= periods;
        }
        periods *= dev.pacing + dev.jitter * std::sin(t * 1.7);  // slower than a window
        Step(periods * dev.periodMs);
    }
    void Run(double seconds)
    {
        const double end = t + seconds;
        while (t < end) Frame();
    }
    int ChangesSince(double from) const
    {
        int n = 0;
        for (const Change& c : changes) n += c.t >= from;
        return n;
    }
    float MaxSince(double from) const
    {
        float m = ctl.scale();
        for (const Change& c : changes)
            if (c.t >= from) m = std::max(m, std::max(c.from, c.to));
        return m;
    }
};

std::string Str(const char* fmt, double a, double b = 0)
{
    char buf[160];
    std::snprintf(buf, sizeof(buf), fmt, a, b);
    return buf;
}

}  // namespace

int main()
{
    for (const bool vsync : {true, false}) {
        std::printf("fits only at 0.6 (%s)\n", vsync ? "vsync" : "free-running");
        Sim s(Device::FitsAt(0.6, vsync));
        s.Run(3.0);
        Check(s.ctl.scale() <= 0.65f, Str("near its scale within 3 s: %.2f", s.ctl.scale()));
        s.Run(57.0);
        const double settled = s.t;
        s.Run(600.0);
        Check(s.ctl.scale() >= 0.55f && s.ctl.scale() <= 0.6001f, Str("settles at or just under 0.6: %.2f", s.ctl.scale()));
        const int n = s.ChangesSince(settled);
        Check(n <= 24, Str("10 minutes after settling: %.0f changes (at most one try a minute)", n));
        Check(s.MaxSince(settled) <= 0.6501f, Str("a try is one small step: %.2f", s.MaxSince(settled)));
    }

    std::printf("a fast device\n");
    {
        Sim s(Device::FitsAt(1.5, true));
        s.Run(600.0);
        Check(s.changes.empty() && Near(s.ctl.scale(), 1.0f), "stays at 1 forever");
        Sim hz(Device::FitsAt(1.01, true));
        hz.dev.periodMs = 1000.0 / 120.0;
        hz.Run(600.0);
        Check(hz.changes.empty(), "also when it only just fits, at 120 Hz");
    }

    std::printf("a device too slow at any scale\n");
    for (const double cost : {5.0, 12.0}) {
        Sim s(Device{});
        s.dev.pixels = cost;
        s.Run(cost < 6 ? 2.1 : 4.0);
        Check(Near(s.ctl.scale(), 0.5f), Str("cost %.0f periods: at the floor quickly (%.2f)", cost, s.ctl.scale()));
        s.Run(3.0);
        Check(Near(s.ctl.scale(), 0.5f) && s.ctl.capped(), "then the cap goes on");
        const double at = s.t;
        s.Run(600.0);
        Check(s.ChangesSince(at) == 0 && s.ctl.capped(), "and it stays there without thrashing");
    }

    std::printf("fits the floor only with the cap\n");
    {
        Sim s(Device{});
        s.dev.pixels = 8.0;  // 2 periods at 0.5, 0.8 with the cap
        s.dev.capSaves = 0.6;
        s.Run(6.0);
        Check(Near(s.ctl.scale(), 0.5f) && s.ctl.capped(), "at the floor with the cap within 6 s");
        s.Run(54.0);
        const double from = s.t;
        s.Run(600.0);
        const int n = s.ChangesSince(from);
        Check(s.ctl.capped() && n <= 24, Str("settles there: %.0f changes in 10 minutes", n));
        Check(Near(s.MaxSince(from), 0.5f), "a try takes the cap off and keeps the scale");
        s.ctl.reset();
        Check(s.ctl.capped(), "a new scene keeps the cap");
        s.dev = Device::FitsAt(1.5, true);
        s.Run(5.0);
        Check(!s.ctl.capped(), "a lighter scene loses the cap first");
        s.Run(35.0);
        Check(Near(s.ctl.scale(), 1.0f), "and is back at 1 within 40 s");
    }
    {
        Sim s(Device::FitsAt(0.5, true));
        s.Run(300.0);
        Check(Near(s.ctl.scale(), 0.5f) && !s.ctl.capped(), "fits the floor without it: never capped");
        Sim off(Device{});
        off.dev.pixels = 8.0;
        off.ctl.allowCap(false);
        off.Run(300.0);
        Check(Near(off.ctl.scale(), 0.5f) && !off.ctl.capped(), "not allowed: never capped");
    }

    std::printf("a remembered state\n");
    {
        Sim s(Device{});
        s.dev.pixels = 8.0;
        s.dev.capSaves = 0.6;
        s.ctl.restore(0.5f, true);
        s.Run(3.0);
        Check(s.changes.empty() && s.ctl.capped(), "is in force from the first frame");
        Sim fast(Device::FitsAt(1.5, true));
        fast.ctl.restore(0.5f, true);
        fast.Run(40.0);
        Check(Near(fast.ctl.scale(), 1.0f), "a device that can do more leaves it");
        GsAdaptiveScale c;
        c.restore(7.0f, true);
        Check(Near(c.scale(), 1.0f) && !c.capped(), "a scale too high is clamped, and has no cap");
        c.restore(0.1f, false);
        Check(Near(c.scale(), 0.5f) && !c.capped(), "so is one too low");
    }

    std::printf("hitches\n");
    {
        Sim s(Device::FitsAt(1.5, true));
        for (int i = 0; i < 40; i++) {
            s.Run(1.0);
            s.Step(400.0);
        }
        Check(s.changes.empty(), "one long frame a second never lowers the scale");
        for (int i = 0; i < 40; i++) {  // a handful of missed refreshes in a row
            s.Run(2.0);
            for (int k = 0; k < 5; k++) s.Step(2.0 * s.dev.periodMs);
        }
        Check(s.changes.empty(), "nor does a short burst of missed refreshes");
    }

    std::printf("pause\n");
    {
        Sim s(Device::FitsAt(1.5, true));
        s.Run(2.0);
        for (int i = 0; i < 200; i++) {
            s.ctl.pause(s.t);
            s.Step(60.0);
        }
        for (int i = 0; i < 14; i++) s.Step(60.0);  // the tail after the last pause: 0.84 s
        s.Run(5.0);
        Check(s.changes.empty(), "slow frames during a pause, and just after it, do not count");
        s.dev = Device::FitsAt(0.6, true);
        s.Run(5.0);
        Check(s.ctl.scale() < 0.7f, "and it measures again afterwards");
    }

    std::printf("reset (a new scene)\n");
    {
        Sim s(Device::FitsAt(0.6, true));
        s.Run(120.0);
        const float kept = s.ctl.scale();
        s.ctl.reset();
        Check(Near(s.ctl.scale(), kept), "keeps the scale");
        s.dev = Device::FitsAt(1.5, true);
        s.Run(30.0);
        Check(Near(s.ctl.scale(), 1.0f), Str("a lighter scene is back at 1 within 30 s (%.2f)", s.ctl.scale()));
    }

    std::printf("what is remembered\n");
    {
        // Steady at 0.8, then a passing load (hot, or a heavy view) takes it to the floor.
        Sim s(Device::FitsAt(0.8, false));
        float scale = -1.0f;
        bool cap = false;
        s.Run(20.0);
        Check(s.ctl.scale() < 1.0f && !s.ctl.takeStateToSave(scale, cap), "nothing before a state has held");
        while (s.t < 400.0 && !s.ctl.takeStateToSave(scale, cap)) s.Frame();
        Check(scale >= 0.75f && scale <= 0.8001f && !cap, Str("then the one that held: %.2f", scale));
        const float held = scale;
        Check(!s.ctl.takeStateToSave(scale, cap), "once");
        s.dev.pixels = 12.0;
        s.Run(10.0);
        Check(Near(s.ctl.scale(), 0.5f), "a slow stretch goes to the floor");
        Check(!s.ctl.takeStateToSave(scale, cap), "which is not remembered");
        s.dev = Device::FitsAt(0.8, false);
        int saves = 0, passing = 0;  // on the way back up: only what stood still for 30 s
        for (const double end = s.t + 300.0; s.t < end; s.Frame()) {
            if (!s.ctl.takeStateToSave(scale, cap)) continue;
            ++saves;
            passing += s.t - s.changes.back().t < 29.0 || !Near(scale, s.ctl.scale());
        }
        Check(saves > 0 && passing == 0, Str("afterwards only states that held: %.0f of them", saves));
        Check(Near(scale, held), Str("and in the end the same as before: %.2f", scale));
    }
    {
        Sim s(Device{});
        s.dev.pixels = 8.0;
        s.dev.capSaves = 0.6;
        float scale = 1.0f;
        bool cap = false;
        while (s.t < 400.0 && !s.ctl.takeStateToSave(scale, cap)) s.Frame();
        Check(Near(scale, 0.5f) && cap, "the cap is remembered with its scale");
        Sim again(s.dev);
        again.ctl.restore(scale, cap);
        bool wrote = false;
        for (int i = 0; i < 60; i++) {
            again.Run(1.0);
            wrote = wrote || again.ctl.takeStateToSave(scale, cap);
        }
        Check(!wrote, "a restored state that still holds is not written again");
        again.ctl.restore(0.5f, true);
        again.ctl.allowCap(false);
        Check(!again.ctl.takeStateToSave(scale, cap), "nor one that has not held since, with the cap off");
    }

    std::printf("a scene has loaded\n");
    {
        // From the floor, on a device that can do more: the time to the first raise, counted
        // from the end of the reveal.
        const auto firstRaise = [](bool landed) {
            Sim s(Device::FitsAt(1.5, true));
            s.ctl.restore(0.5f, false);
            if (landed) s.ctl.sceneLanded();
            for (int i = 0; i < 160; i++) {  // it assembles: slow frames that do not count
                s.ctl.pause(s.t);
                s.Step(40.0);
            }
            Check(s.changes.empty(), "nothing changes until the scene is whole");
            const double from = s.t;
            while (s.changes.empty() && s.t < from + 20.0) {
                s.ctl.sceneShown(s.t);
                s.Frame();
            }
            return s.t - from;
        };
        const double after = firstRaise(true), without = firstRaise(false);
        Check(after > 2.9 && after < 4.0, Str("the first raise comes 2 s after the pause: %.1f s", after));
        Check(without > 4.9 && without < 6.0, Str("without a load, 4 s after it: %.1f s", without));
    }
    {
        // The time after a load starts when the scene is whole, not when it lands.
        Sim s(Device::FitsAt(0.8, false));
        s.ctl.restore(0.8f, false);
        s.ctl.sceneLanded();
        for (int i = 0; i < 1000; i++) {  // covered for 40 s
            s.ctl.pause(s.t);
            s.Step(40.0);
        }
        s.dev = Device::FitsAt(0.6, false);
        const double from = s.t;
        float scale = 1.0f;
        bool cap = false;
        while (s.t < from + 300.0 && !s.ctl.takeStateToSave(scale, cap)) {
            s.ctl.sceneShown(s.t);
            s.Frame();
        }
        Check(s.t - from >= 60.0 && scale <= 0.6001f,
              Str("nothing from the 30 s after it is remembered: %.2f after %.0f s", scale, s.t - from));
    }

    std::printf("the starting state is reported once\n");
    {
        Sim s(Device{});
        s.ctl.restore(0.5f, true);
        const auto frame = [&s](bool& apply) {
            GsAdaptiveScale::Frame f;
            f.nowS = s.t += s.dev.periodMs / 1000.0;
            f.periodMs = s.dev.periodMs;
            return s.ctl.frame(f, &apply);
        };
        bool apply = false;
        Check(!frame(apply) && apply, "the first frame: to be applied, and no change");
        Check(s.ctl.lastChange().reason == dxr::AutoRenderScale::Reason::Restored, "it is the remembered one");
        Check(!frame(apply) && !apply, "the second frame: neither");
    }

    std::printf("the pixels are not the limit\n");
    {
        // As in v1.34.0: down to the last step, and it stays there.
        Sim s(Device{});
        s.dev.fixed = 2.0;
        s.dev.pixels = 0.02;
        s.Run(60.0);
        Check(Near(s.ctl.scale(), 0.5f) && s.ctl.capped(), "at the floor with the cap");
        Check(s.ctl.lastChange().reason == dxr::AutoRenderScale::Reason::Missed, "because frames were missed");
        const double from = s.t;
        s.Run(600.0);
        Check(s.ChangesSince(from) == 0, "and it stays there");
    }

    std::printf("a remembered state that no longer holds\n");
    {
        Sim s(Device::FitsAt(0.8, false));
        float scale = 1.0f;
        bool cap = false;
        while (s.t < 400.0 && !s.ctl.takeStateToSave(scale, cap)) s.Frame();
        s.dev = Device::FitsAt(0.6, false);
        int saves = 0;  // loads so often that nothing else is remembered
        for (int i = 0; i < 20; i++) {
            s.ctl.sceneLanded();
            s.ctl.sceneShown(s.t);
            for (const double end = s.t + 20.0; s.t < end; s.Frame()) saves += s.ctl.takeStateToSave(scale, cap);
        }
        Check(s.ctl.scale() < scale && saves == 0, "nothing is written: what is stored stays");
    }

    std::printf("the same scene gets lighter (no reset)\n");
    {
        Sim s(Device::FitsAt(0.6, true));
        s.Run(300.0);  // the wait is at its longest
        s.dev = Device::FitsAt(1.5, true);
        s.Run(240.0);
        Check(Near(s.ctl.scale(), 1.0f), Str("still returns to 1 (%.2f)", s.ctl.scale()));
    }

    std::printf("a raise that fails late\n");
    {
        // Fits 0.6 for good and 0.65 for 12 s (it heats up).
        Sim s(Device::FitsAt(0.6, true));
        s.Run(60.0);
        double above = 0.0;
        const double from = s.t;
        while (s.t < from + 900.0) {
            const double t0 = s.t;
            const bool high = s.ctl.scale() > 0.601f;
            s.dev.pixels = (high && above < 12.0) ? 0.9 / (s.ctl.scale() * s.ctl.scale()) : 1.0 / 0.36;
            s.Frame();
            above = high ? above + (s.t - t0) : 0.0;
        }
        const int n = s.ChangesSince(s.t - 600.0);
        Check(n <= 48, Str("the back-off still grows: %.0f changes in 10 minutes", n));
    }

    std::printf("paces a little above its period, fits up to 0.8\n");
    {
        // Every window is 1.05 +- 0.02 periods when the scale fits. (Such a device's GPU
        // reads 80% of the period at any scale; the controller does not take that number.)
        Sim s(Device::FitsAt(0.8, false));
        s.dev.pacing = 1.05;
        s.dev.jitter = 0.02;
        s.ctl.restore(0.5f, true);
        s.Run(10.0);
        Check(!s.ctl.capped(), "loses the cap");
        s.Run(50.0);
        Check(s.ctl.scale() >= 0.75f && s.ctl.scale() <= 0.8001f, Str("at 0.75 to 0.8 within a minute: %.2f", s.ctl.scale()));
        s.Run(60.0);
        const double from = s.t;
        s.Run(600.0);
        const int n = s.ChangesSince(from);
        Check(n <= 24 && s.ctl.scale() >= 0.75f && s.ctl.scale() <= 0.8001f,
              Str("and settles there: %.2f, %.0f changes in 10 minutes", s.ctl.scale(), n));
    }

    std::printf("an unknown display period\n");
    {
        Sim s(Device::FitsAt(0.6, true));
        for (int i = 0; i < 600; i++) {
            GsAdaptiveScale::Frame f;
            f.nowS = s.t += 0.05;
            if (s.ctl.frame(f)) s.changes.push_back({s.t, 0, 0});
        }
        Check(s.changes.empty(), "changes nothing");
    }

    std::printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
