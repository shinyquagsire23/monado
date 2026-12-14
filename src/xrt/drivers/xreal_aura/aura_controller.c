// Copyright 2026, XREAL Aura macOS OpenXR Port Contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Companion OpenXR controller `xrt_device` (`XRT_DEVICE_TOUCH_CONTROLLER`)
 *         exposing all 4 physical XREAL Aura temple buttons (`Home`, `Brightness`,
 *         `Vol Up`, `Vol Down`) to standard OpenXR interaction profiles
 *         (`oculus/touch_controller`, `khr/simple_controller`,
 *         `khr/generic_controller`, `htc/vive_controller`, etc.) with 3DoF
 *         head-locked aim/grip poses.
 * @ingroup drv_xreal_aura
 */

#include "aura_internal.h"

#include "math/m_api.h"
#include "math/m_space.h"

#include "util/u_device.h"
#include "util/u_logging.h"
#include "util/u_misc.h"

#include <stdio.h>

/*
 * Button mapping across Left & Right Touch Controllers (in addition to
 * `/interaction_profiles/htc/vive_pro` on `/user/head`):
 *
 *   Left Controller (`/user/hand/left`):
 *     - Home       -> `/input/menu/click`     (`XRT_INPUT_TOUCH_MENU_CLICK`)
 *     - Vol Down   -> `/input/x/click`        (`XRT_INPUT_TOUCH_X_CLICK`)
 *     - Vol Up     -> `/input/y/click`        (`XRT_INPUT_TOUCH_Y_CLICK`)
 *     - Brightness -> `/input/trigger/value`  (`XRT_INPUT_TOUCH_TRIGGER_VALUE`, 1.0 when held)
 *
 *   Right Controller (`/user/hand/right`):
 *     - Home       -> `/input/system/click`   (`XRT_INPUT_TOUCH_SYSTEM_CLICK`)
 *     - Brightness -> `/input/a/click` + `/input/trigger/value` (`XRT_INPUT_TOUCH_A_CLICK` + `TRIGGER_VALUE`)
 *     - Vol Up     -> `/input/b/click`        (`XRT_INPUT_TOUCH_B_CLICK`)
 *     - Vol Down   -> `/input/squeeze/value`  (`XRT_INPUT_TOUCH_SQUEEZE_VALUE`, 1.0 when held)
 *
 * Because Monado automatically rebinds `khr/simple_controller` and `khr/generic_controller`
 * onto `XRT_DEVICE_TOUCH_CONTROLLER`, apps using Simple Controller automatically receive
 * `menu/click` on Home and `select/click` on Brightness!
 */

enum aura_touch_left_idx
{
	AURA_TL_X_CLICK = 0,
	AURA_TL_Y_CLICK,
	AURA_TL_MENU_CLICK,
	AURA_TL_TRIGGER_VAL,
	AURA_TL_SQUEEZE_VAL,
	AURA_TL_THUMBSTICK,
	AURA_TL_THUMBSTICK_CLICK,
	AURA_TL_GRIP_POSE,
	AURA_TL_AIM_POSE,
	AURA_TL_COUNT
};

enum aura_touch_right_idx
{
	AURA_TR_A_CLICK = 0,
	AURA_TR_B_CLICK,
	AURA_TR_SYSTEM_CLICK,
	AURA_TR_TRIGGER_VAL,
	AURA_TR_SQUEEZE_VAL,
	AURA_TR_THUMBSTICK,
	AURA_TR_THUMBSTICK_CLICK,
	AURA_TR_GRIP_POSE,
	AURA_TR_AIM_POSE,
	AURA_TR_COUNT
};

struct aura_controller
{
	struct xrt_device base;
	struct aura_shared_state *shared;
	bool is_left;
};

static inline struct aura_controller *
aura_controller(struct xrt_device *xdev)
{
	return (struct aura_controller *)xdev;
}

