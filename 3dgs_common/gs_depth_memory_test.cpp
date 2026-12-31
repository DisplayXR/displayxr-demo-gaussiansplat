// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
// The remembered 3D depth (gs_depth_memory.h).
#include "gs_depth_memory.h"

#include <cstdio>

static int g_failures = 0;
#define CHECK(c)                                                    \
	do {                                                            \
		if (!(c)) {                                                 \
			std::printf("FAILED line %d: %s\n", __LINE__, #c);      \
			++g_failures;                                           \
		}                                                           \
	} while (0)
static bool Near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

struct Params {
	float ipdFactor = 1, steadyIpdFactor = 1, parallaxFactor = 1, steadyParallaxFactor = 1;
};

int main()
{
	const std::filesystem::path dir = std::filesystem::temp_directory_path() / "gs_depth_memory_test";
	std::filesystem::remove_all(dir);
	{  // Both rigs, apart; a fresh install writes nothing.
		GsDepthMemory m;
		m.load(dir.string());
		CHECK(m.get() == 1.0f && m.get(GsDepthMemory::Photo) == 1.0f);
		m.set(1.0f);
		CHECK(!std::filesystem::exists(dir / "depth.txt"));
		m.set(0.6f, GsDepthMemory::Photo);
		GsDepthMemory n;
		n.load(dir.string());
		CHECK(n.get() == 1.0f && Near(n.get(GsDepthMemory::Photo), 0.6f));
		n.set(0.8f);
		n.set(1.0f, GsDepthMemory::Photo);
		m.load(dir.string());
		CHECK(Near(m.get(), 0.8f));
		n.set(0.0f);
		CHECK(Near(n.get(), GsDepthMemory::kMin));
	}
	{  // A ViewParams leg: put in once, then changes are remembered; a reset keeps it.
		std::ofstream(dir / "depth.txt") << "object=70\nphoto=x\nrubbish\n";
		GsDepthMemory m;
		m.load(dir.string());
		CHECK(m.get(GsDepthMemory::Photo) == 1.0f);
		Params p;
		m.sync(p);
		CHECK(Near(p.steadyIpdFactor, 0.7f) && Near(p.steadyParallaxFactor, 0.7f) && Near(p.ipdFactor, 0.7f));
		p.steadyIpdFactor = p.steadyParallaxFactor = 0.5f;
		m.sync(p);
		p.ipdFactor = p.parallaxFactor = 0.0f;  // 2D
		const Params before = p;
		p = Params{};
		m.afterReset(p, before);
		CHECK(Near(p.steadyIpdFactor, 0.5f) && p.ipdFactor == 0.0f && p.parallaxFactor == 0.0f);
		p.steadyIpdFactor = 3.0f;  // the camera rig's own scale
		m.sync(p, false);
		CHECK(Near(m.get(), 0.5f));
		m.sync(p);
		CHECK(Near(p.steadyIpdFactor, 0.5f));
		GsDepthMemory n;
		n.load(dir.string());
		CHECK(Near(n.get(), 0.5f));
	}
	std::filesystem::remove_all(dir);
	std::printf(g_failures ? "gs_depth_memory_test: %d failure(s)\n" : "gs_depth_memory_test: all passed\n", g_failures);
	return g_failures ? 1 : 0;
}
