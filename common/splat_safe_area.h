// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Framing clear of the chrome: the display-rig fit runs on the SAFE RECT, not the window.
 *
 * On a 3D display the viewer chrome sits on the screen plane. A scene framed against
 * the whole window has its base under the bottom dock (portrait) or its flank under the
 * right rail (landscape) -- flat UI drawn over splats standing in front of it. So the
 * load-time display-rig fit (gs_scene_fit.h) runs on the part of the window the chrome
 * leaves free (gsbrowser::chrome_content_area: under the top bar, above the dock / left
 * of the rail), with the same margin on the opposite side, so the scene is in the middle
 * of the screen (SafeAreaFrom; the offset below is then zero):
 *
 *     viewport  = safe.w x safe.h                (the fit's input: only its aspect counts)
 *     vH        = fit(safe) x window.h / safe.h  (the rig's vH still spans the WINDOW)
 *     offset    = (safe centre - window centre) in locate units, display plane only:
 *                 dx = (cx - 0.5) x vH x aspect,  dy = -(cy - 0.5) x vH
 *
 * The splat legs apply the offset by moving the display rig's pose by (-dx, -dy) along
 * its own right / up axes (vH = the rig's world height this frame); z is untouched, so
 * every depth decision is exactly as before, and the orbit still turns about the scene
 * centre, which sits on the safe centre. ApplySafeOffset is the same offset for a leg
 * that carries a column-major scene transform instead.
 *
 * The safe rect is the chrome as LAID OUT, not as drawn: it does not change when the
 * chrome auto-hides in 3D (the scene would jump every 4 s). See-through has no chrome, so
 * its safe rect is the whole window. The camera (photo) rig never uses it: its frustum
 * comes from the capture intrinsics and its rest view is the photograph.
 */
#pragma once

#include <cmath>

namespace gsdemo {

//! Fractions of the window, y down.
struct SafeArea
{
	float x0 = 0.0f, y0 = 0.0f, x1 = 1.0f, y1 = 1.0f;

	bool
	Valid() const
	{
		return x1 - x0 > 0.05f && y1 - y0 > 0.05f;
	}
	bool
	Full() const
	{
		return x0 <= 0.0f && y0 <= 0.0f && x1 >= 1.0f && y1 >= 1.0f;
	}
	bool
	Differs(const SafeArea &o, float eps = 0.002f) const
	{
		return std::fabs(x0 - o.x0) > eps || std::fabs(y0 - o.y0) > eps || std::fabs(x1 - o.x1) > eps ||
		       std::fabs(y1 - o.y1) > eps;
	}
};

//! From gsbrowser::chrome_content_area's out[4], with equal margins left and right and top
//! and bottom; anything degenerate is the whole window.
inline SafeArea
SafeAreaFrom(const float f[4])
{
	const float mx = std::fmax(f[0], 1.0f - f[2]), my = std::fmax(f[1], 1.0f - f[3]);
	SafeArea a{mx, my, 1.0f - mx, 1.0f - my};
	return a.Valid() ? a : SafeArea{};
}

//! The viewport the fit frames against: the window's (any unit) scaled to the safe rect.
inline void
SafeViewport(const SafeArea &a, float &w, float &h)
{
	if (!a.Valid()) return;
	w *= a.x1 - a.x0;
	h *= a.y1 - a.y0;
}

//! The fit ran on the safe rect: its vH spans the safe height, the rig's the window's.
inline float
SafeVHeightScale(const SafeArea &a)
{
	return a.Valid() ? 1.0f / (a.y1 - a.y0) : 1.0f;
}

//! The display-plane offset (locate units) that centres the scene in the safe rect.
//! `rigVH` = the rig's virtual display height this frame, `aspect` = window w / h.
inline void
SafeOffset(const SafeArea &a, float rigVH, float aspect, float &dx, float &dy)
{
	dx = dy = 0.0f;
	if (!a.Valid() || !(rigVH > 0.0f) || !(aspect > 0.0f)) return;
	dx = ((a.x0 + a.x1) * 0.5f - 0.5f) * rigVH * aspect;
	dy = -((a.y0 + a.y1) * 0.5f - 0.5f) * rigVH;
}

//! Adds the offset to a column-major scene transform (translation in [12], [13]).
inline void
ApplySafeOffset(float sceneXf[16], float dx, float dy)
{
	sceneXf[12] += dx;
	sceneXf[13] += dy;
}

//! Eases the offset's centre toward a new safe rect (a refit, see-through) instead of
//! jumping: exponential, ~0.2 s to settle. Render thread.
struct SafeAreaGlide
{
	SafeArea cur;
	bool init = false;

	const SafeArea &
	Update(const SafeArea &target, float dt)
	{
		if (!init || !(dt > 0.0f)) {
			cur = target;
			init = true;
			return cur;
		}
		const float k = 1.0f - std::exp(-dt / 0.06f);
		cur.x0 += (target.x0 - cur.x0) * k;
		cur.y0 += (target.y0 - cur.y0) * k;
		cur.x1 += (target.x1 - cur.x1) * k;
		cur.y1 += (target.y1 - cur.y1) * k;
		return cur;
	}
};

} // namespace gsdemo
