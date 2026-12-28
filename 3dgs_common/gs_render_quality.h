// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  "Render quality": the user-facing choice of how many pixels each
 *         view is rendered at, and where the choice is remembered.
 *
 * Both splat renderers can render a view at a fraction of its size and scale
 * the result up (their render scale). Splats are soft, and on a large window
 * the cost is per pixel (overdraw), so rendering fewer pixels is the lever that
 * moves the frame rate there. This header turns that lever into three levels:
 *
 *   Full         every pixel (scale 1). The default.
 *   Balanced     full size until a view has more than ~0.75 Mpx, then scaled so
 *                it renders about that many, never below 0.6. A view of a
 *                full-screen 3840x2160 panel in a 2-view 3D mode (1920x1080)
 *                lands at 0.60; a window never scales.
 *   Performance  the same rule with ~0.45 Mpx and a 0.5 floor.
 *
 * The scale is a function of the view size, so it follows a window resize, a
 * full-screen toggle and a rendering-mode change on its own. Both renderers
 * render into a target allocated at the full view size and use a corner of it,
 * so changing the level re-creates nothing: it takes effect on the next frame.
 *
 * DXR_GS_SCALE (gs_perf_knobs.h), when set, wins over the level: it is the A/B
 * lever and a benchmark that sets it must get exactly that scale.
 *
 * The level is remembered per user in a small key=value text file,
 * gsViewerSettingsPath() (`render_quality=balanced`). DXR_GS_QUALITY=
 * full|balanced|performance overrides the remembered level for one launch.
 *
 * Pure C++ (no Vulkan): gs_render_quality_test checks the scale function and the
 * settings text without a device.
 */
#pragma once

#include <cstdint>
#include <string>

enum class GsRenderQuality { Full = 0, Balanced = 1, Performance = 2 };

constexpr int kGsRenderQualityCount = 3;

//! "full" / "balanced" / "performance": the settings-file and env spelling.
const char* gsRenderQualityName(GsRenderQuality q);
//! "Full" / "Balanced" / "Performance": what a menu or a toast shows.
const char* gsRenderQualityLabel(GsRenderQuality q);
//! Case-insensitive parse of gsRenderQualityName(). False (out untouched) on
//! anything else.
bool gsParseRenderQuality(const char* s, GsRenderQuality& out);
//! Full -> Balanced -> Performance -> Full (the key that cycles it).
GsRenderQuality gsNextRenderQuality(GsRenderQuality q);

//! The automatic rule: the scale at which a `viewW` x `viewH` view renders
//! about `pixelBudget` pixels, clamped to [floor, 1] and rounded to 0.01.
//! Non-increasing in the view's pixel count; exactly 1 at or under the budget.
float gsAutoRenderScale(uint32_t viewW, uint32_t viewH, double pixelBudget, float floor);

//! The level's parameters (Full: an infinite budget, i.e. always 1).
double gsRenderQualityPixelBudget(GsRenderQuality q);
float gsRenderQualityFloor(GsRenderQuality q);

//! The scale a view of this size renders at under this level.
float gsRenderQualityScale(GsRenderQuality q, uint32_t viewW, uint32_t viewH);

// ── Remembering the choice ────────────────────────────────────────────────

//! The per-user directory the viewer keeps its settings in:
//!   %APPDATA%\DisplayXR\GaussianSplat                        (Windows)
//!   ~/Library/Application Support/DisplayXR/GaussianSplat    (macOS)
//!   $XDG_CONFIG_HOME/displayxr/gaussiansplat (~/.config/...) (Linux)
//! Empty when the base variable is unset (then nothing is remembered).
std::string gsViewerSettingsDir();
//! gsViewerSettingsDir() + "/viewer.txt", or empty.
std::string gsViewerSettingsPath();

//! The value of `key` in key=value settings text (one per line, `#` comments,
//! surrounding blanks ignored). False when absent.
bool gsSettingsGet(const std::string& text, const char* key, std::string& outValue);
//! `text` with `key` set to `value`: the first `key=` line is replaced, any
//! later duplicate dropped, every other line kept as it was; appended when
//! absent. Always ends in a newline.
std::string gsSettingsSet(const std::string& text, const char* key, const std::string& value);

//! The value of `key` in the settings file `path`. False when the file or the key
//! is missing.
bool gsLoadSetting(const std::string& path, const char* key, std::string& outValue);
//! Write `key`=`value` into `path`, keeping every other line. Creates the directory.
//! False on any I/O failure.
bool gsSaveSetting(const std::string& path, const char* key, const std::string& value);

//! The remembered level in `path` (`render_quality=`), or `def` when the file
//! or the key is missing or unreadable.
GsRenderQuality gsLoadRenderQuality(const std::string& path, GsRenderQuality def);
//! Write `q` into `path`, keeping every other line. Creates the directory.
//! False on any I/O failure.
bool gsSaveRenderQuality(const std::string& path, GsRenderQuality q);

//! The level a leg starts with: DXR_GS_QUALITY when set and valid, else the
//! remembered one, else Full. `outSource` receives "DXR_GS_QUALITY", the
//! settings path, or "default" — for the one startup log line.
GsRenderQuality gsStartupRenderQuality(std::string& outSource);

// ── Unattended A/B: step through the levels on a timer ────────────────────

/*!
 * DXR_GS_QUALITY_CYCLE_S=<seconds>: a measurement aid. Every `period` seconds
 * the leg moves to the next level (not remembered) and logs the mean frame
 * rate of the level it leaves, so one run measures all three without a key
 * press — the only way to drive it where synthetic key events need a
 * permission the harness lacks. Unset or <= 0: never fires.
 */
struct GsRenderQualityCycler {
    double periodS = 0.0;
    double startS = -1.0;
    uint64_t frames = 0;

    //! Read DXR_GS_QUALITY_CYCLE_S. True when the cycler is armed.
    bool initFromEnv();
    //! Call once per rendered frame with a monotonic time in seconds. Returns
    //! true when it stepped `q`; `outLine` then says what was measured.
    bool tick(double nowS, GsRenderQuality& q, std::string& outLine);
};
