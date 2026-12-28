// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Keeps the per-view tiles inside the swapchain image.
 *
 * A tile is the window size times the mode's view scale. The swapchain is sized for a
 * window that fills the display, so a window larger than the display (one stretched over
 * two screens, or a few pixels wider than the panel) asks for tiles that do not fit. The
 * last view was then drawn past the edge of the image, which can lose the Vulkan device.
 */

#pragma once

#include <cstdint>

namespace gsdemo {

//! Limits a w x h tile so that cols x rows of them fit in an atlasW x atlasH image. The
//! picture is squeezed by the difference; the views' fov stays that of the window.
inline void
ClampTileToAtlas(uint32_t &w, uint32_t &h, uint32_t cols, uint32_t rows, uint32_t atlasW, uint32_t atlasH)
{
	const uint32_t maxW = atlasW / (cols ? cols : 1u), maxH = atlasH / (rows ? rows : 1u);
	if (maxW > 0 && w > maxW) w = maxW;
	if (maxH > 0 && h > maxH) h = maxH;
}

} // namespace gsdemo
