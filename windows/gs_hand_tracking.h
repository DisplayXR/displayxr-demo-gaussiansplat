// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  XR_EXT_hand_tracking consumer for the splat viewer: two hand
 *         trackers, joints located in LOCAL space, turned into the pinch
 *         samples gs_hand_gestures.h consumes.
 *
 * A port of displayxr-demo-modelviewer's model_common/hand_tracking.
 * Gestures use the physical display-plane metres the runtime reports in LOCAL
 * space (locate()); the ghost hands use the rig-scoped locate (locateRig(),
 * XR_DXR_view_rig spec >= 4), which returns the joints in the world the views
 * render. The model viewer's app-side display->world map (its fallback for
 * older runtimes) is not ported: on such a runtime the hands are not drawn.
 *
 * Lifecycle: xr_session.cpp lists XR_EXT_hand_tracking at xrCreateInstance
 * when advertised (XrHandTrackingExtEnabled()); after xrCreateSession call
 * init(); every rendered frame, after xrWaitFrame, locate(); destroy()
 * before xrDestroySession. Everything is inert when the extension is absent,
 * the system reports supportsHandTracking == XR_FALSE, or tracker creation
 * fails, and the viewer runs exactly as before.
 *
 * Hands come from whatever input provider the runtime has: on Windows that
 * is the Ultraleap provider (DisplayXR/displayxr-ultraleap, installed
 * separately), or sim_input for tests.
 */
#pragma once

#include <openxr/openxr.h>
#include <openxr/XR_DXR_view_rig.h>   // XrDisplayRigDXR / XrCameraRigDXR (rig-scoped joints)

#include <cstdint>

#include "gs_hand_gestures.h"

namespace gshands {

struct HandJointSet {
    bool active = false;                                     //!< XrHandJointLocationsEXT::isActive
    XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT];  //!< valid when active
};

class HandTracking {
public:
    static constexpr const char* kExtensionName = XR_EXT_HAND_TRACKING_EXTENSION_NAME;

    //! Create both trackers. Returns true when hand tracking is live; false
    //! leaves the object inert (safe to keep calling).
    bool init(XrInstance instance, XrSystemId systemId, XrSession session, bool extensionEnabled);
    void destroy();

    bool enabled() const { return tracker_[0] != XR_NULL_HANDLE && tracker_[1] != XR_NULL_HANDLE; }

    //! Locate all joints of both hands in `base` at `time`. No-op when inert.
    void locate(XrSpace base, XrTime time);

    const HandJointSet& hand(int i) const { return hands_[i & 1]; }

    //! XR_DXR_view_rig spec version at which the runtime returns joints in the
    //! rig frame when a rig descriptor is chained (runtime #2189).
    static constexpr uint32_t kRigScopedSpecVersion = 4;

    //! Locate both hands a second time in the RIG frame: `rig` is the
    //! XrDisplayRigDXR or XrCameraRigDXR the frame's xrLocateViews chained
    //! (copied, alone on this chain). Call AFTER that locate: the runtime maps
    //! the joints through the canvas it resolved. `viewRigSpec` is the
    //! runtime's XR_DXR_view_rig version. True when rigHand() holds this
    //! frame's set; false (old runtime, offset set, locate failed) = no
    //! rig-frame joints this frame. Used to draw the ghost hands; gestures
    //! keep the physical LOCAL joints from locate().
    bool locateRig(XrSpace base, XrTime time, const void* rig, uint32_t viewRigSpec);
    const HandJointSet& rigHand(int i) const { return rigHands_[i & 1]; }
    bool anyActive() const { return hands_[0].active || hands_[1].active; }

    //! Gesture input from a joint set: tracked only when the set is active
    //! AND both tip positions are valid this frame.
    static void toGestureSample(const HandJointSet& h, HandGestureSample& out);

private:
    PFN_xrCreateHandTrackerEXT pfnCreate_ = nullptr;
    PFN_xrDestroyHandTrackerEXT pfnDestroy_ = nullptr;
    PFN_xrLocateHandJointsEXT pfnLocate_ = nullptr;
    XrHandTrackerEXT tracker_[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    HandJointSet hands_[2];
    HandJointSet rigHands_[2];
    bool rigLogged_ = false;
    XrVector3f offset_ = {0.f, 0.f, 0.f};
    uint64_t failLogged_ = 0;
};

} // namespace gshands
