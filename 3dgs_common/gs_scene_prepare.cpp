// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "gs_scene_prepare.h"

#include "gs_sog_loader.h"
#include "gs_spz_loader.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <new>

bool GsParseSceneFile(const std::string& path, std::vector<GsVertex>& vertices, GsSceneCamera& camera,
                      std::string& error)
{
    vertices.clear();
    error.clear();
    // Cleared on EVERY load, before the format dispatch: only a SOG bundle carrying a
    // `camera` block fills it, so a .ply/.spz loaded after a photo-lifted .sog must not
    // inherit the previous file's camera and strand the viewer on the camera rig.
    camera = GsSceneCamera();
    // No dot (an extensionless path) reads as no extension, i.e. a PLY.
    const size_t dot = path.find_last_of('.');
    std::string ext = (dot == std::string::npos) ? std::string() : path.substr(dot);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)std::tolower(c); });

    // A parse failure is a RETURN, never an exception and never a crash: an
    // unsupported or corrupt file must leave the window up with a message.
    bool ok = false;
    try {
        if (ext == ".spz") {
            SpzFileInfo info;
            ok = ParseSpzFile(path, vertices, &info);
            if (!ok) error = info.error;
        } else if (ext == ".sog") {
            SogFileInfo info;
            ok = ParseSogFile(path, vertices, &info, &camera);
            if (!ok) error = info.error;
        } else {
            std::string plyError;
            ok = ParsePlyFile(path, vertices, &plyError);
            if (!ok) error = plyError == "cancelled" ? plyError : "not a readable PLY scene: " + plyError;
        }
    } catch (const std::bad_alloc&) {
        ok = false;
        error = "out of memory while loading the scene";
    }
    if (ok && GsLoadCancelled()) {
        ok = false;
        error = "cancelled";
    }
    if (!ok || vertices.empty()) {
        if (error.empty()) error = "scene file contains no gaussians";
        vertices.clear();
        vertices.shrink_to_fit();
        return false;
    }
    return true;
}

double GsOldSceneBudgetFraction(bool unified) { return unified ? 0.4 : 0.75; }

bool GsKeepOldSceneWhileLoading(const GsSceneMemory& m)
{
    if (m.oldSceneGpuBytes == 0) return true;  // nothing to free
    if (m.heapBytes > 0) {
        const double budget = (double)m.heapBytes * GsOldSceneBudgetFraction(m.unified);
        const double need = (double)m.oldSceneGpuBytes + (double)m.newVertexBytes +
                            (m.unified ? (double)m.newCpuBytes : 0.0);
        if (need > budget) return false;
    }
    if (m.availableBytes > 0 && m.newVertexBytes + kGsMinFreeAfterUploadBytes > m.availableBytes) return false;
    return true;
}

uint64_t GsAvailableSystemMemory()
{
#if defined(__linux__) || defined(__ANDROID__)
    FILE* f = std::fopen("/proc/meminfo", "r");
    if (f == nullptr) return 0;
    char line[256];
    uint64_t kb = 0;
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        unsigned long long v = 0;
        if (std::sscanf(line, "MemAvailable: %llu kB", &v) == 1) {
            kb = (uint64_t)v;
            break;
        }
    }
    std::fclose(f);
    return kb * 1024ull;
#else
    return 0;
#endif
}
