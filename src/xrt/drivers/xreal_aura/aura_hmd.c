// Copyright 2026, XREAL Aura macOS OpenXR Port Contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XREAL Aura (`3318:043a`) HMD `xrt_device` implementation:
 *         `3840x1200` stereo (`1920x1200` per eye), factory `FORMAT_V1_CBC`
 *         optical distortion, 2 kHz 3DoF tracking, wear sensor presence, and
 *         HMD temple button bindings.
 * @ingroup drv_xreal_aura
 */

#include "aura_interface.h"
#include "aura_internal.h"

#ifdef XRT_BUILD_DRIVER_HANDTRACKING
#include "../ht_ctrl_emu/ht_ctrl_emu_interface.h"
#endif

#include "math/m_api.h"
#include "math/m_mathinclude.h"

#include "util/u_debug.h"
#include "util/u_device.h"
#include "util/u_distortion_mesh.h"
#include "util/u_misc.h"
#include "util/u_time.h"
#include "util/u_var.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

DEBUG_GET_ONCE_FLOAT_OPTION(aura_photon_offset_ms, "AURA_PHOTON_OFFSET_MS", -1.0f)
DEBUG_GET_ONCE_BOOL_OPTION(aura_ht_ctrl_emu, "AURA_HT_CTRL_EMU", false)

struct aura_hmd
{
	struct xrt_device base;
	struct aura_shared_state *shared;
	float ipd_m;
	struct u_var_button recenter_btn;
};

static inline struct aura_hmd *
aura_hmd(struct xrt_device *xdev)
{
	return (struct aura_hmd *)xdev;
}

static void
aura_recenter_btn_cb(void *ptr)
{
	struct aura_hmd *hmd = (struct aura_hmd *)ptr;
	aura_shared_recenter_yaw(hmd->shared);
}

static xrt_result_t
aura_hmd_update_inputs(struct xrt_device *xdev)
{
	struct aura_hmd *hmd = aura_hmd(xdev);
	struct aura_shared_state *st = hmd->shared;
	uint64_t now_ns = os_monotonic_get_ns();

	bool is_present = true;
	bool btn_home = false;
	bool btn_bright = false;
	bool btn_vol_up = false;
	bool btn_vol_dn = false;
	uint64_t ts_home = now_ns;
	uint64_t ts_bright = now_ns;
	uint64_t ts_vol_up = now_ns;
	uint64_t ts_vol_dn = now_ns;

	os_mutex_lock(&st->mutex);
	if (st->wear_known) {
		is_present = st->is_worn || (st->force_unblank_enabled && now_ns < st->force_unblank_deadline_ns);
	} else {
		// Before gRPC connects (e.g. windowed desktop mode), report user present so session reaches FOCUSED.
		is_present = true;
	}
	btn_home = st->buttons[AURA_BTN_HOME];
	btn_bright = st->buttons[AURA_BTN_BRIGHTNESS];
	btn_vol_up = st->buttons[AURA_BTN_VOL_UP];
	btn_vol_dn = st->buttons[AURA_BTN_VOL_DOWN];
	if (st->button_timestamps_ns[AURA_BTN_HOME] != 0) {
		ts_home = st->button_timestamps_ns[AURA_BTN_HOME];
	}
	if (st->button_timestamps_ns[AURA_BTN_BRIGHTNESS] != 0) {
		ts_bright = st->button_timestamps_ns[AURA_BTN_BRIGHTNESS];
	}
	if (st->button_timestamps_ns[AURA_BTN_VOL_UP] != 0) {
		ts_vol_up = st->button_timestamps_ns[AURA_BTN_VOL_UP];
	}
	if (st->button_timestamps_ns[AURA_BTN_VOL_DOWN] != 0) {
		ts_vol_dn = st->button_timestamps_ns[AURA_BTN_VOL_DOWN];
	}
	os_mutex_unlock(&st->mutex);

	// inputs[0]: XRT_INPUT_GENERIC_HEAD_POSE
	xdev->inputs[0].active = true;
	xdev->inputs[0].timestamp = (int64_t)now_ns;

	// inputs[1]: XRT_INPUT_GENERIC_HEAD_DETECT (XR_EXT_user_presence)
	xdev->inputs[1].active = true;
	xdev->inputs[1].timestamp = (int64_t)now_ns;
	xdev->inputs[1].value.boolean = is_present;

	// inputs[2]: XRT_INPUT_VIVE_PRO_SYSTEM_CLICK (Home button)
	xdev->inputs[2].active = true;
	xdev->inputs[2].timestamp = (int64_t)ts_home;
	xdev->inputs[2].value.boolean = btn_home;

	// inputs[3]: XRT_INPUT_VIVE_PRO_VOLUP_CLICK (Volume Up button)
	xdev->inputs[3].active = true;
	xdev->inputs[3].timestamp = (int64_t)ts_vol_up;
	xdev->inputs[3].value.boolean = btn_vol_up;

	// inputs[4]: XRT_INPUT_VIVE_PRO_VOLDN_CLICK (Volume Down button)
	xdev->inputs[4].active = true;
	xdev->inputs[4].timestamp = (int64_t)ts_vol_dn;
	xdev->inputs[4].value.boolean = btn_vol_dn;

	// inputs[5]: XRT_INPUT_VIVE_PRO_MUTE_MIC_CLICK (Brightness button)
	xdev->inputs[5].active = true;
	xdev->inputs[5].timestamp = (int64_t)ts_bright;
	xdev->inputs[5].value.boolean = btn_bright;

	return XRT_SUCCESS;
}