static xrt_result_t
aura_controller_update_inputs(struct xrt_device *xdev)
{
	struct aura_controller *ctrl = aura_controller(xdev);
	struct aura_shared_state *st = ctrl->shared;
	uint64_t now_ns = os_monotonic_get_ns();

	bool b_home = false;
	bool b_bright = false;
	bool b_vol_up = false;
	bool b_vol_dn = false;

	os_mutex_lock(&st->mutex);
	b_home = st->buttons[AURA_BTN_HOME];
	b_bright = st->buttons[AURA_BTN_BRIGHTNESS];
	b_vol_up = st->buttons[AURA_BTN_VOL_UP];
	b_vol_dn = st->buttons[AURA_BTN_VOL_DOWN];
	os_mutex_unlock(&st->mutex);

	for (uint32_t i = 0; i < xdev->input_count; i++) {
		xdev->inputs[i].active = true;
		xdev->inputs[i].timestamp = (int64_t)now_ns;
	}

	if (ctrl->is_left) {
		xdev->inputs[AURA_TL_X_CLICK].value.boolean = b_vol_dn;
		xdev->inputs[AURA_TL_Y_CLICK].value.boolean = b_vol_up;
		xdev->inputs[AURA_TL_MENU_CLICK].value.boolean = b_home;
		xdev->inputs[AURA_TL_TRIGGER_VAL].value.vec1.x = b_bright ? 1.0f : 0.0f;
		xdev->inputs[AURA_TL_SQUEEZE_VAL].value.vec1.x = 0.0f;
		xdev->inputs[AURA_TL_THUMBSTICK].value.vec2 = (struct xrt_vec2){0.0f, 0.0f};
		xdev->inputs[AURA_TL_THUMBSTICK_CLICK].value.boolean = false;
	} else {
		xdev->inputs[AURA_TR_A_CLICK].value.boolean = b_bright;
		xdev->inputs[AURA_TR_B_CLICK].value.boolean = b_vol_up;
		xdev->inputs[AURA_TR_SYSTEM_CLICK].value.boolean = b_home;
		xdev->inputs[AURA_TR_TRIGGER_VAL].value.vec1.x = b_bright ? 1.0f : 0.0f;
		xdev->inputs[AURA_TR_SQUEEZE_VAL].value.vec1.x = b_vol_dn ? 1.0f : 0.0f;
		xdev->inputs[AURA_TR_THUMBSTICK].value.vec2 = (struct xrt_vec2){0.0f, 0.0f};
		xdev->inputs[AURA_TR_THUMBSTICK_CLICK].value.boolean = false;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
aura_controller_get_tracked_pose(struct xrt_device *xdev,
                                 enum xrt_input_name name,
                                 int64_t at_timestamp_ns,
                                 struct xrt_space_relation *out_relation)
{
	struct aura_controller *ctrl = aura_controller(xdev);
	if (name != XRT_INPUT_TOUCH_GRIP_POSE && name != XRT_INPUT_TOUCH_AIM_POSE) {
		U_LOG_XDEV_UNSUPPORTED_INPUT(&ctrl->base, ctrl->shared->log_level, name);
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}

	struct xrt_space_relation head_rel = XRT_SPACE_RELATION_ZERO;
	aura_shared_get_head_pose(ctrl->shared, at_timestamp_ns, &head_rel);

	// Place virtual gaze-aligned controller comfortably in front of the user.
	struct xrt_pose local_offset = {
	    .orientation = XRT_QUAT_IDENTITY,
	    .position = {ctrl->is_left ? -0.15f : +0.15f, -0.20f, -0.35f},
	};
	struct xrt_pose world_pose = XRT_POSE_IDENTITY;
	math_pose_transform(&head_rel.pose, &local_offset, &world_pose);

	*out_relation = (struct xrt_space_relation){
	    .relation_flags = (enum xrt_space_relation_flags)(
	        XRT_SPACE_RELATION_ORIENTATION_VALID_BIT | XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
	        XRT_SPACE_RELATION_POSITION_VALID_BIT | XRT_SPACE_RELATION_POSITION_TRACKED_BIT),
	    .pose = world_pose,
	};
	return XRT_SUCCESS;
}

static xrt_result_t
aura_controller_set_output(struct xrt_device *xdev, enum xrt_output_name name, const struct xrt_output_value *value)
{
	(void)xdev;
	(void)name;
	(void)value;
	return XRT_SUCCESS;
}

static void
aura_controller_destroy(struct xrt_device *xdev)
{
	struct aura_controller *ctrl = aura_controller(xdev);
	if (ctrl->shared != NULL) {
		aura_shared_release(ctrl->shared);
		ctrl->shared = NULL;
	}
	u_device_free(&ctrl->base);
}

struct xrt_device *
aura_controller_create(struct aura_shared_state *st, enum xrt_device_type hand_type)
{
	bool is_left = (hand_type == XRT_DEVICE_TYPE_LEFT_HAND_CONTROLLER);
	uint32_t input_count = is_left ? AURA_TL_COUNT : AURA_TR_COUNT;

	struct aura_controller *ctrl =
	    U_DEVICE_ALLOCATE(struct aura_controller, U_DEVICE_ALLOC_TRACKING_NONE, input_count, 1);
	ctrl->shared = aura_shared_retain(st);
	ctrl->is_left = is_left;

	ctrl->base.name = XRT_DEVICE_TOUCH_CONTROLLER;
	ctrl->base.device_type = hand_type;
	ctrl->base.update_inputs = aura_controller_update_inputs;
	ctrl->base.get_tracked_pose = aura_controller_get_tracked_pose;
	ctrl->base.set_output = aura_controller_set_output;
	ctrl->base.destroy = aura_controller_destroy;

	ctrl->base.supported.orientation_tracking = true;
	ctrl->base.supported.position_tracking = true;

	if (is_left) {
		ctrl->base.inputs[AURA_TL_X_CLICK].name = XRT_INPUT_TOUCH_X_CLICK;
		ctrl->base.inputs[AURA_TL_Y_CLICK].name = XRT_INPUT_TOUCH_Y_CLICK;
		ctrl->base.inputs[AURA_TL_MENU_CLICK].name = XRT_INPUT_TOUCH_MENU_CLICK;
		ctrl->base.inputs[AURA_TL_TRIGGER_VAL].name = XRT_INPUT_TOUCH_TRIGGER_VALUE;
		ctrl->base.inputs[AURA_TL_SQUEEZE_VAL].name = XRT_INPUT_TOUCH_SQUEEZE_VALUE;
		ctrl->base.inputs[AURA_TL_THUMBSTICK].name = XRT_INPUT_TOUCH_THUMBSTICK;
		ctrl->base.inputs[AURA_TL_THUMBSTICK_CLICK].name = XRT_INPUT_TOUCH_THUMBSTICK_CLICK;
		ctrl->base.inputs[AURA_TL_GRIP_POSE].name = XRT_INPUT_TOUCH_GRIP_POSE;
		ctrl->base.inputs[AURA_TL_AIM_POSE].name = XRT_INPUT_TOUCH_AIM_POSE;
	} else {
		ctrl->base.inputs[AURA_TR_A_CLICK].name = XRT_INPUT_TOUCH_A_CLICK;
		ctrl->base.inputs[AURA_TR_B_CLICK].name = XRT_INPUT_TOUCH_B_CLICK;
		ctrl->base.inputs[AURA_TR_SYSTEM_CLICK].name = XRT_INPUT_TOUCH_SYSTEM_CLICK;
		ctrl->base.inputs[AURA_TR_TRIGGER_VAL].name = XRT_INPUT_TOUCH_TRIGGER_VALUE;
		ctrl->base.inputs[AURA_TR_SQUEEZE_VAL].name = XRT_INPUT_TOUCH_SQUEEZE_VALUE;
		ctrl->base.inputs[AURA_TR_THUMBSTICK].name = XRT_INPUT_TOUCH_THUMBSTICK;
		ctrl->base.inputs[AURA_TR_THUMBSTICK_CLICK].name = XRT_INPUT_TOUCH_THUMBSTICK_CLICK;
		ctrl->base.inputs[AURA_TR_GRIP_POSE].name = XRT_INPUT_TOUCH_GRIP_POSE;
		ctrl->base.inputs[AURA_TR_AIM_POSE].name = XRT_INPUT_TOUCH_AIM_POSE;
	}

	ctrl->base.outputs[0].name = XRT_OUTPUT_NAME_TOUCH_HAPTIC;

	snprintf(ctrl->base.str, XRT_DEVICE_NAME_LEN, "XREAL Aura Temple Buttons (%s)", is_left ? "Left" : "Right");
	snprintf(ctrl->base.serial, XRT_DEVICE_NAME_LEN, "XREAL-AURA-CTRL-%s", is_left ? "L" : "R");

	return &ctrl->base;
}
