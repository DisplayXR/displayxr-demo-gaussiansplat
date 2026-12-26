// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Stored viewpoints (`extras.displayxr.views`): which block frames each
 *         view, stepping between them, and the move from one to the next.
 *
 * The loader reads the list (gs_sog_loader.h); this file is what every leg
 * shares on top of it, so the four legs only wire keys, the dock control and
 * the descriptor they already build.
 *
 * ## A view is a camera block
 *
 * Going to view i means framing the scene with GsViewCamera(scene, i, ...) in
 * place of the file's `camera` block, through the SAME rig waterfall a load
 * runs (GsSelectRigKind / GsResolveCameraRig / the display-rig fit). The
 * default view is the `camera` block itself, so Home reproduces the opening
 * framing exactly, today's defaults included when the file has no block.
 * A full entry inherits what it leaves out from the DEFAULT view as resolved,
 * never from a new look at the cloud:
 *   - no `intrinsics`: the default view's resolved lens (GsViewDefaults::lens);
 *   - no `stereo`: the default view's baseline;
 *   - no `focus.point`: straight ahead of the entry's rest at the default
 *     view's convergence distance (GsViewDefaults::convergenceM).
 *
 * ## The rig of a view
 *
 * Each view names its rig: "display" (subject-centric: turn the subject like a
 * 3D model, orbit) or "camera" (the picture's own lens and pose). A `ref` entry
 * takes the camera block's; an entry without `rig` takes today's resolution (a
 * block present means camera). A DISPLAY-rig entry is placed by
 * GsDisplayViewPlacement: the orbit centre is the focus point, the display
 * faces along the rest rotation, and the virtual display height follows the
 * rest-to-focus distance (the inverse of GsDisplayViewEntryPose, the authoring
 * print), so an author's "closer" view is a bigger one.
 *
 * ## The move
 *
 * ONE behaviour: every step between views is a rig interpolation
 * (GsViewTransition, GsViewRigPath). The shared dxr_rig_transition converts the
 * start into the target's rig type and lerps the parameters (FOV in angle,
 * ipd / parallax linear, perspective in log); on top of it the POSE moves about
 * the focus: the focus point is lerped, the viewing direction is interpolated as
 * yaw / pitch / roll (yaw and roll the short way), and the distance to the focus
 * in log space; the eye is focus + distance along the view axis. So the subject
 * stays framed and the camera swings around it, and when the two focus points
 * are far apart the path degrades towards a straight line. Smoothstep timing
 * over a duration that grows with the size of the move (kGsViewHopSeconds for a
 * short hop, up to kGsViewMoveMaxSeconds); the view spread eases down
 * mid-flight and back (to kGsViewHopIpdDip for a short hop, down to
 * kGsViewBigMoveIpdDip for a big one). A new step during a move continues from
 * the CURRENT interpolated descriptor (latest wins, no jump).
 *
 * Not a move, an instant placement: the first view at load, a scene switch,
 * nothing submitted yet to move from (no XR_DXR_view_rig), and a descriptor
 * that cannot be interpolated (non-finite numbers, no distance to the focus:
 * one WARN). A file's per-entry `transition` is read and ignored.
 *
 * TODO(displayxr-common): the about-the-focus pose path belongs in the shared
 * dxr_rig_transition; it lives here until that routine takes it.
 */
#pragma once

#include "gs_camera_rig.h"     // GsCameraRig, GsRigFlags, GsRigResolveInput
#include "gs_scene_loader.h"   // GsSceneCamera, GsSceneViewpoint
#include "dxr_view_math.h"     // dxr_rig, dxr_rig_transition (displayxr-common)

#include <cmath>
#include <string>
#include <vector>

//! GsSceneCamera::focusSourceLabel of an entry whose focus was inherited from the
//! opening view's distance (GsViewpoints::Camera), not authored.
inline constexpr const char* kGsInheritedFocusLabel = "default view's distance";

// ── The tunables. One place: they are first guesses, to be judged on a panel. ──