static xrt_result_t
aura_hmd_get_tracked_pose(struct xrt_device *xdev,
                          enum xrt_input_name name,
                          int64_t at_timestamp_ns,
                          struct xrt_space_relation *out_relation)
{
	struct aura_hmd *hmd = aura_hmd(xdev);
	if (name != XRT_INPUT_GENERIC_HEAD_POSE) {
		U_LOG_XDEV_UNSUPPORTED_INPUT(&hmd->base, hmd->shared->log_level, name);
		return XRT_ERROR_INPUT_UNSUPPORTED;
	}

	aura_shared_get_head_pose(hmd->shared, at_timestamp_ns, out_relation);
	return XRT_SUCCESS;
}

static xrt_result_t
aura_hmd_get_view_poses(struct xrt_device *xdev,
                        const struct xrt_vec3 *default_eye_relation,
                        int64_t at_timestamp_ns,
                        enum xrt_view_type view_type,
                        uint32_t view_count,
                        struct xrt_space_relation *out_head_relation,
                        struct xrt_fov *out_fovs,
                        struct xrt_pose *out_poses)
{
	(void)default_eye_relation;
	struct aura_hmd *hmd = aura_hmd(xdev);
	struct xrt_vec3 factory_eye_rel = {hmd->ipd_m, 0.0f, 0.0f};

	return u_device_get_view_poses(xdev, &factory_eye_rel, at_timestamp_ns, view_type, view_count,
	                               out_head_relation, out_fovs, out_poses);
}

static xrt_result_t
aura_hmd_compute_distortion(struct xrt_device *xdev,
                            uint32_t view,
                            float u,
                            float v,
                            struct xrt_uv_triplet *out_result)
{
	struct aura_hmd *hmd = aura_hmd(xdev);
	struct aura_shared_state *st = hmd->shared;

	if (view >= 2 || st->distortion_disabled || st->hw_lsr_enabled) {
		struct xrt_vec2 uv = {u, v};
		out_result->r = uv;
		out_result->g = uv;
		out_result->b = uv;
		return XRT_SUCCESS;
	}

	/*
	 * Bilinear interpolation across the factory `FORMAT_V1_CBC` grid:
	 *   float32[39][61][4] = (dst_x_px, dst_y_px, src_x_px, src_y_px)
	 *   dst_x_px = col * 32.0f  (0 .. 1920)
	 *   dst_y_px = row * 32.0f  (0 .. 1216, panel height is 1200)
	 */
	float dst_x = u * (float)AURA_PANEL_WIDTH;
	float dst_y = v * (float)AURA_PANEL_HEIGHT;

	float gx = dst_x / AURA_CBC_STRIDE_PX;
	float gy = dst_y / AURA_CBC_STRIDE_PX;
	if (gx < 0.0f) {
		gx = 0.0f;
	} else if (gx > (float)(AURA_CBC_COLS - 1)) {
		gx = (float)(AURA_CBC_COLS - 1);
	}
	if (gy < 0.0f) {
		gy = 0.0f;
	} else if (gy > (float)(AURA_CBC_ROWS - 1)) {
		gy = (float)(AURA_CBC_ROWS - 1);
	}

