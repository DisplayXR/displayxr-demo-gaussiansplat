// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Remembers the user's 3D depth (the More sheet's stepper, - / =) between runs.
 *
 * `<dir>/depth.txt`, one line per value that is not 100 %: `object=80` for the display
 * rig, `photo=60` for the camera rig on a leg that keeps the two apart (Android). A view
 * reset does not change it. Focus is not kept: it belongs to the scene.
 *
 * Header-only and free of OpenXR; unit test: gs_depth_memory_test.cpp.
 */
#pragma once

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

class GsDepthMemory {
public:
	enum Rig { Object = 0, Photo = 1 };
	static constexpr float kMin = 0.1f;

	//! Read `<dir>/depth.txt` and keep changes there. Empty: nothing is kept.
	void load(const std::string &dir) {
		if (dir.empty()) return;
		path_ = std::filesystem::path(dir) / "depth.txt";
		std::ifstream in(path_);
		std::string line;
		while (std::getline(in, line)) {
			const size_t eq = line.find('=');
			if (eq == std::string::npos) continue;
			const std::string key = line.substr(0, eq);
			char *end = nullptr;
			const char *value = line.c_str() + eq + 1;
			const float pct = std::strtof(value, &end);
			if (end == value || !std::isfinite(pct)) continue;
			if (key == "object") depth_[Object] = clamp(pct * 0.01f);
			if (key == "photo") depth_[Photo] = clamp(pct * 0.01f);
		}
		apply_ = true;
	}

	float get(Rig rig = Object) const { return depth_[rig]; }

	//! Call with the value in force, as often as you like: only a change is written.
	void set(float depth, Rig rig = Object) {
		depth = clamp(depth);
		const bool changed = pct(depth) != pct(depth_[rig]);
		depth_[rig] = depth;
		if (changed) save();
	}

	//! A leg whose depth lives in a ViewParams, once a frame before the mode switch reads it:
	//! the remembered value goes in once, then a change made with the keys, the wheel or the
	//! stepper is remembered. `displayRig` false (the shared C key's camera rig has its own
	//! scale for these factors): nothing, and the value is put back on the way out.
	template <class Params>
	void sync(Params &p, bool displayRig = true) {
		if (!displayRig) {
			apply_ = true;
			return;
		}
		if (apply_) {
			apply_ = false;
			steady(p);
			p.ipdFactor = p.parallaxFactor = depth_[Object];
		} else {
			set(p.steadyIpdFactor);
		}
	}

	//! Right after a view reset has replaced `p`: the depth stays, and this frame keeps
	//! drawing with the factors of `before` (0 in 2D, where the mode switch holds them).
	template <class Params>
	void afterReset(Params &p, const Params &before) const {
		steady(p);
		p.ipdFactor = std::fmin(before.ipdFactor, 1.0f);
		p.parallaxFactor = std::fmin(before.parallaxFactor, 1.0f);
	}

private:
	static float clamp(float d) { return d < kMin ? kMin : d > 1.0f ? 1.0f : d; }
	static int pct(float d) { return (int)std::lround(d * 100.0f); }

	template <class Params>
	void steady(Params &p) const {
		p.steadyIpdFactor = p.steadyParallaxFactor = depth_[Object];
	}

	void save() const {
		if (path_.empty()) return;
		std::error_code ec;
		std::filesystem::create_directories(path_.parent_path(), ec);
		std::ofstream out(path_, std::ios::trunc);
		if (pct(depth_[Object]) != 100) out << "object=" << pct(depth_[Object]) << "\n";
		if (pct(depth_[Photo]) != 100) out << "photo=" << pct(depth_[Photo]) << "\n";
	}

	float depth_[2] = {1.0f, 1.0f};
	bool apply_ = false;  //!< the ViewParams have not had the remembered value yet
	std::filesystem::path path_;
};
