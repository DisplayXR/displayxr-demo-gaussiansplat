// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//! @file  Render-quality levels and their settings file. See gs_render_quality.h.

#include "gs_render_quality.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <vector>

#if defined(_WIN32)
// Declared locally (as in gs_perf_knobs.cpp) so this TU stays free of <windows.h>.
extern "C" __declspec(dllimport) unsigned long __stdcall
GetEnvironmentVariableA(const char* lpName, char* lpBuffer, unsigned long nSize);
#endif

namespace {

// Balanced: a 1920x1080 view (one view of a full-screen 3840x2160 panel in a
// 2-view 3D mode) renders at sqrt(0.75e6 / 2073600) = 0.60, the scale measured
// to lift a full-screen 1.3 M-splat scene well off its full-size frame rate.
constexpr double kBalancedBudget = 0.75e6;
constexpr float kBalancedFloor = 0.60f;
constexpr double kPerformanceBudget = 0.45e6;
constexpr float kPerformanceFloor = 0.50f;

bool ieq(const char* a, const char* b)
{
    for (; *a && *b; ++a, ++b) {
        if (std::tolower((unsigned char)*a) != std::tolower((unsigned char)*b)) return false;
    }
    return *a == *b;
}

std::string trim(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}

std::vector<std::string> lines(const std::string& text)
{
    std::vector<std::string> out;
    std::string cur;
    for (char c : text) {
        if (c == '\n') {
            if (!cur.empty() && cur.back() == '\r') cur.pop_back();
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

//! The key of a `key=value` line, or empty for a blank / comment / malformed one.
std::string lineKey(const std::string& line)
{
    const std::string t = trim(line);
    if (t.empty() || t[0] == '#') return std::string();
    const size_t eq = t.find('=');
    if (eq == std::string::npos) return std::string();
    return trim(t.substr(0, eq));
}

std::string envValue(const char* name)
{
#if defined(_WIN32)
    // The Win32 block first, as gs_perf_knobs.cpp does: the CRT's snapshot
    // can miss a variable a `set VAR=x && app.exe` parent set.
    char buf[1024] = {0};
    const unsigned long n = GetEnvironmentVariableA(name, buf, (unsigned long)sizeof(buf));
    if (n > 0 && n < sizeof(buf)) return std::string(buf);
#endif
    const char* v = std::getenv(name);
    return (v != nullptr) ? std::string(v) : std::string();
}

}  // namespace

const char* gsRenderQualityName(GsRenderQuality q)
{
    switch (q) {
    case GsRenderQuality::Balanced:    return "balanced";
    case GsRenderQuality::Performance: return "performance";
    case GsRenderQuality::Full:
    default:                           return "full";
    }
}

const char* gsRenderQualityLabel(GsRenderQuality q)
{
    switch (q) {
    case GsRenderQuality::Balanced:    return "Balanced";
    case GsRenderQuality::Performance: return "Performance";
    case GsRenderQuality::Full:
    default:                           return "Full";
    }
}

bool gsParseRenderQuality(const char* s, GsRenderQuality& out)
{
    if (s == nullptr) return false;
    const std::string t = trim(s);
    for (int i = 0; i < kGsRenderQualityCount; i++) {
        const GsRenderQuality q = (GsRenderQuality)i;
        if (ieq(t.c_str(), gsRenderQualityName(q))) {
            out = q;
            return true;
        }
    }
    return false;
}

GsRenderQuality gsNextRenderQuality(GsRenderQuality q)
{
    return (GsRenderQuality)(((int)q + 1) % kGsRenderQualityCount);
}

float gsAutoRenderScale(uint32_t viewW, uint32_t viewH, double pixelBudget, float floor)
{
    const double px = (double)viewW * (double)viewH;
    if (!(px > pixelBudget) || px <= 0.0) return 1.0f;
    double s = std::sqrt(pixelBudget / px);
    s = std::round(s * 100.0) / 100.0;
    if (s < (double)floor) s = (double)floor;
    if (s > 1.0) s = 1.0;
    return (float)s;
}

double gsRenderQualityPixelBudget(GsRenderQuality q)
{
    switch (q) {
    case GsRenderQuality::Balanced:    return kBalancedBudget;
    case GsRenderQuality::Performance: return kPerformanceBudget;
    case GsRenderQuality::Full:
    default:                           return std::numeric_limits<double>::infinity();
    }
}

float gsRenderQualityFloor(GsRenderQuality q)
{
    switch (q) {
    case GsRenderQuality::Balanced:    return kBalancedFloor;
    case GsRenderQuality::Performance: return kPerformanceFloor;
    case GsRenderQuality::Full:
    default:                           return 1.0f;
    }
}

float gsRenderQualityScale(GsRenderQuality q, uint32_t viewW, uint32_t viewH)
{
    if (q == GsRenderQuality::Full) return 1.0f;
    return gsAutoRenderScale(viewW, viewH, gsRenderQualityPixelBudget(q), gsRenderQualityFloor(q));
}

std::string gsViewerSettingsDir()
{
#if defined(_WIN32)
    const std::string appdata = envValue("APPDATA");
    if (appdata.empty()) return std::string();
    return appdata + "\\DisplayXR\\GaussianSplat";
#elif defined(__APPLE__)
    const std::string home = envValue("HOME");
    if (home.empty()) return std::string();
    return home + "/Library/Application Support/DisplayXR/GaussianSplat";
#else
    const std::string xdg = envValue("XDG_CONFIG_HOME");
    if (!xdg.empty() && xdg[0] == '/') return xdg + "/displayxr/gaussiansplat";
    const std::string home = envValue("HOME");
    if (home.empty()) return std::string();
    return home + "/.config/displayxr/gaussiansplat";
#endif
}

std::string gsViewerSettingsPath()
{
    const std::string dir = gsViewerSettingsDir();
    if (dir.empty()) return std::string();
#if defined(_WIN32)
    return dir + "\\viewer.txt";
#else
    return dir + "/viewer.txt";
#endif
}

bool gsSettingsGet(const std::string& text, const char* key, std::string& outValue)
{
    for (const std::string& l : lines(text)) {
        if (lineKey(l) != key) continue;
        const std::string t = trim(l);
        outValue = trim(t.substr(t.find('=') + 1));
        return true;
    }
    return false;
}

std::string gsSettingsSet(const std::string& text, const char* key, const std::string& value)
{
    std::string out;
    bool written = false;
    for (const std::string& l : lines(text)) {
        if (lineKey(l) == key) {
            if (written) continue;  // a later duplicate: dropped
            out += std::string(key) + "=" + value + "\n";
            written = true;
            continue;
        }
        out += l + "\n";
    }
    if (!written) out += std::string(key) + "=" + value + "\n";
    return out;
}

bool gsLoadSetting(const std::string& path, const char* key, std::string& outValue)
{
    if (path.empty()) return false;
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    return gsSettingsGet(ss.str(), key, outValue);
}

GsRenderQuality gsLoadRenderQuality(const std::string& path, GsRenderQuality def)
{
    std::string v;
    GsRenderQuality q = def;
    if (gsLoadSetting(path, "render_quality", v) && gsParseRenderQuality(v.c_str(), q)) return q;
    return def;
}

bool gsSaveRenderQuality(const std::string& path, GsRenderQuality q)
{
    return gsSaveSetting(path, "render_quality", gsRenderQualityName(q));
}

bool gsSaveSetting(const std::string& path, const char* key, const std::string& value)
{
    if (path.empty()) return false;
    const std::filesystem::path p = std::filesystem::path(path);
    std::string text;
    {
        std::ifstream in(p, std::ios::binary);
        if (in) {
            std::stringstream ss;
            ss << in.rdbuf();
            text = ss.str();
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << gsSettingsSet(text, key, value);
    return (bool)out;
}

GsRenderQuality gsStartupRenderQuality(std::string& outSource)
{
    GsRenderQuality q = GsRenderQuality::Full;
    const std::string env = envValue("DXR_GS_QUALITY");
    if (!env.empty() && gsParseRenderQuality(env.c_str(), q)) {
        outSource = "DXR_GS_QUALITY";
        return q;
    }
    const std::string path = gsViewerSettingsPath();
    std::ifstream probe(std::filesystem::path(path), std::ios::binary);
    if (!path.empty() && probe) {
        probe.close();
        q = gsLoadRenderQuality(path, GsRenderQuality::Full);
        outSource = path;
        return q;
    }
    outSource = "default";
    return GsRenderQuality::Full;
}

bool GsRenderQualityCycler::initFromEnv()
{
    const std::string v = envValue("DXR_GS_QUALITY_CYCLE_S");
    periodS = v.empty() ? 0.0 : std::strtod(v.c_str(), nullptr);
    if (!(periodS > 0.0)) periodS = 0.0;
    startS = -1.0;
    frames = 0;
    return periodS > 0.0;
}

bool GsRenderQualityCycler::tick(double nowS, GsRenderQuality& q, std::string& outLine)
{
    if (!(periodS > 0.0)) return false;
    if (startS < 0.0) {
        startS = nowS;
        frames = 0;
        return false;
    }
    ++frames;
    const double el = nowS - startS;
    if (el < periodS) return false;
    const GsRenderQuality next = gsNextRenderQuality(q);
    char buf[200];
    std::snprintf(buf, sizeof(buf), "Render quality cycle: %s averaged %.1f fps over %.1f s (%llu frames); now %s",
                  gsRenderQualityLabel(q), el > 0.0 ? (double)frames / el : 0.0, el,
                  (unsigned long long)frames, gsRenderQualityLabel(next));
    outLine = buf;
    q = next;
    startS = nowS;
    frames = 0;
    return true;
}