	int c0 = (int)floorf(gx);
	int r0 = (int)floorf(gy);
	if (c0 >= AURA_CBC_COLS - 1) {
		c0 = AURA_CBC_COLS - 2;
	}
	if (r0 >= AURA_CBC_ROWS - 1) {
		r0 = AURA_CBC_ROWS - 2;
	}
	float fx = gx - (float)c0;
	float fy = gy - (float)r0;

	os_mutex_lock(&st->mutex);
	const float *grid = st->mesh_cbc[view];
	const float *p00 = &grid[(r0 * AURA_CBC_COLS + c0) * 4];
	const float *p10 = &grid[(r0 * AURA_CBC_COLS + (c0 + 1)) * 4];
	const float *p01 = &grid[((r0 + 1) * AURA_CBC_COLS + c0) * 4];
	const float *p11 = &grid[((r0 + 1) * AURA_CBC_COLS + (c0 + 1)) * 4];

	float sx0 = p00[2] + fx * (p10[2] - p00[2]);
	float sy0 = p00[3] + fx * (p10[3] - p00[3]);
	float sx1 = p01[2] + fx * (p11[2] - p01[2]);
	float sy1 = p01[3] + fx * (p11[3] - p01[3]);
	os_mutex_unlock(&st->mutex);

	float src_x = sx0 + fy * (sx1 - sx0);
	float src_y = sy0 + fy * (sy1 - sy0);

	struct xrt_vec2 uv = {
	    src_x / (float)AURA_PANEL_WIDTH,
	    src_y / (float)AURA_PANEL_HEIGHT,
	};

	out_result->r = uv;
	out_result->g = uv;
	out_result->b = uv;
	return XRT_SUCCESS;
}

static xrt_result_t
aura_hmd_get_compositor_info(struct xrt_device *xdev,
                             const struct xrt_device_compositor_mode *mode,
                             struct xrt_device_compositor_info *out_info)
{
	struct aura_hmd *hmd = aura_hmd(xdev);
	bool hw_lsr = (hmd != NULL && hmd->shared != NULL && hmd->shared->hw_lsr_enabled);

	/*
	 * Factory Sony ECX343 micro-OLED illumination timing offsets from
	 * `HeadsetConfiguration.compositor_config` (`[120, 90, 72, 60]` Hz):
	 */
	int64_t start_ns = 4854296;
	int64_t end_ns = 18043184;

	if (mode != NULL && mode->frame_interval_ns > 0) {
		if (mode->frame_interval_ns <= 9500000) {
			// 120 Hz (8.33 ms)
			start_ns = 846435;
			end_ns = 9052500;
		} else if (mode->frame_interval_ns <= 12500000) {
			// 90 Hz (11.11 ms)
			start_ns = 1128580;
			end_ns = 12070000;
		} else if (mode->frame_interval_ns <= 15200000) {
			// 72 Hz (13.89 ms)
			start_ns = 4854296;
			end_ns = 18043184;
		} else {
			// 60 Hz (16.67 ms)
			start_ns = 5205501;
			end_ns = 21865501;
		}
	}

	int64_t photons_offset_ns = (start_ns + end_ns) / 2;
#ifdef XRT_OS_OSX
	/*
	 * macOS CAMetalLayer (displaySyncEnabled=YES, FIFO) presents on the next VBlank,
	 * and when X1 on-glasses hardware LSR (`hw_lsr`) is enabled, X1 reprojects every
	 * 120/90/72 Hz OLED slice in ~4.94ms from the embedded `RemoteLsrPoseData` pose!
	 */
	int64_t ws_period_ns = (mode != NULL && mode->frame_interval_ns > 0) ? mode->frame_interval_ns : 16666667;
	if (hw_lsr) {
		photons_offset_ns = ws_period_ns + INT64_C(5000000);
	} else {
		photons_offset_ns += ws_period_ns;
	}
#endif
	float override_ms = debug_get_float_option_aura_photon_offset_ms();
	if (override_ms >= 1.0f && override_ms <= 80.0f) {
		photons_offset_ns = (int64_t)(override_ms * 1e6f);
	}

	/*
	 * When X1 hardware LSR is active (`hw_lsr`), X1 performs 10-slice racing-the-beam
	 * rolling-shutter compensation on-chip, so the host MUST submit an unskewed global
	 * rectilinear projection (`XRT_PANEL_REFRESH_TYPE_GLOBAL`).
	 */
	*out_info = (struct xrt_device_compositor_info){
	    .panel_refresh_type = hw_lsr ? XRT_PANEL_REFRESH_TYPE_GLOBAL : XRT_PANEL_REFRESH_TYPE_ROLLING,
	    .scanout_direction = XRT_SCANOUT_DIRECTION_TOP_TO_BOTTOM,
	    .scanout_time_ns = hw_lsr ? 0 : (end_ns - start_ns),
	    .has_first_pixel_out_to_photons = true,
	    .first_pixel_out_to_photons_ns = photons_offset_ns,
	};
	return XRT_SUCCESS;
}

