// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  The display rig's comfort rule: calm a view whose background lies far
 *         behind the screen, with one limit for every scene.
 *
 * On the display rig every factor is 1: the scene has natural proportions. A
 * point b behind the display, seen from the eye distance D, is then shown with
 * the on-screen separation IPD * b / (D + b), whatever the scene's units. For an
 * object, or a site seen from above, that stays small. For a site with a distant
 * background it approaches the full eye spacing, which is hard to fuse.
 *
 * The rule: find how far behind the display the background of the framed view lies,
 * where it is visible and has detail (a blank wall has nothing to see double, and a
 * scan does not know its depth), and lower the eye spread and the head movement together (ipdFactor
 * and parallaxFactor, both linear in that separation) just enough that it stays
 * within kGsComfortFarDioptres. A view within the limit keeps 1.
 *
 * It is decided when a view is framed, never while the user turns or zooms: depth
 * that changes under the hand reads as a fault.
 */
#pragma once

#include <vector>

struct GsVertex;

//! The one tunable: the far side of the comfort zone, in dioptres. The eyes focus on
//! the display (1/N) and converge on the background (1/V); the zone bounds 1/N - 1/V,
//! as Percival's does. That difference times the eye spacing is the background's
//! separation in radians, so one value holds for every display: size and nominal
//! distance come from the display info. A background at infinity is 1/N away: 1.7 on a
//! laptop display at 0.6 m (factor 0.35), and within the zone, so at full depth, from 1.7 m on.
//! Chosen by eye on a 15.6" 3D display at 0.6 m with a castle scan (0.97 at full depth),
//! over 0.415 and full depth; 2.1 degrees.
constexpr float kGsComfortFarDioptres = 0.58f;
//! The share of the picture that may lie further back than the measured background,
//! so a sliver of sky does not flatten the scene.
constexpr float kGsComfortFarShare = 0.05f;
//! Never flatter than this.
constexpr float kGsComfortMinFactor = 0.2f;

//! One gaussian kept from the cloud (the CPU copy is freed after load).
struct GsDepthSample {
    float position[3];
    float sigma;   //!< geometric mean of its two largest axes
    float alpha;
    float weight;  //!< how many gaussians of the cloud it stands for
    float luma;    //!< its base colour's brightness, 0..1
};

//! The sample the rule works on: the gaussians that cover the most, each for
//! itself, and an even stride through the rest. Bounded (~100k, 2.8 MB).
std::vector<GsDepthSample> GsSampleDepth(const std::vector<GsVertex>& vertices);

struct GsComfortView {
    float center[3] = {0.0f, 0.0f, 0.0f};  //!< the display's centre
    float yaw = 0.0f, pitch = 0.0f;
    float vHeight = 0.0f;
    float aspect = 16.0f / 9.0f;
    float displayHeightM = 0.0f, nominalDistanceM = 0.0f;
};

struct GsComfortResult {
    bool  valid = false;          //!< false: nothing measured, factor 1
    float factor = 1.0f;          //!< for ipdFactor and parallaxFactor
    float backgroundM = 0.0f;     //!< visible background behind the display, scene units
    float separationDeg = 0.0f;   //!< its separation at factor 1
    float detail = 0.0f;          //!< share of the picture with detail at a known depth
};

//! The rule for one framed view. `limitDeg` <= 0 takes kGsComfortFarDioptres, or
//! DXR_GS_COMFORT_DEG when that is set (for trying a limit on a panel).
GsComfortResult GsDisplayRigComfort(const std::vector<GsDepthSample>& samples,
                                    const GsComfortView& view, float limitDeg = 0.0f);

//! What every leg calls once a display-rig view is framed: lowers the file's own
//! factors (GsDisplayRigFileIpd / GsDisplayRigFileParallax) to the rule's, never
//! raises them.
GsComfortResult GsCalmDisplayRig(const std::vector<GsDepthSample>& samples, const float center[3],
                                 float yaw, float pitch, float vHeight, float displayHeightM,
                                 float nominalDistanceM, float& ipdFactor, float& parallaxFactor);