//! A short hop's duration, seconds (smoothstep).
constexpr float kGsViewHopSeconds = 0.8f;
//! The longest move, seconds (a big turn, a long way, a big change of size).
constexpr float kGsViewMoveMaxSeconds = 2.0f;
//! Seconds added per unit of move size past a short hop (GsViewMoveSize).
constexpr float kGsViewMoveSecondsPerUnit = 0.3f;
//! The view spread (ipd factor) a short hop (size 1) dips to mid-flight, as a
//! fraction of the user's own setting; a smaller move dips proportionally less.
//! Disparity is what hurts in motion, so it is lowered.
constexpr float kGsViewHopIpdDip = 0.4f;
//! ...and the dip of a big move (reached at kGsViewBigMoveSize).
constexpr float kGsViewBigMoveIpdDip = 0.15f;
constexpr float kGsViewBigMoveSize = 4.0f;
//! What one unit of move size is: this turn, degrees...
constexpr float kGsViewHopMaxAngleDeg = 20.0f;
//! ...or this travel, as a fraction of the scene scale (vHeight / convergence)...
constexpr float kGsViewHopTravel = 0.5f;
//! ...or a doubling (or halving) of the size / field of view.
constexpr float kGsViewHopSizeLog2 = 1.0f;

//! The default view's resolved lens, inherited by an entry without intrinsics.
struct GsViewLens {
    bool  valid = false;
    float fx = 0.0f, fy = 0.0f, cx = 0.0f, cy = 0.0f;
    int   width = 0, height = 0;
    float baselineM = 0.0f;   //!< the default view's capture baseline (0: none)
};

//! What a full entry inherits from the default view, captured once per load
//! right after the default view is framed (GsViewDefaultsFrom*).
struct GsViewDefaults {
    GsViewLens lens;
    //! The default view's convergence distance, world units: the camera rig's
    //! pivot, or the display rig's eye distance (GsDisplayEyeDistance).
    float convergenceM = 0.0f;
};

//! The lens and convergence of a resolved camera rig.
GsViewDefaults GsViewDefaultsFromCameraRig(const GsCameraRig& rig);

//! The lens of `scene` resolved as a camera rig even though the default view
//! is framed with the display rig (no `rig` forced by the caller): the block's
//! intrinsics, the flags', else ONE estimate from the cloud. False when there
//! is nothing to resolve with.
bool GsResolveViewLens(const GsSceneCamera& scene, const GsRigFlags& cliFlags,
                       const GsRigResolveInput& in, GsViewLens& out);

//! The display rig's eye-to-plane distance in world units for a virtual display
//! height: the panel's nominal viewing distance scaled into the scene. The ONE
//! mapping between a display-rig view's distance and its size, used both ways.
float GsDisplayEyeDistance(float vHeight, float displayHeightM, float nominalDistanceM);

//! The block that frames view `i`: the scene's own `camera` for the default view
//! (present or not), else the entry's block with the defaults filled in.
GsSceneCamera GsViewCamera(const GsSceneCamera& scene, int i, const GsViewDefaults& d);

//! The rig flags view `i` resolves with. The default view takes `cliFlags`
//! verbatim (the opening framing). A full entry drops the per-load overrides
//! (`--rig`, `--pivot`, lens and baseline flags: their effect already reached it
//! through the inherited lens), so the entry's own `rig` decides.
GsRigFlags GsViewFlags(const GsSceneCamera& scene, int i, const GsRigFlags& cliFlags);

//! Which rig view `i` asks for, as GsSelectRigKind would choose it (the photo-
//! lift signature `sig` only matters for a default view with no block).
GsRigKind GsViewRigKind(const GsSceneCamera& scene, int i, const GsRigFlags& cliFlags,
                        const GsPhotoLiftSignature* sig);

//! "Display rig" / "Camera rig".
const char* GsRigLabel(GsRigKind k);

//! Where the display rig stands for a full display-rig entry (app space, RUB).
struct GsDisplayViewPose {
    float center[3] = {0.0f, 0.0f, 0.0f};  //!< the orbit centre = the focus point
    float yaw = 0.0f, pitch = 0.0f;        //!< the display faces along the rest rotation
    float vHeight = 0.0f;                  //!< from the rest-to-focus distance
    //! The rig's perspectiveFactor (multiply onto the user's): below 1 the nominal eye
    //! stands nearer than the panel's own geometry puts it. Only an authored opening
    //! view with a lens sets it, so the eye rests where its camera stood.
    float perspective = 1.0f;
};
//! False when the block cannot place the display (focus on the rest point).
bool GsDisplayViewPlacement(const GsSceneCamera& eff, float displayHeightM, float nominalDistanceM,
                            GsDisplayViewPose& out, const float* sceneCenter = nullptr);