static void
aura_hmd_destroy(struct xrt_device *xdev)
{
	struct aura_hmd *hmd = aura_hmd(xdev);

	u_var_remove_root(hmd);

	if (hmd->shared != NULL) {
		// Deterministically shut down hardware & blank OLED panels immediately when HMD destroys.
		aura_shared_shutdown_hardware(hmd->shared);
		aura_shared_release(hmd->shared);
		hmd->shared = NULL;
	}

	u_device_free(&hmd->base);
}

static struct xrt_device *
aura_hmd_create(struct aura_shared_state *st)
{
	enum u_device_alloc_flags flags =
	    (enum u_device_alloc_flags)(U_DEVICE_ALLOC_HMD | U_DEVICE_ALLOC_TRACKING_NONE);
	struct aura_hmd *hmd = U_DEVICE_ALLOCATE(struct aura_hmd, flags, 6, 0);

	hmd->shared = aura_shared_retain(st);
	hmd->ipd_m = AURA_DEFAULT_IPD_M;

	hmd->base.name = XRT_DEVICE_VIVE_PRO;
	hmd->base.device_type = XRT_DEVICE_TYPE_HMD;
	hmd->base.update_inputs = aura_hmd_update_inputs;
	hmd->base.get_tracked_pose = aura_hmd_get_tracked_pose;
	hmd->base.get_view_poses = aura_hmd_get_view_poses;
	hmd->base.compute_distortion = aura_hmd_compute_distortion;
	hmd->base.get_compositor_info = aura_hmd_get_compositor_info;
	hmd->base.destroy = aura_hmd_destroy;

	hmd->base.supported.orientation_tracking = true;
	hmd->base.supported.position_tracking = false;
	hmd->base.supported.presence = true;
	hmd->base.supported.compositor_info = true;

	hmd->base.inputs[0].name = XRT_INPUT_GENERIC_HEAD_POSE;
	hmd->base.inputs[1].name = XRT_INPUT_GENERIC_HEAD_DETECT;
	hmd->base.inputs[2].name = XRT_INPUT_VIVE_PRO_SYSTEM_CLICK;
	hmd->base.inputs[3].name = XRT_INPUT_VIVE_PRO_VOLUP_CLICK;
	hmd->base.inputs[4].name = XRT_INPUT_VIVE_PRO_VOLDN_CLICK;
	hmd->base.inputs[5].name = XRT_INPUT_VIVE_PRO_MUTE_MIC_CLICK;

	// Combined 3840x1200 side-by-side stereo display (`1920x1200` per eye; macOS 2-lane DP RGB defaults to 60 Hz)
	hmd->base.hmd->screens[0].w_pixels = AURA_COMBINED_WIDTH;
	hmd->base.hmd->screens[0].h_pixels = AURA_COMBINED_HEIGHT;
#ifdef XRT_OS_OSX
	hmd->base.hmd->screens[0].nominal_frame_interval_ns = (uint64_t)time_s_to_ns(1.0 / 60.0);
#else
	hmd->base.hmd->screens[0].nominal_frame_interval_ns = (uint64_t)time_s_to_ns(1.0 / 72.0);
#endif

	hmd->base.hmd->view_count = 2;
	for (uint32_t eye = 0; eye < 2; eye++) {
		struct xrt_view *v = &hmd->base.hmd->views[eye];
		v->display.w_pixels = AURA_PANEL_WIDTH;
		v->display.h_pixels = AURA_PANEL_HEIGHT;
		v->viewport.x_pixels = eye * AURA_PANEL_WIDTH;
		v->viewport.y_pixels = 0;
		v->viewport.w_pixels = AURA_PANEL_WIDTH;
		v->viewport.h_pixels = AURA_PANEL_HEIGHT;
		v->rot = u_device_rotation_ident;
	}

	// Factory `verified_fov` optical frustums from `glasses_calibration_device_profile.textproto`
	hmd->base.hmd->distortion.fov[0] = (struct xrt_fov){
	    .angle_left = -0.51391670f,
	    .angle_right = +0.50868100f,
	    .angle_up = +0.31378278f,
	    .angle_down = -0.31202582f,
	};
	hmd->base.hmd->distortion.fov[1] = (struct xrt_fov){
	    .angle_left = -0.51617420f,
	    .angle_right = +0.50187993f,
	    .angle_up = +0.31486228f,
	    .angle_down = -0.31430134f,
	};

	size_t bidx = 0;
	hmd->base.hmd->blend_modes[bidx++] = XRT_BLEND_MODE_OPAQUE;
	hmd->base.hmd->blend_modes[bidx++] = XRT_BLEND_MODE_ADDITIVE;
	hmd->base.hmd->blend_modes[bidx++] = XRT_BLEND_MODE_ALPHA_BLEND;
	hmd->base.hmd->blend_mode_count = bidx;

	// Briefly wait up to 500ms if host distortion is active and live gRPC ReceiveBlob is delivering meshes.
	if (!st->hw_lsr_enabled && !st->distortion_disabled) {
		for (int i = 0; i < 25; i++) {
			uint32_t gen = 0;
			bool connected = false;
			os_mutex_lock(&st->mutex);
			gen = st->mesh_generation;
			connected = st->grpc_connected;
			os_mutex_unlock(&st->mutex);
			if (gen >= 3) {
				break; // Both left & right live blobs received!
			}
			if (i >= 8 && !connected) {
				break; // Don't stall windowed desktop startup if glasses aren't plugged in
			}
			os_nanosleep(U_TIME_1MS_IN_NS * 20);
		}
	}

	// Bake high-density 2D UV distortion mesh for `comp_render_gfx` (direct scanout) & expose `COMPUTE` too.
	hmd->base.hmd->distortion.models = XRT_DISTORTION_MODEL_COMPUTE;
	u_distortion_mesh_fill_in_compute(&hmd->base);
	hmd->base.hmd->distortion.preferred = XRT_DISTORTION_MODEL_MESHUV;

	os_mutex_lock(&st->mutex);
	snprintf(hmd->base.str, XRT_DEVICE_NAME_LEN, "XREAL Aura (%s)", st->serial_number);
	snprintf(hmd->base.serial, XRT_DEVICE_NAME_LEN, "%s", st->serial_number);
	os_mutex_unlock(&st->mutex);

	u_var_add_root(hmd, "XREAL Aura HMD", true);
	u_var_add_log_level(hmd, &st->log_level, "Log level");
	u_var_add_f32(hmd, &hmd->ipd_m, "IPD (m)");
	u_var_add_ro_u64(hmd, &st->usb_imu_samples, "2 kHz USB IMU samples");
	u_var_add_ro_u64(hmd, &st->grpc_imu_samples, "gRPC fallback IMU samples");
	u_var_add_ro_u64(hmd, &st->uvc_stereo_frames, "UVC stereo frames (EP 0x83)");
	u_var_add_ro_u64(hmd, &st->last_uvc_exposure_ns, "UVC exposure (ns)");
	u_var_add_ro_u8(hmd, (uint8_t *)&st->slam_active, "Basalt 6DoF SLAM active");
	u_var_add_ro_u8(hmd, (uint8_t *)&st->slam_tracked, "Basalt 6DoF SLAM tracked");
	u_var_add_ro_u8(hmd, (uint8_t *)&st->hand_tracking_active, "Mercury hand tracking active");
	u_var_add_ro_vec3_f32(hmd, &st->last_gyro_rad_s, "Gyro (rad/s, THIRD_EYE)");
	u_var_add_ro_vec3_f32(hmd, &st->last_accel_m_s2, "Accel (m/s^2, THIRD_EYE)");
	u_var_add_ro_f32(hmd, &st->last_temp_c, "IMU Temp (C)");
	u_var_add_bool(hmd, &st->is_worn, "Wear sensor (is_worn)");
	u_var_add_bool(hmd, &st->display_power_enabled, "OLED panels enabled");
	u_var_add_ro_u8(hmd, (uint8_t *)&st->hw_lsr_enabled, "On-glasses X1 HW LSR");
	hmd->recenter_btn.cb = aura_recenter_btn_cb;
	hmd->recenter_btn.ptr = hmd;
	u_var_add_button(hmd, &hmd->recenter_btn, "Recenter Yaw / 6DoF Origin");

	return &hmd->base;
}

