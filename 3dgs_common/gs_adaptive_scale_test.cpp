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
    double gpuOfCost = 0;  // report the GPU time of one view (0 = unknown): this x cost / 2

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
        if (dev.gpuOfCost > 0.0) {
            f.gpuViewMs = dev.gpuOfCost * Cost() * dev.periodMs / 2.0;
            f.gpuScale = ctl.scale();
        }
        const float before = ctl.scale();
        if (ctl.frame(f)) changes.push_back({t, before, ctl.scale()});
        else if (before != ctl.scale()) Check(false, "a change frame() did not report");
    }
    double Cost() const
    {
        const double s = ctl.scale();
        return dev.fixed + dev.pixels * s * s;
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
        const double at = s.t;
        s.Run(600.0);
        Check(s.ChangesSince(at) == 0 && Near(s.ctl.scale(), 0.5f), "and stays there without thrashing");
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

    std::printf("GPU time\n");
    {
        Sim s(Device::FitsAt(0.6, true));
        s.dev.gpuOfCost = 1.0;
        s.Run(60.0);
        const double from = s.t;
        s.Run(600.0);
        const int n = s.ChangesSince(from);
        Check(n <= 12, Str("a try that cannot fit is put off: %.0f changes in 10 minutes", n));
        // A GPU time that always reads too long only delays.
        s.ctl.reset();
        s.dev = Device::FitsAt(1.5, true);
        s.dev.gpuOfCost = 20.0;
        const float before = s.ctl.scale();
        s.Run(150.0);
        Check(s.ctl.scale() > before, "a wrong GPU time does not hold the scale down for good");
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
