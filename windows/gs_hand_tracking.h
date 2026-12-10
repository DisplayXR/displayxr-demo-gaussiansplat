// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  XR_EXT_hand_tracking consumer for the splat viewer: two hand
 *         trackers, joints located in LOCAL space, turned into the pinch
 *         samples gs_hand_gestures.h consumes.
 *
 * A trimmed port of displayxr-demo-modelviewer's model_common/hand_tracking:
 * gestures only. The splat viewer draws no hands, so the rig-scoped locate
 * and the display->world joint map are left out; gestures only need the
 * physical display-plane metres the runtime reports in LOCAL space.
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
    XrVector3f offset_ = {0.f, 0.f, 0.f};
    uint64_t failLogged_ = 0;
};

} // namespace gshands
