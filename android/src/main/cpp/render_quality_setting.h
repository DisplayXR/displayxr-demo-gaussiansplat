// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The Android leg's "Render quality" setting: Auto (the default), Full, Balanced or
// Performance. Auto drives the renderer's scale override from GsAdaptiveScale; the
// other three are the levels every leg has (gs_render_quality.h). Remembered in
// <app files>/viewer.txt (`render_quality=auto`); debug.dxr.gs.quality (or
// DXR_GS_QUALITY) overrides the remembered choice at launch.
//
// Everything runs on the thread that renders, between frames.
#pragma once

#include "gs_adaptive_scale.h"
#include "gs_adreno_renderer.h"
#include "gs_perf_knobs.h"
#include "gs_render_quality.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <strings.h>

class RenderQualitySetting
{
public:
	//! `dir`: the app's files directory ("" = nothing is remembered). Returns the line to log.
	std::string init(GsAdrenoRenderer &gs, const std::string &dir)
	{
		path_ = dir.empty() ? std::string() : dir + "/viewer.txt";
		const char *source = "default";
		std::string saved;
		if (gsLoadSetting(path_, "render_quality", saved) && parse(saved.c_str())) source = "remembered";
		char v[64] = {0};
		if (gsperf::lookup("DXR_GS_QUALITY", "debug.dxr.gs.quality", v, sizeof(v)) && parse(v))
			source = "debug.dxr.gs.quality";
		apply(gs);
		return std::string("Render quality: ") + label() + " (" + source + ")";
	}

	//! The next (+1) or previous (-1) of Auto, Full, Balanced, Performance. Remembered.
	void step(GsAdrenoRenderer &gs, int dir)
	{
		constexpr int kCount = kGsRenderQualityCount + 1;  // the levels, and Auto
		const int at = (auto_ ? 0 : 1 + (int)level_) + (dir < 0 ? kCount - 1 : 1);
		auto_ = at % kCount == 0;
		if (!auto_) level_ = (GsRenderQuality)(at % kCount - 1);
		apply(gs);
		gsSaveSetting(path_, "render_quality", auto_ ? "auto" : gsRenderQualityName(level_));
	}

	const char *label() const { return auto_ ? "Auto" : gsRenderQualityLabel(level_); }
	//! "70%" while Auto renders below full size, else empty.
	std::string detail(const GsAdrenoRenderer &gs) const
	{
		if (!auto_ || gs.renderScaleForced() || ctl_.scale() >= 1.0f) return std::string();
		char b[16];
		std::snprintf(b, sizeof(b), "%d%%", (int)(ctl_.scale() * 100.0f + 0.5f));
		return b;
	}

	//! A new scene is on screen: measure afresh, from the scale in force.
	void newScene()
	{
		ctl_.reset();
		hold();
	}
	//! Something other than the splats decides the frame rate now: do not measure until
	//! a second after the last call.
	void hold() { ctl_.pause(nowS()); }

	//! After each frame that drew the splats. True when Auto moved the scale; `line` then
	//! says what it measured.
	bool frame(GsAdrenoRenderer &gs, double periodMs, std::string &line)
	{
		if (!auto_ || gs.renderScaleForced()) return false;
		GsAdaptiveScale::Frame f;
		f.nowS = nowS();
		f.periodMs = periodMs;
		f.gpuViewMs = gs.lastGpuViewMs();
		f.gpuScale = gs.lastGpuViewScale();
		// No frames for a while: the app was in the background.
		if (lastS_ >= 0.0 && f.nowS - lastS_ > 2.0) ctl_.pause(f.nowS);
		lastS_ = f.nowS;
		if (!ctl_.frame(f)) return false;
		gs.setRenderScaleOverride(ctl_.scale());
		char gpu[48] = "unknown";
		if (f.gpuViewMs > 0.0)
			std::snprintf(gpu, sizeof(gpu), "%.1f ms/view at %.2f", f.gpuViewMs, f.gpuScale);
		char b[200];
		std::snprintf(b, sizeof(b), "AUTOSCALE scale=%.2f (was %.2f) interval=%.1f ms period=%.1f ms gpu=%s",
		              ctl_.scale(), ctl_.previousScale(), ctl_.intervalMs(), periodMs, gpu);
		line = b;
		return true;
	}

private:
	static double nowS()
	{
		return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}
	bool parse(const char *s)
	{
		if (gsParseRenderQuality(s, level_)) {
			auto_ = false;
			return true;
		}
		if (strcasecmp(s, "auto") != 0) return false;
		auto_ = true;
		return true;
	}
	void apply(GsAdrenoRenderer &gs)
	{
		gs.setRenderQuality(auto_ ? GsRenderQuality::Full : level_);
		gs.setRenderScaleOverride(auto_ ? ctl_.scale() : 0.0f);
		if (auto_) newScene();  // what was measured before does not apply
	}

	std::string path_;
	bool auto_ = true;
	GsRenderQuality level_ = GsRenderQuality::Full;  // when not auto_
	GsAdaptiveScale ctl_;
	double lastS_ = -1.0;
};