int
xreal_aura_create_devices(struct xrt_frame_context *xfctx,
                          enum u_logging_level log_level,
                          struct xrt_device **out_hmd,
                          struct xrt_device **out_left_ctrl,
                          struct xrt_device **out_right_ctrl,
                          struct xrt_device **out_ht_left,
                          struct xrt_device **out_ht_right)
{
	if (out_ht_left != NULL) {
		*out_ht_left = NULL;
	}
	if (out_ht_right != NULL) {
		*out_ht_right = NULL;
	}

	struct aura_shared_state *st = aura_shared_create(log_level);
	if (st == NULL) {
		return -1;
	}

	struct xrt_device *hmd = aura_hmd_create(st);
	if (hmd == NULL) {
		aura_shared_release(st);
		return -1;
	}

	struct xrt_device *ht_dev = NULL;
	aura_shared_setup_slam_and_hand_tracking(st, xfctx, hmd, &ht_dev);
	hmd->supported.position_tracking = st->slam_active;

	struct xrt_device *ht_left = NULL;
	struct xrt_device *ht_right = NULL;
#ifdef XRT_BUILD_DRIVER_HANDTRACKING
	if (ht_dev != NULL && debug_get_bool_option_aura_ht_ctrl_emu()) {
		struct xrt_device *two_hands[2] = {NULL, NULL};
		cemu_devices_create(hmd, ht_dev, two_hands);
		ht_left = two_hands[0];
		ht_right = two_hands[1];
	} else
#endif
	    if (ht_dev != NULL) {
		ht_left = ht_dev;
		ht_right = ht_dev;
	}

