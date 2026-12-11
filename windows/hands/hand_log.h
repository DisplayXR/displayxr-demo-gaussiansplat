// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  One-off diagnostics from the ghost-hand code, routed to the viewer's
 *         log (displayxr-common's logging.h). Init / load / one-off only:
 *         nothing on the per-frame path logs through these unconditionally.
 */
#pragma once

#include "logging.h"

#define HAND_LOG(...) LOG_INFO(__VA_ARGS__)
#define HAND_ERR(...) LOG_WARN(__VA_ARGS__)
