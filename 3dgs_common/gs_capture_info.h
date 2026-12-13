// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief What a photo-lifted scene's file says about the camera it came from.
 *
 * The Info panel (More > Info) and the chip shown when such a scene opens, on
 * every leg. Only what the file's camera block carries (gs_sog_loader.cpp): the
 * device (`camera.device.make` / `.model`), the focal length as a 35 mm
 * equivalent (from the intrinsics, fx / width x 36 mm, as the gallery shows it),
 * the stereo baseline (`camera.stereo.baseline_m`) and the image size. A field
 * the file lacks is left out, never filled in; no name is ever spelled here.
 * A block marked `"kind": "authored"` (a chosen viewpoint on a site scan, not a
 * capture) shows nothing: its intrinsics and baseline describe no camera.
 */
#pragma once

#include "gs_scene_loader.h"  // GsSceneCamera

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

//! "Make Model", with the make dropped when the model already starts with it.
inline std::string GsCaptureDevice(const GsSceneCamera& c) {
    if (c.deviceModel.empty()) return c.deviceMake;
    if (c.deviceMake.empty()) return c.deviceModel;
    if (c.deviceModel.compare(0, c.deviceMake.size(), c.deviceMake) == 0) return c.deviceModel;
    return c.deviceMake + " " + c.deviceModel;
}

//! The 35 mm-equivalent focal length in mm, 0 when the intrinsics do not give one.
inline float GsCaptureFocal35(const GsSceneCamera& c) {
    if (!(c.fx > 0.0f) || c.width <= 0) return 0.0f;
    return c.fx / (float)c.width * 36.0f;
}

//! The Info panel's lines for the loaded scene's capture camera; empty when the
//! scene carries no camera block (an object scan) or an authored viewpoint.
inline std::vector<std::string> GsCaptureInfoLines(const GsSceneCamera& c) {
    std::vector<std::string> out;
    if (!c.present || c.authored) return out;
    char buf[160];
    const std::string dev = GsCaptureDevice(c);
    if (!dev.empty()) out.push_back("Captured with: " + dev);
    if (const float f = GsCaptureFocal35(c); f > 0.0f) {
        snprintf(buf, sizeof(buf), "Focal length: %.0f mm (35 mm equiv.)", f);
        out.push_back(buf);
    }
    if (c.hasStereo && c.baselineM > 0.0f) {
        snprintf(buf, sizeof(buf), "Stereo baseline: %.0f mm", c.baselineM * 1000.0f);
        out.push_back(buf);
    }
    if (c.width > 0 && c.height > 0) {
        snprintf(buf, sizeof(buf), "Captured image: %d x %d", c.width, c.height);
        out.push_back(buf);
    }
    return out;
}

//! The short chip shown when the scene opens ("Make Model · 21 mm eq. · B 63 mm");
//! empty when there is nothing to say.
inline std::string GsCaptureChip(const GsSceneCamera& c) {
    if (!c.present || c.authored) return std::string();
    std::string s = GsCaptureDevice(c);
    char buf[64];
    auto add = [&s](const char* part) {
        if (!s.empty()) s += " \xC2\xB7 ";  // a middle dot
        s += part;
    };
    if (const float f = GsCaptureFocal35(c); f > 0.0f) {
        snprintf(buf, sizeof(buf), "%.0f mm eq.", f);
        add(buf);
    }
    if (c.hasStereo && c.baselineM > 0.0f) {
        snprintf(buf, sizeof(buf), "baseline %.0f mm", c.baselineM * 1000.0f);
        add(buf);
    }
    return s;
}