//! The ONE display-rig placement rule, shared by every leg, for the opening view
//! and for every viewpoint: when the block that frames the view asks for the
//! display rig and names a viewpoint, the display lands exactly on it. A
//! viewpoint entry always names one (rest is required); the opening view only
//! when its `camera` has `rig: "display"` and a rest pose. False (leave the
//! leg's auto-fit alone) otherwise.
//!   centre  = the focus point (rest pose * focus.point): it sits at the screen,
//!             so the convergence is the stored one;
//!   yaw/pitch = the rest camera's heading;
//!   vHeight = rest-to-focus distance * displayHeight / nominalDistance, which
//!             puts the virtual eye exactly at the stored rest position.
//! The frame is the DISPLAY's field of view from that eye, not the block's lens:
//! a display rig has no lens (gs_viewpoints.h, "Rig per view"). One exception: an
//! opening view with `kind: "authored"`, a focus and intrinsics. Its author framed the
//! scene through that lens, so vHeight = distance * height / fy, what the lens sees at
//! the focus: the same framing on every panel.
//! A block with no `focus` of its own turns about `sceneCenter` (the scene's fit
//! centre, RUB) with the stored heading and returns vHeight 0: the leg keeps its
//! fit size (today's framing, turned). Without a centre, the pivot is
//! kGsFallbackPivotM straight ahead.
bool GsDisplayRigPlacement(const GsSceneCamera& cam, bool isDefaultView, float displayHeightM,
                           float nominalDistanceM, GsDisplayViewPose& out,
                           const float* sceneCenter = nullptr);

//! The display rig's share of the block's `dxr.ipd_factor`, for the view the block
//! frames: the factor clamped to [0, 1], 1 when the block carries none. On the
//! display rig the depth follows the panel, so a file can only calm it, never
//! deepen it; the leg multiplies it onto the user's own depth setting. (The camera
//! rig applies the factor unclamped, as an absolute scale of the capture baseline.)
inline float GsDisplayRigFileIpd(const GsSceneCamera& cam) {
    if (!cam.present || !cam.hasDxrIpd) return 1.0f;
    return std::fmin(1.0f, std::fmax(0.0f, cam.dxrIpdFactor));
}

//! The same for `dxr.parallax_factor`: how far the scene follows the head. Its own
//! field, so a block that calms only the depth keeps the full look-around; give both
//! the same value to keep the two in proportion.
inline float GsDisplayRigFileParallax(const GsSceneCamera& cam) {
    if (!cam.present || !cam.hasDxrParallax) return 1.0f;
    return std::fmin(1.0f, std::fmax(0.0f, cam.dxrParallaxFactor));
}

//! A block's focus point in app space (RUB): rest pose * focus.point (the point
//! is in the rest camera's OpenCV frame, so the rest ROTATION applies too).
void GsBlockFocusWorldRub(const GsSceneCamera& cam, float out[3]);

//! The rest rotation of view `i` in app space (xyzw), for choosing the move.
void GsViewRestRotationRub(const GsSceneCamera& scene, int i, float out[4]);

//! Angle between two xyzw rotations, degrees (sign-insensitive).
float GsQuatAngleDeg(const float a[4], const float b[4]);

//! The ready-to-paste `views` entry for a pose, in the block's OpenCV convention
//! (the authoring aid). `restPosRub`/`restRotRub` are the eye's pose in app
//! space, `focusRub` the convergence point in app space.
std::string GsViewEntryJson(const std::string& id, GsRigKind rig, const float restPosRub[3],
                            const float restRotRub[4], const float focusRub[3]);

//! The authoring print for the DISPLAY rig: the eye stands GsDisplayEyeDistance
//! in front of the orbit centre along the display's normal.
void GsDisplayViewEntryPose(const float center[3], float yaw, float pitch, float vHeight,
                            float displayHeightM, float nominalDistanceM, float outRestPos[3],
                            float outRestRot[4]);

