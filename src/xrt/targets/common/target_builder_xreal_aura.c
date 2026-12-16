// Copyright 2026, XREAL Aura macOS OpenXR Port Contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Monado `xrt_builder` for XREAL Aura (`3318:043a`).
 * @ingroup drv_xreal_aura
 */

#include "xrt/xrt_config_drivers.h"
#include "xrt/xrt_config_os.h"
#include "xrt/xrt_prober.h"
#include "xrt/xrt_system.h"
#include "xrt/xrt_tracking.h"

#include "util/u_builder_search.h"
#include "util/u_debug.h"
#include "util/u_logging.h"
#include "util/u_misc.h"
#include "util/u_trace_marker.h"

#include "target_builder_helpers.h"

#include "xreal_aura/aura_interface.h"

#include <assert.h>
#include <stdlib.h>

DEBUG_GET_ONCE_LOG_OPTION(xreal_aura_log, "XREAL_AURA_LOG", U_LOGGING_INFO)
DEBUG_GET_ONCE_BOOL_OPTION(aura_force_driver, "AURA_FORCE_DRIVER", false)
DEBUG_GET_ONCE_BOOL_OPTION(aura_windowed_opt, "AURA_WINDOWED", false)

static const char *aura_driver_list[] = {
    "xreal_aura",
};

static bool
detect_aura_in_prober_or_usb(struct xrt_prober *xp, enum u_logging_level log_level)
{
#if defined(XRT_OS_OSX)
	if (debug_get_bool_option_aura_force_driver() || debug_get_bool_option_aura_windowed_opt()) {
		return true;
	}

	struct xrt_prober_device **xpdevs = NULL;
	size_t xpdev_count = 0;
	if (xp != NULL && xrt_prober_lock_list(xp, &xpdevs, &xpdev_count) == XRT_SUCCESS) {
		struct xrt_prober_device *dev =
		    u_builder_find_prober_device(xpdevs, xpdev_count, XREAL_AURA_VID, XREAL_AURA_PID, XRT_BUS_TYPE_USB);
		(void)xrt_prober_unlock_list(xp, &xpdevs);
		if (dev != NULL) {
			return true;
		}
	}

	// Fallback direct USB + AppleHPM USB-C PD check on macOS (catches Pin C before USB enumerates).
	if (xreal_aura_is_present(log_level)) {
		U_LOG_IFL_D(log_level, "XREAL Aura (3318:043a) detected via direct USB/PD scan");
		return true;
	}

	return false;
#elif defined(XRT_OS_LINUX) || defined(XRT_OS_WINDOWS)
	(void)xp;
	(void)log_level;
	assert(!"XREAL Aura driver currently requires macOS USB-C PD Halo mode-switch support");
	return false;
#else
#error "XREAL Aura driver: unsupported target OS"
#endif
}

static xrt_result_t
xreal_aura_estimate_system(struct xrt_builder *xb,
                           cJSON *config,
                           struct xrt_prober *xp,
                           struct xrt_builder_estimate *estimate)
{
	(void)xb;
	(void)config;
	U_ZERO(estimate);

	enum u_logging_level log_level = debug_get_log_option_xreal_aura_log();
	if (detect_aura_in_prober_or_usb(xp, log_level)) {
		estimate->certain.head = true;
		estimate->certain.left = true;
		estimate->certain.right = true;
		estimate->priority = 20;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
xreal_aura_open_system_impl(struct xrt_builder *xb,
                            cJSON *config,
                            struct xrt_prober *xp,
                            struct xrt_tracking_origin *origin,
                            struct xrt_system_devices *xsysd,
                            struct xrt_frame_context *xfctx,
                            struct t_builder_options *tbo)
{
	(void)xb;
	(void)config;
	DRV_TRACE_MARKER();

	enum u_logging_level log_level = debug_get_log_option_xreal_aura_log();
	if (!detect_aura_in_prober_or_usb(xp, log_level)) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	struct xrt_device *hmd = NULL;
	struct xrt_device *left_ctrl = NULL;
	struct xrt_device *right_ctrl = NULL;
	struct xrt_device *ht_left = NULL;
	struct xrt_device *ht_right = NULL;
	if (xreal_aura_create_devices(xfctx, log_level, &hmd, &left_ctrl, &right_ctrl, &ht_left, &ht_right) != 0 ||
	    hmd == NULL) {
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	(void)origin;
	// Keep each device's `U_DEVICE_ALLOC_TRACKING_NONE` (`XRT_TRACKING_TYPE_NONE`) origin so
	// `u_builder_setup_tracking_origins` sets head=(0, 1.6, 0) matching T_stage_local=(0, 1.6, 0)
	// (eliminating the 1.6m vertical offset in XR_REFERENCE_SPACE_TYPE_LOCAL).
	xsysd->static_xdevs[xsysd->static_xdev_count++] = hmd;
	tbo->head = hmd;

	if (left_ctrl != NULL) {
		xsysd->static_xdevs[xsysd->static_xdev_count++] = left_ctrl;
		tbo->left = left_ctrl;
	}
	if (right_ctrl != NULL) {
		xsysd->static_xdevs[xsysd->static_xdev_count++] = right_ctrl;
		tbo->right = right_ctrl;
	}

	if (ht_left != NULL) {
		xsysd->static_xdevs[xsysd->static_xdev_count++] = ht_left;
		tbo->hand_tracking.unobstructed.left = ht_left;
		if (tbo->left == NULL && ht_left != ht_right) {
			tbo->left = ht_left;
		}
	}
	if (ht_right != NULL) {
		// Avoid registering the same `xrt_device *` twice in `static_xdevs` when `ht_left == ht_right`!
		if (ht_right != ht_left) {
			xsysd->static_xdevs[xsysd->static_xdev_count++] = ht_right;
		}
		tbo->hand_tracking.unobstructed.right = ht_right;
		if (tbo->right == NULL && ht_left != ht_right) {
			tbo->right = ht_right;
		}
	}

	return XRT_SUCCESS;
}

static void
xreal_aura_builder_destroy(struct xrt_builder *xb)
{
	free(xb);
}

struct xrt_builder *
xreal_aura_builder_create(void)
{
	struct t_builder *ub = U_TYPED_CALLOC(struct t_builder);

	ub->base.estimate_system = xreal_aura_estimate_system;
	ub->base.open_system = t_builder_open_system_static_roles;
	ub->base.destroy = xreal_aura_builder_destroy;
	ub->base.identifier = "xreal_aura";
	ub->base.name = "XREAL Aura (Android XR / Halo Direct Mode)";
	ub->base.driver_identifiers = aura_driver_list;
	ub->base.driver_identifier_count = ARRAY_SIZE(aura_driver_list);

	ub->open_system_static_roles = xreal_aura_open_system_impl;

	return &ub->base;
}
