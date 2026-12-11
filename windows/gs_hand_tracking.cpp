// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  XR_EXT_hand_tracking consumer (see gs_hand_tracking.h).
 */

#include "gs_hand_tracking.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "logging.h"

namespace gshands {

bool HandTracking::init(XrInstance instance, XrSystemId systemId, XrSession session, bool extensionEnabled) {
    destroy();
    if (!extensionEnabled || instance == XR_NULL_HANDLE || session == XR_NULL_HANDLE) {
        LOG_INFO("Hands: XR_EXT_hand_tracking not enabled - hand input off");
        return false;
    }

    // The runtime advertises the extension whenever it is built with it; the
    // SYSTEM says whether a hand-tracking provider is actually present.
    bool supported = false;
    XrSystemHandTrackingPropertiesEXT ht = {XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
    XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES, &ht};
    if (XR_SUCCEEDED(xrGetSystemProperties(instance, systemId, &sp))) {
        supported = ht.supportsHandTracking == XR_TRUE;
    }
    if (!supported) {
        LOG_INFO("Hands: system reports supportsHandTracking = false - hand input off "
                 "(no hand-tracking provider; is the DisplayXR Ultraleap provider installed?)");
        return false;
    }

    if (XR_FAILED(xrGetInstanceProcAddr(instance, "xrCreateHandTrackerEXT", (PFN_xrVoidFunction*)&pfnCreate_)) ||
        XR_FAILED(xrGetInstanceProcAddr(instance, "xrDestroyHandTrackerEXT", (PFN_xrVoidFunction*)&pfnDestroy_)) ||
        XR_FAILED(xrGetInstanceProcAddr(instance, "xrLocateHandJointsEXT", (PFN_xrVoidFunction*)&pfnLocate_)) ||
        pfnCreate_ == nullptr || pfnDestroy_ == nullptr || pfnLocate_ == nullptr) {
        LOG_ERROR("Hands: xrGetInstanceProcAddr for XR_EXT_hand_tracking failed - hand input off");
        pfnCreate_ = nullptr; pfnDestroy_ = nullptr; pfnLocate_ = nullptr;
        return false;
    }

    for (int h = 0; h < 2; ++h) {
        XrHandTrackerCreateInfoEXT ci = {XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
        ci.hand = h == 0 ? XR_HAND_LEFT_EXT : XR_HAND_RIGHT_EXT;
        ci.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
        const XrResult r = pfnCreate_(session, &ci, &tracker_[h]);
        if (XR_FAILED(r)) {
            LOG_ERROR("Hands: xrCreateHandTrackerEXT(%s) failed: %d - hand input off",
                      h == 0 ? "left" : "right", (int)r);
            destroy();
            return false;
        }
    }
    LOG_INFO("Hands: XR_EXT_hand_tracking live - two trackers, %d joints each", XR_HAND_JOINT_COUNT_EXT);

    // Optional constant offset in LOCAL metres: brings sim_input's root-space
    // circles into view on a dev box, or corrects an off-centre sensor mount.
    if (const char* e = std::getenv("DXR_GS_HANDS_OFFSET_M")) {
        XrVector3f o = {0.f, 0.f, 0.f};
        if (std::sscanf(e, "%f,%f,%f", &o.x, &o.y, &o.z) == 3) {
            offset_ = o;
            LOG_INFO("Hands: DXR_GS_HANDS_OFFSET_M -> joints shifted by (%.3f, %.3f, %.3f) m", o.x, o.y, o.z);
        } else {
            LOG_WARN("Hands: DXR_GS_HANDS_OFFSET_M='%s' is not x,y,z - ignored", e);
        }
    }
    return true;
}

void HandTracking::destroy() {
    for (int h = 0; h < 2; ++h) {
        if (tracker_[h] != XR_NULL_HANDLE && pfnDestroy_ != nullptr) pfnDestroy_(tracker_[h]);
        tracker_[h] = XR_NULL_HANDLE;
        hands_[h].active = false;
        rigHands_[h].active = false;
    }
}

void HandTracking::locate(XrSpace base, XrTime time) {
    if (!enabled() || base == XR_NULL_HANDLE) return;
    for (int h = 0; h < 2; ++h) {
        XrHandJointsLocateInfoEXT li = {XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
        li.baseSpace = base;
        li.time = time;
        XrHandJointLocationsEXT loc = {XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
        loc.jointCount = XR_HAND_JOINT_COUNT_EXT;
        loc.jointLocations = hands_[h].joints;
        const XrResult r = pfnLocate_(tracker_[h], &li, &loc);
        if (XR_FAILED(r)) {
            hands_[h].active = false;
            if (failLogged_++ < 3) LOG_ERROR("Hands: xrLocateHandJointsEXT(%d) failed: %d", h, (int)r);
            continue;
        }
        hands_[h].active = loc.isActive == XR_TRUE;
        if (hands_[h].active && (offset_.x != 0.f || offset_.y != 0.f || offset_.z != 0.f)) {
            for (XrHandJointLocationEXT& j : hands_[h].joints) {
                j.pose.position.x += offset_.x;
                j.pose.position.y += offset_.y;
                j.pose.position.z += offset_.z;
            }
        }
    }
}

bool HandTracking::locateRig(XrSpace base, XrTime time, const void* rig, uint32_t viewRigSpec) {
    const bool offsetSet = offset_.x != 0.f || offset_.y != 0.f || offset_.z != 0.f;
    const bool want = enabled() && base != XR_NULL_HANDLE && rig != nullptr &&
                      viewRigSpec >= kRigScopedSpecVersion && !offsetSet;
    if (!rigLogged_ && enabled()) {
        rigLogged_ = true;
        if (want) {
            LOG_INFO("Hands: rig-scoped joints (XR_DXR_view_rig spec %u >= %u) - ghost hands drawn in the "
                     "views' world", viewRigSpec, kRigScopedSpecVersion);
        } else if (offsetSet) {
            LOG_WARN("Hands: DXR_GS_HANDS_OFFSET_M is set - ghost hands not drawn (the offset is in "
                     "LOCAL metres, the rig-frame joints cannot take it)");
        } else {
            LOG_WARN("Hands: XR_DXR_view_rig spec %u < %u (or no rig this frame) - the runtime cannot "
                     "return rig-frame joints; ghost hands not drawn", viewRigSpec, kRigScopedSpecVersion);
        }
    }
    if (!want) {
        rigHands_[0].active = rigHands_[1].active = false;
        return false;
    }
    const XrStructureType type = static_cast<const XrBaseInStructure*>(rig)->type;
    XrDisplayRigDXR drig = {XR_TYPE_DISPLAY_RIG_DXR};
    XrCameraRigDXR crig = {XR_TYPE_CAMERA_RIG_DXR};
    const void* chain = nullptr;
    if (type == XR_TYPE_DISPLAY_RIG_DXR) {
        drig = *static_cast<const XrDisplayRigDXR*>(rig);
        drig.next = nullptr;   // the views' descriptor, alone on this chain
        chain = &drig;
    } else if (type == XR_TYPE_CAMERA_RIG_DXR) {
        crig = *static_cast<const XrCameraRigDXR*>(rig);
        crig.next = nullptr;
        chain = &crig;
    } else {
        rigHands_[0].active = rigHands_[1].active = false;
        return false;
    }
    bool ok = true;
    for (int h = 0; h < 2; ++h) {
        XrHandJointsLocateInfoEXT li = {XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
        li.next = chain;
        li.baseSpace = base;
        li.time = time;
        XrHandJointLocationsEXT loc = {XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
        loc.jointCount = XR_HAND_JOINT_COUNT_EXT;
        loc.jointLocations = rigHands_[h].joints;
        const XrResult r = pfnLocate_(tracker_[h], &li, &loc);
        if (XR_FAILED(r)) {
            rigHands_[h].active = false;
            if (failLogged_++ < 3) LOG_ERROR("Hands: rig-scoped xrLocateHandJointsEXT(%d) failed: %d", h, (int)r);
            ok = false;
            continue;
        }
        rigHands_[h].active = loc.isActive == XR_TRUE;
    }
    return ok;
}

void HandTracking::toGestureSample(const HandJointSet& h, HandGestureSample& out) {
    out = HandGestureSample();
    if (!h.active) return;
    const XrHandJointLocationEXT& t = h.joints[XR_HAND_JOINT_THUMB_TIP_EXT];
    const XrHandJointLocationEXT& i = h.joints[XR_HAND_JOINT_INDEX_TIP_EXT];
    if (!(t.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ||
        !(i.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
        return;
    }
    out.tracked = true;
    out.thumbTip[0] = t.pose.position.x; out.thumbTip[1] = t.pose.position.y; out.thumbTip[2] = t.pose.position.z;
    out.indexTip[0] = i.pose.position.x; out.indexTip[1] = i.pose.position.y; out.indexTip[2] = i.pose.position.z;
    // Palm length (wrist -> middle knuckle): the pinch thresholds scale with
    // it, so a hand the provider maps at a gain pinches at the same posture.
    const XrHandJointLocationEXT& w = h.joints[XR_HAND_JOINT_WRIST_EXT];
    const XrHandJointLocationEXT& m = h.joints[XR_HAND_JOINT_MIDDLE_PROXIMAL_EXT];
    if ((w.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
        (m.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
        const float dx = m.pose.position.x - w.pose.position.x;
        const float dy = m.pose.position.y - w.pose.position.y;
        const float dz = m.pose.position.z - w.pose.position.z;
        out.palmLengthM = std::sqrt(dx * dx + dy * dy + dz * dz);
    }
}

} // namespace gshands