//! yaw / pitch of a rotation, matching the legs' quat_from_yaw_pitch.
void GsYawPitchFromQuat(const float q[4], float& yaw, float& pitch);
void GsQuatFromYawPitch(float yaw, float pitch, float out[4]);

// ── Stepping ─────────────────────────────────────────────────────────────────

//! The list and which view is current. Holds no rig state.
class GsViewNav {
public:
    //! A new scene: current = the default view.
    void Reset(const GsSceneCamera& scene);
    int Count() const { return (int)names_.size(); }
    int Current() const { return current_; }
    int Default() const { return default_; }
    //! The view one step on / back (wrapping), or the default view. -1 when the
    //! scene has fewer than two views (nothing to step through).
    int NextIndex() const;
    int PrevIndex() const;
    int HomeIndex() const;
    void SetCurrent(int i) { if (i >= 0 && i < Count()) current_ = i; }
    const std::string& Name(int i) const { return names_[i]; }
    const std::vector<std::string>& Names() const { return names_; }
    //! "2 of 3".
    std::string Detail() const;

private:
    std::vector<std::string> names_;
    int current_ = -1;
    int default_ = -1;
};

// ── The move ─────────────────────────────────────────────────────────────────

//! The descriptor `t` (0..1, already eased) of the way from `from` to `to`, about
//! the focus (see "The move" above); out->type == to.type. `from` is first
//! converted into to's type by the shared routine, which also gives every
//! parameter that is not the pose. t <= 0 is the converted `from`, t >= 1 is `to`
//! exactly. False (and *out = to) when either end cannot be interpolated:
//! non-finite numbers, or no positive distance to the focus.
bool GsViewRigPath(const dxr_rig& from, const dxr_rig& to, const dxr_rig_display_info& info,
                   float t, dxr_rig* out);

//! The focus, the viewing rotation (xyzw) and the eye-to-focus distance a
//! descriptor stands for. Display rig: the focus is the virtual display's centre
//! (pose.position), the distance perspective * vHeight * N / H. Camera rig: the
//! eye is pose.position, the distance 1 / inv_convergence_distance, the focus that
//! far along the view axis (-z). False when the distance is not positive/finite.
bool GsRigFocusFrame(const dxr_rig& r, const dxr_rig_display_info& info, float focus[3],
                     float rot[4], float* dist);

class GsViewTransition {
public:
    //! A move from the descriptor submitted last (`from`); the leg frames the
    //! target view at once and keeps building its descriptor as usual, and
    //! Apply() moves from `from` to it.
    void StartMove(const dxr_rig& from, const dxr_rig_display_info& info, int target);
    void Cancel();

    //! A move's first descriptor in: size the move (duration, dip) from where it
    //! starts to where it goes, and check that it can be interpolated (else the
    //! move ends here: an instant placement, one WARN). Called by
    //! GsViewpoints::Filter.
    void Prime(const dxr_rig& live);

    //! Advance the clock. Call once a frame.
    void Update(float dt);

    bool Active() const { return moving_; }
    bool Moving() const { return moving_; }
    //! The move started from a display-type descriptor.
    bool FromDisplay() const { return from_.type == DXR_RIG_DISPLAY; }
    //! The move's eased progress 0..1 (1 when not moving): the leg unwinds a
    //! camera-rig scene orbit with it.
    float MoveProgress() const;
    //! The view-spread multiplier in force, 0..1.
    float IpdScale() const;

    //! The descriptor to submit this frame, from the one the leg built (`live`):
    //! the move's path and the spread scale. `pre` (when given) gets the same
    //! before the spread scale: what a retarget starts from. Returns false (and
    //! copies `live`) when nothing is in flight.
    bool Apply(const dxr_rig& live, dxr_rig* out, dxr_rig* pre = nullptr) const;
    //! The move's duration, seconds (after Prime).
    float MoveSeconds() const { return dur_; }

private:
    bool moving_ = false;
    float t_ = 0.0f;           //!< seconds into the move
    float ipdStart_ = 1.0f;    //!< spread when the move began (continuity on retarget)
    float dur_ = kGsViewHopSeconds;  //!< this move's duration
    float dip_ = kGsViewHopIpdDip;   //!< this move's mid-flight spread
    bool primed_ = false;
    dxr_rig from_{};
    dxr_rig_display_info info_{};
    int target_ = -1;
};

