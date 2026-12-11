// Copyright 2025, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  OpenXR session management for Vulkan with XR_DXR_win32_window_binding
 */

#pragma once

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#define XR_USE_GRAPHICS_API_VULKAN
#include "xr_session_common.h"

// Initialize OpenXR instance with Vulkan + win32_window_binding extensions
bool InitializeOpenXR(XrSessionManager& xr);

// XR_DXR_view_rig (W7 of #396) detected + enabled by InitializeOpenXR. Demo-side
// because displayxr::common's XrSessionManager doesn't carry view-rig state yet.
bool XrViewRigExtAvailable();

// The runtime-reported XR_DXR_view_rig extensionVersion, 0 when absent. Spec 4+
// (runtime #2189) returns hand joints in the rig frame when the rig is chained
// on xrLocateHandJointsEXT — what the ghost hands are drawn from.
uint32_t XrViewRigSpecVersion();

//! XR_EXT_hand_tracking was advertised and listed at xrCreateInstance.
bool XrHandTrackingExtEnabled();

// XR_DXR_depth_budget (#100) detected + enabled by InitializeOpenXR, same
// demo-side-static pattern as XrViewRigExtAvailable (the extension predates
// displayxr::common's XrSessionManager carrying its own state for it). Older
// runtimes simply don't advertise it — the caller must chain
// XrRearDepthBudgetDXR only when this is true, and fall back to today's
// hand-rolled clip rule otherwise (dxr::ResolveClipPlanes(budget=nullptr, ...)).
bool XrDepthBudgetExtAvailable();

// The runtime's reported XR_DXR_depth_budget extensionVersion (#100 v3). A v2
// runtime supports XrRearDepthBudgetDXR + XrContentBoundsDXR but NOT
// XrContentMaskDXR — callers must gate the silhouette content-mask ROI on
// this being >= 3, never on the app's own vendored header version, since an
// app built against the v3 header can still run against an older runtime.
// Returns 0 when the extension itself is unavailable.
uint32_t XrDepthBudgetExtVersion();

// XR_DXR_cursor_depth (runtime ADR-046) spec version when ENABLED at
// xrCreateInstance, else 0 (absent, or opted out with DISPLAYXR_CURSOR_DEPTH=0).
// Same demo-side-static pattern as XrViewRigExtAvailable().
uint32_t XrCursorDepthSpecVersion();

// INV-1.3 / runtime#715: 3D panel top-left in virtual-desktop pixels from
// XrDisplayDesktopPositionDXR (display_info v16), filled by InitializeOpenXR.
// (0,0) = primary/unknown (safe default, incl. on older runtimes). Demo-side
// for the same reason as XrViewRigExtAvailable().
void GetDisplayDesktopPosition(int32_t& left, int32_t& top);

// #1301 / display_info v18: the FULL desktop rect of the monitor the 3D panel
// is on, in the same coordinate space the OS places windows in (Windows:
// physical virtual-screen pixels, which is why this exe declares PerMonitorV2 —
// a DPI-virtualised process reads a scaled rect and mis-places the window).
// An all-zero rect means "runtime could not resolve it": treat the geometry as
// unknown and do NOT clamp against it. g_displayPanelConfirmed is the runtime's
// own confidence flag — a --rect is clamped INTO the panel only when both the
// flag is set and the rect is non-zero, and it is never snapped.
extern XrRect2Di g_displayDesktopRect;
extern bool      g_displayPanelConfirmed;

// Get Vulkan graphics requirements and set up Vulkan instance/device per OpenXR spec
bool GetVulkanGraphicsRequirements(XrSessionManager& xr);

// Create Vulkan instance with required extensions from the runtime
bool CreateVulkanInstance(XrSessionManager& xr, VkInstance& vkInstance);

// Get the physical device selected by the runtime
bool GetVulkanPhysicalDevice(XrSessionManager& xr, VkInstance vkInstance, VkPhysicalDevice& physDevice);

// Get required device extensions from the runtime
// (vulkan_enable2: device extensions are appended by the runtime in
// xrCreateVulkanDeviceKHR — no app-side extension query needed.)

// Find a graphics queue family
bool FindGraphicsQueueFamily(VkPhysicalDevice physDevice, uint32_t& queueFamilyIndex);

// Create Vulkan logical device with required extensions
bool CreateVulkanDevice(XrSessionManager& xr, VkPhysicalDevice physDevice, uint32_t queueFamilyIndex,
    VkDevice& device, VkQueue& graphicsQueue);

// Create OpenXR session with Vulkan binding + win32_window_binding
bool CreateSession(XrSessionManager& xr, VkInstance vkInstance, VkPhysicalDevice physDevice,
    VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, HWND hwnd);

// XR_DXR_mcp_tools (#66): declare the app's identity, register its agent tools
// on the per-process MCP server the runtime hosts, and install the app's MCP
// tool-call handler on xr.mcpToolHandler (consumed by displayxr-common's shared
// PollEvents, v2.1.0 / common #18). Called by CreateSession once the session
// exists; inert when the extension / MCP capability gate is absent.
void RegisterAgentTools(XrSessionManager& xr);

// Map one agent tool call (name + JSON args) to its JSON result. Defined in
// windows/main.cpp, where the app's live viewer state (renderer, camera rig,
// fit pose) is reachable. Installed as xr.mcpToolHandler by RegisterAgentTools
// and invoked by the shared PollEvents on the render thread, so it touches
// shared state under the same mutexes the render loop uses. It must NOT call
// xrGetMCPToolCallArgsDXR / xrSubmitMCPToolResultDXR — PollEvents does both.
// Set `success` false to fail the call to the agent; return the result payload.
std::string HandleAgentToolCall(XrSessionManager& xr, const std::string& toolName,
                                const std::string& argsJson, bool& success);

// True when the runtime named an active rendering mode at session create
// (XrDisplayRenderingModeInfoDXR::isActive, XR_DXR_display_info v13). Set in
// CreateSession; read by the startup-mode log line in main.cpp. See the
// definition in xr_session.cpp for why the mode index alone is not enough.
extern bool g_runtimeNamedActiveMode;