	struct xrt_device *left_ctrl = NULL;
	struct xrt_device *right_ctrl = NULL;
	if (ht_left != NULL && ht_left != ht_right && debug_get_bool_option_aura_ht_ctrl_emu()) {
		// Pinch/aim controller emulation explicitly requested over temple companion controllers.
		left_ctrl = NULL;
		right_ctrl = NULL;
	} else {
		left_ctrl = aura_controller_create(st, XRT_DEVICE_TYPE_LEFT_HAND_CONTROLLER);
		right_ctrl = aura_controller_create(st, XRT_DEVICE_TYPE_RIGHT_HAND_CONTROLLER);
	}

	// Release our initial creator reference; HMD + controllers each hold their own retained reference.
	aura_shared_release(st);

	*out_hmd = hmd;
	*out_left_ctrl = left_ctrl;
	*out_right_ctrl = right_ctrl;
	if (out_ht_left != NULL) {
		*out_ht_left = ht_left;
	}
	if (out_ht_right != NULL) {
		*out_ht_right = ht_right;
	}
	return 0;
}

bool
xreal_aura_is_aura_hmd(struct xrt_device *xdev)
{
	return (xdev != NULL && xdev->destroy == aura_hmd_destroy);
}

bool
xreal_aura_hmd_uses_hw_lsr(struct xrt_device *xdev)
{
	if (!xreal_aura_is_aura_hmd(xdev)) {
		return false;
	}
	struct aura_hmd *hmd = aura_hmd(xdev);
	return (hmd->shared != NULL && hmd->shared->hw_lsr_enabled);
}

bool
xreal_aura_hmd_encode_lsr_pixels(struct xrt_device *xdev,
                                 const struct xrt_pose *render_head_pose,
                                 const struct xrt_fov fovs[2],
                                 int64_t predicted_display_time_ns,
                                 uint32_t out_pixels[XREAL_AURA_LSR_PIXEL_WIDTH])
{
	if (!xreal_aura_is_aura_hmd(xdev) || out_pixels == NULL || fovs == NULL) {
		return false;
	}
	struct aura_hmd *hmd = aura_hmd(xdev);
	if (hmd->shared == NULL || !hmd->shared->hw_lsr_enabled) {
		// Even in AURA_HW_LSR=0 (`LSR_LOCATION_HOST`), mask `(0..1279, y=0)` to opaque black so
		// white 3D scene geometry at `y=0` can never feed `0xFFFFFFFF` (`NaN`) into X1's background
		// `parse_puck_pixel_data` scanner!
		for (size_t i = 0; i < XREAL_AURA_LSR_PIXEL_WIDTH; i++) {
			out_pixels[i] = 0xFF000000u;
		}
		return true;
	}
	aura_shared_encode_lsr_pixels(hmd->shared, render_head_pose, fovs, predicted_display_time_ns, out_pixels);
	return true;
}