// ── One controller per leg ───────────────────────────────────────────────────

//! The authoring print for the CAMERA rig: the rest camera with the user's scene
//! orbit (yaw/pitch about the focus) folded back into it.
std::string GsCameraRigViewEntry(const GsCameraRig& rig, float orbitYaw, float orbitPitch,
                                 const std::string& id);
//! The authoring print for the DISPLAY rig at the live orbit centre / turn / size.
std::string GsDisplayRigViewEntry(const float center[3], float yaw, float pitch, float vHeight,
                                  float displayHeightM, float nominalDistanceM,
                                  const std::string& id);

//! Everything a leg keeps for stored viewpoints, and the leg-independent steps.
//! A leg owns only "frame view i with this block and these flags" (its rig
//! application) and the I/O (keys, chrome, descriptor). Same on every leg.
class GsViewpoints {
public:
    GsViewNav nav;
    GsViewDefaults defaults;
    GsViewTransition trans;
    std::vector<std::string> rigLabels;  //!< per view: "Display rig" / "Camera rig"
    dxr_rig lastRig{};                    //!< the descriptor submitted last frame
    bool lastRigValid = false;
    GsPhotoLiftSignature sig;             //!< the loaded scene's (the views' rig labels)
    //! The scene may have the backdrop wall on the display rig. False when its camera
    //! block is `kind: "authored"`: that is a place, not an object, and thin splats
    //! (grass) let the pale wall through.
    bool wall = true;

    //! A new scene, right after its opening view was framed. `fitVHeight` is the
    //! display rig's base virtual height (ignored on the camera rig); `in` resolves
    //! the lens a camera-rig entry inherits when the opening view is a display rig.
    void OnLoad(const GsSceneCamera& scene, const GsRigFlags& cliFlags,
                const GsPhotoLiftSignature& sceneSig, bool cameraRigActive,
                const GsCameraRig& camRig, float fitVHeight, float displayHeightM,
                float nominalDistanceM, const GsRigResolveInput& in);

    //! The block / flags / default-ness that frame view `i`.
    GsSceneCamera Camera(const GsSceneCamera& scene, int i) const {
        return GsViewCamera(scene, i, defaults);
    }
    GsRigFlags Flags(const GsSceneCamera& scene, int i, const GsRigFlags& cliFlags) const {
        return GsViewFlags(scene, i, cliFlags);
    }
    static bool IsDefault(const GsSceneCamera& scene, int i) {
        return i < 0 || i >= (int)scene.views.size() || scene.views[(size_t)i].isDefault;
    }

    //! Begin the step to `target`. `curRotRub` is the rotation in force (the camera
    //! rig's rest, or the display rig's yaw/pitch as a quaternion), `orbitYaw/Pitch`
    //! the camera rig's scene orbit (a move unwinds it). Returns true when the leg
    //! must frame `target` now (always, for a valid index: the move runs from the
    //! last descriptor, or there is none and the placement is instant).
    bool Begin(int target, const GsSceneCamera& scene, const GsRigFlags& cliFlags,
               bool cameraRigActive, const float curRotRub[4],
               const dxr_rig_display_info& info, float orbitYaw, float orbitPitch,
               const char* why);

    //! Once a frame, before the leg reads its pose: advance the move. While moving
    //! on the camera rig it writes the unwound scene orbit to `orbitYaw/Pitch`.
    void Tick(float dt, bool cameraRigActive, float& orbitYaw, float& orbitPitch);

    //! The descriptor to submit, from the leg's (`live`); remembers it for the next
    //! move. Returns true when it changed it.
    bool Filter(const dxr_rig& live, dxr_rig* out);

    // ── Clip planes in flight ──
    // A leg derives its near / far planes from its OWN rig state, which during a
    // move is already the target's. The rendered eyes come from the submitted
    // (interpolated) descriptor, so planes taken from the target clip the wrong
    // slab: a display rig's near plane (eye distance minus vHeight) can collapse
    // to zero and let the haze in front of the eye wash the picture out. These
    // give the planes of what is actually submitted.

