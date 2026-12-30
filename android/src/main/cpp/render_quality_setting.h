// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// The Android leg's "Render quality" setting: Auto (the default), Full, Balanced or
// Performance. Auto drives the renderer's scale override from GsAdaptiveScale; the
// other three are the levels every leg has (gs_render_quality.h). Auto, on its last
// step, and Performance also cap the size of a splat (GsAdaptiveScale::kSplatCap).
// Remembered in <app files>/viewer.txt (`render_quality=auto`), with the state Auto
// last held (`auto_scale=0.50`, `auto_cap=1`), where the next launch starts; debug.dxr.gs.quality (or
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

	//! A new scene was swapped in: once its reveal has ended, measure afresh, from the
	//! scale in force. Until then the caller calls hold() every frame.
	void newScene()
	{
		ctl_.sceneLanded();
		hold();
	}
	//! Something other than the splats decides the frame rate now: do not measure until
	//! a second after the last call.
	void hold() { ctl_.pause(nowS()); }

	//! After each frame that drew the scene whole (no hold() for it). True when Auto changed
	//! something; `line` then says what it measured. The state Auto starts from is put in
	//! force without a line: init() has logged it.
	bool frame(GsAdrenoRenderer &gs, double periodMs, std::string &line)
	{
		GsAdaptiveScale::Frame f;
		f.nowS = nowS();
		ctl_.sceneShown(f.nowS);  // also when Auto is off: the time after a load runs from here
		if (!auto_ || gs.renderScaleForced()) return false;
		f.periodMs = periodMs;
		// No frames for a while: the app was in the background.
		if (lastS_ >= 0.0 && f.nowS - lastS_ > 2.0) ctl_.pause(f.nowS);
		lastS_ = f.nowS;
		bool apply = false;
		const bool changed = ctl_.frame(f, &apply);
		remember();
		if (apply) push(gs);
		if (!changed) return false;
		char gpu[48] = "unknown";
		if (gs.lastGpuViewMs() > 0.0)  // for the reader only: see auto_render_scale.h
			std::snprintf(gpu, sizeof(gpu), "%.1f ms/view at %.2f", gs.lastGpuViewMs(), gs.lastGpuViewScale());
		const dxr::AutoRenderScale::Change &c = ctl_.lastChange();
		char b[224];
		std::snprintf(b, sizeof(b),
		              "AUTOSCALE scale=%.2f (was %.2f) cap=%s reason=%s interval=%.1f ms period=%.1f ms gpu=%s",
		              c.scale, c.previous, capText(c.extraStep), dxr::AutoRenderScale::reasonName(c.reason),
		              ctl_.intervalMs(), periodMs, gpu);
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
	// Auto's state for the next launch: only one that has held, and only when it is new.
	void remember()
	{
		float scale = 1.0f;
		bool cap = false;
		if (!ctl_.takeStateToSave(scale, cap)) return;
		char b[16];
		std::snprintf(b, sizeof(b), "%.2f", scale);
		gsSaveSetting(path_, "auto_scale", b);
		gsSaveSetting(path_, "auto_cap", cap ? "1" : "0");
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
		if (!auto_) return;
		ctl_.reset();  // what was measured before does not apply
		hold();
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
};
