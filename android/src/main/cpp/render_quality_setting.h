// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The Android leg's "Render quality" setting: Auto (the default), Full, Balanced or
// Performance. Auto drives the renderer's scale override from GsAdaptiveScale; the
// other three are the levels every leg has (gs_render_quality.h). Auto, on its last
// step, and Performance also cap the size of a splat (GsAdaptiveScale::kSplatCap).
// Remembered in <app files>/viewer.txt (`render_quality=auto`), with the state Auto
// settled in (`auto_scale=0.50`, `auto_cap=1`), where the next launch starts; debug.dxr.gs.quality (or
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
#include <cstdlib>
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
		ctl_.allowCap(!gs.maxRadiusFracForced());
		std::string scale, cap;
		if (gsLoadSetting(path_, "auto_scale", scale)) {
			gsLoadSetting(path_, "auto_cap", cap);
			ctl_.restore(std::strtof(scale.c_str(), nullptr), cap == "1");
		}
		savedScale_ = ctl_.scale();
		savedCap_ = ctl_.capped();
		apply(gs);
		char b[128];
		std::snprintf(b, sizeof(b), "Render quality: %s (%s), auto starts at scale=%.2f cap=%s", label(), source,
		              ctl_.scale(), capText(ctl_.capped()));
		return b;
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

	//! After each frame that drew the splats. True when Auto changed something; `line` then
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
		const bool changed = ctl_.frame(f);
		remember(f.nowS);
		if (!changed) return false;
		push(gs);
		char gpu[48] = "unknown";
		if (f.gpuViewMs > 0.0)
			std::snprintf(gpu, sizeof(gpu), "%.1f ms/view at %.2f", f.gpuViewMs, f.gpuScale);
		char b[200];
		std::snprintf(b, sizeof(b), "AUTOSCALE scale=%.2f (was %.2f) cap=%s interval=%.1f ms period=%.1f ms gpu=%s",
		              ctl_.scale(), ctl_.previousScale(), capText(ctl_.capped()), ctl_.intervalMs(), periodMs, gpu);
		line = b;
		return true;
	}

	//! While it lives, views render at full quality: a picture of the scene that is not
	//! the one on screen (the Library's thumbnail).
	class FullQuality
	{
	public:
		explicit FullQuality(GsAdrenoRenderer &gs)
		    : gs_(gs), scale_(gs.renderScaleOverride()), cap_(gs.maxRadiusFracOverride())
		{
			if (scale_ > 0.0f) gs_.setRenderScaleOverride(1.0f);
			gs_.setMaxRadiusFracOverride(0.0f);
		}
		~FullQuality()
		{
			gs_.setRenderScaleOverride(scale_);
			gs_.setMaxRadiusFracOverride(cap_);
		}
		FullQuality(const FullQuality &) = delete;
		FullQuality &operator=(const FullQuality &) = delete;

	private:
		GsAdrenoRenderer &gs_;
		float scale_, cap_;
	};

private:
	static const char *capText(bool on)
	{
		static_assert(GsAdaptiveScale::kSplatCap == 0.10f);
		return on ? "0.10" : "off";
	}
	// Auto's settled state, for the next launch: only when it changed, at most every 5 s,
	// and never a raise that is still being tried out.
	void remember(double now)
	{
		const float scale = ctl_.scale();
		const bool cap = ctl_.capped();
		if (ctl_.onTrial() || (scale == savedScale_ && cap == savedCap_) || now - savedS_ < 5.0) return;
		savedS_ = now;
		char b[16];
		std::snprintf(b, sizeof(b), "%.2f", scale);
		if (scale != savedScale_) gsSaveSetting(path_, "auto_scale", b);
		if (cap != savedCap_) gsSaveSetting(path_, "auto_cap", cap ? "1" : "0");
		savedScale_ = scale;
		savedCap_ = cap;
	}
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
		push(gs);
		if (auto_) newScene();  // what was measured before does not apply
	}

	void push(GsAdrenoRenderer &gs)
	{
		gs.setRenderScaleOverride(auto_ ? ctl_.scale() : 0.0f);
		// A run that fixes the scale by hand (DXR_GS_SCALE) gets that and no cap.
		const bool cap = !gs.renderScaleForced() && (auto_ ? ctl_.capped() : level_ == GsRenderQuality::Performance);
		gs.setMaxRadiusFracOverride(cap ? GsAdaptiveScale::kSplatCap : 0.0f);
	}

	std::string path_;
	bool auto_ = true;
	GsRenderQuality level_ = GsRenderQuality::Full;  // when not auto_
	GsAdaptiveScale ctl_;
	double lastS_ = -1.0;
	float savedScale_ = 1.0f;  // what viewer.txt says
	bool savedCap_ = false;
	double savedS_ = -1.0e9;
};