    //! While a move with a display-type descriptor is in flight: its pose and
    //! vHeight (what the leg's display-rig near/far math must use). False otherwise.
    bool DisplayClip(dxr_pose* pose, float* vHeight) const;
    //! The camera rig's near plane this frame: `ownNear`, or, while moving from a
    //! display rig, the display rig's near (convergence minus the window height)
    //! easing down to `ownNear`, so the slab in front of the eye fills in gradually.
    float CameraNear(float ownNear) const;
    //! The display rig's backdrop wall this frame, 0..1 (GsRenderer::
    //! setBackdropStrength): 1 under the display rig, 0 under the camera rig, and
    //! during a move between the two, eased with it so the wall crossfades. Always 0
    //! for a scene without a wall (`wall`).
    float BackdropWeight(bool displayRigNow) const;

private:
    float orbit0_[2] = {0.0f, 0.0f};
};

//! The size of a move, in hop units: the largest of the turn (per
//! kGsViewHopMaxAngleDeg), the travel (per kGsViewHopTravel of the scene scale) and
//! the size change (per kGsViewHopSizeLog2 doublings), `from` converted to `to`'s
//! rig first. <= 1 is a short hop.
float GsViewMoveSize(const dxr_rig& from, const dxr_rig& to, const dxr_rig_display_info& info);

//! The dxr_rig equivalents of the two XR_DXR_view_rig descriptors, for a leg
//! that includes <openxr/XR_DXR_view_rig.h> before this header.
#ifdef XR_DXR_view_rig
inline dxr_rig GsDxrRigFromDisplay(const XrDisplayRigDXR& d) {
    dxr_rig r = {};
    r.type = DXR_RIG_DISPLAY;
    r.u.display.pose.orientation = {d.pose.orientation.x, d.pose.orientation.y, d.pose.orientation.z,
                                    d.pose.orientation.w};
    r.u.display.pose.position = {d.pose.position.x, d.pose.position.y, d.pose.position.z};
    r.u.display.virtual_display_height = d.virtualDisplayHeight;
    r.u.display.ipd_factor = d.ipdFactor;
    r.u.display.parallax_factor = d.parallaxFactor;
    r.u.display.perspective_factor = d.perspectiveFactor;
    return r;
}
inline dxr_rig GsDxrRigFromCamera(const XrCameraRigDXR& c) {
    dxr_rig r = {};
    r.type = DXR_RIG_CAMERA;
    r.u.camera.pose.orientation = {c.pose.orientation.x, c.pose.orientation.y, c.pose.orientation.z,
                                   c.pose.orientation.w};
    r.u.camera.pose.position = {c.pose.position.x, c.pose.position.y, c.pose.position.z};
    r.u.camera.ipd_factor = c.ipdFactor;
    r.u.camera.parallax_factor = c.parallaxFactor;
    r.u.camera.inv_convergence_distance = c.convergenceDiopters;
    r.u.camera.half_tan_vfov = std::tan(0.5f * c.verticalFov);
    r.u.camera.m2v = c.metersToVirtual > 0.0f ? c.metersToVirtual : 1.0f;
    return r;
}
inline void GsDxrRigToDisplay(const dxr_rig& r, XrDisplayRigDXR& d) {
    const dxr_display_rig& s = r.u.display;
    d.pose.orientation = {s.pose.orientation.x, s.pose.orientation.y, s.pose.orientation.z, s.pose.orientation.w};
    d.pose.position = {s.pose.position.x, s.pose.position.y, s.pose.position.z};
    d.virtualDisplayHeight = s.virtual_display_height;
    d.ipdFactor = s.ipd_factor;
    d.parallaxFactor = s.parallax_factor;
    d.perspectiveFactor = s.perspective_factor;
}
inline void GsDxrRigToCamera(const dxr_rig& r, XrCameraRigDXR& c) {
    const dxr_camera_rig& s = r.u.camera;
    c.pose.orientation = {s.pose.orientation.x, s.pose.orientation.y, s.pose.orientation.z, s.pose.orientation.w};
    c.pose.position = {s.pose.position.x, s.pose.position.y, s.pose.position.z};
    c.ipdFactor = s.ipd_factor;
    c.parallaxFactor = s.parallax_factor;
    c.convergenceDiopters = s.inv_convergence_distance;
    c.verticalFov = 2.0f * std::atan(s.half_tan_vfov);
    c.metersToVirtual = s.m2v;
}
#endif
