// Copyright 2026, XREAL Aura macOS OpenXR Port Contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Refcounted shared state, factory `IMU_0 -> THIRD_EYE` 3DoF fusion,
 *         yaw recentering, button handling, and OLED burn-in guard.
 * @ingroup drv_xreal_aura
 */

#include "aura_internal.h"
#include "aura_mesh_fallback.inc"

#include "../multi_wrapper/multi.h"
#ifdef XRT_BUILD_DRIVER_HANDTRACKING
#include "../ht/ht_interface.h"
#endif

#include "math/m_mathinclude.h"
#include "math/m_space.h"
#include "math/m_vec3.h"
#include "tracking/t_tracking.h"
#include "util/u_debug.h"
#include "util/u_frame.h"
#include "util/u_misc.h"
#include "util/u_sink.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

DEBUG_GET_ONCE_BOOL_OPTION(aura_force_unblank, "AURA_FORCE_UNBLANK", false)
DEBUG_GET_ONCE_BOOL_OPTION(aura_no_distortion, "AURA_NO_DISTORTION", false)
DEBUG_GET_ONCE_BOOL_OPTION(aura_hw_lsr, "AURA_HW_LSR", true)
DEBUG_GET_ONCE_BOOL_OPTION(aura_watch_x1_logs, "AURA_WATCH_X1_LOGS", false)
DEBUG_GET_ONCE_BOOL_OPTION(aura_button_hw_control, "AURA_BUTTON_HW_CONTROL", false)
DEBUG_GET_ONCE_NUM_OPTION(aura_brightness, "AURA_BRIGHTNESS", 70)
DEBUG_GET_ONCE_NUM_OPTION(aura_dimming, "AURA_DIMMING", 4)
DEBUG_GET_ONCE_BOOL_OPTION(aura_slam, "AURA_SLAM", true)
DEBUG_GET_ONCE_BOOL_OPTION(aura_hand_tracking, "AURA_HAND_TRACKING", true)

/*
 * Optional optical display pitch tweak (degrees) relative to factory `THIRD_EYE` (`eye-left`).
 * Factory `aura_openpx_device_profile.textproto` (`lut_frame_t_eye`) co-aligns `eye-left`
 * with `THIRD_EYE` (`0.037 deg` delta, `IMU_0_t_THIRD_EYE` already removes the `8.52 deg`
 * temple-to-display slope), so default is `0.0f`. Override via `AURA_PITCH_OFFSET_DEG` if desired.
 */
#define AURA_DEFAULT_DISPLAY_PITCH_OFFSET_DEG 0.0f

/*
 * Factory `IMU_0` (InvenSense ICM-45686, key 100) calibration & extrinsics
 * from `glasses_calibration_device_profile.textproto` & X1 `pilot.log`:
 *   IMU_0 == ANDROID_FRAME == OPENGL (+X right, +Y up, +Z backward / -Z forward)
 *   OpenPX `IMU_0_t_THIRD_EYE.q` (JPL) = (w=0.9963218, x=-0.07426415, y=0.04171829, z=-0.00934464)
 *   -> Hamilton `imu_T_head` (`head -> imu`) = (+0.07426415, -0.04171829, +0.00934464, +0.99632178)
 *   -> Hamilton `head_T_imu` (`imu -> head`, transforming IMU_0 vectors into THIRD_EYE):
 *      conj(imu_T_head) = (-0.07426415, +0.04171829, -0.00934464, +0.99632178)
 */
static const struct xrt_vec3 k_imu0_gyro_scale = {0.99589324f, 0.99552890f, 0.99995848f};
static const struct xrt_vec3 k_imu0_gyro_bias = {0.00014029f, -0.00254271f, -0.00082846f};
static const struct xrt_vec3 k_imu0_accel_scale = {1.00063677f, 0.99944761f, 0.99676238f};
static const struct xrt_vec3 k_imu0_accel_bias = {0.02507319f, -0.00643474f, -0.04205474f};

static const struct xrt_quat k_thirdeye_from_imu0 = {
    .x = -0.07426415f,
    .y = +0.04171829f,
    .z = -0.00934464f,
    .w = +0.99632178f,
};

//! Factory `IMU_0 -> THIRD_EYE` translation in `IMU_0` meters (`glasses_calibration_device_profile.textproto`).
static const struct xrt_vec3 k_imu0_p_thirdeye = {
    +0.05969035f,
    -0.01804555f,
    +0.03354879f,
};

//! Basalt Z-up World (`+X right, +Y forward, +Z up`) -> OpenXR Y-up World (`+X right, +Y up, -Z forward`): `R_x(-90 deg)`.
static const struct xrt_pose k_oxr_from_basalt_world = {
    .orientation = {.x = -0.70710678f, .y = 0.0f, .z = 0.0f, .w = +0.70710678f},
    .position = {0.0f, 0.0f, 0.0f},
};

static struct xrt_quat
compute_gravity_alignment_quat(const struct xrt_vec3 *accel_disp)
{
	float len = m_vec3_len(*accel_disp);
	if (len < 7.0f || len > 13.0f) {
		return (struct xrt_quat)XRT_QUAT_IDENTITY;
	}
	struct xrt_vec3 a = {accel_disp->x / len, accel_disp->y / len, accel_disp->z / len};
	// Shortest-arc rotation q such that q * a == +Y (0, 1, 0):
	//   a x (0, 1, 0) = (-a.z, 0, a.x),  a . (0, 1, 0) = a.y
	if (a.y < -0.9999f) {
		// Upside-down 180 deg around +X
		return (struct xrt_quat){.x = 1.0f, .y = 0.0f, .z = 0.0f, .w = 0.0f};
	}
	struct xrt_quat q = {
	    .x = -a.z,
	    .y = 0.0f,
	    .z = a.x,
	    .w = 1.0f + a.y,
	};
	math_quat_normalize(&q);
	return q;
}

static struct xrt_quat
build_display_from_imu0_quat(float pitch_offset_deg)
{
	struct xrt_quat q_eye_from_imu = k_thirdeye_from_imu0;
	math_quat_normalize(&q_eye_from_imu);

	// `THIRD_EYE` points `pitch_offset_deg` downward relative to the birdbath display optical axis.
	// To express IMU vectors in the level DISPLAY frame, rotate vectors by `-pitch_offset_deg` around +X.
	float rad = -pitch_offset_deg * ((float)M_PI / 180.0f);
	struct xrt_vec3 x_axis = {1.0f, 0.0f, 0.0f};
	struct xrt_quat q_disp_from_eye = XRT_QUAT_IDENTITY;
	math_quat_from_angle_vector(rad, &x_axis, &q_disp_from_eye);

	struct xrt_quat out = XRT_QUAT_IDENTITY;
	math_quat_rotate(&q_disp_from_eye, &q_eye_from_imu, &out);
	math_quat_normalize(&out);
	return out;
}

static const char *
button_name(enum aura_button_id btn)
{
	switch (btn) {
	case AURA_BTN_HOME: return "Home";
	case AURA_BTN_BRIGHTNESS: return "Brightness";
	case AURA_BTN_VOL_UP: return "VolumeUp";
	case AURA_BTN_VOL_DOWN: return "VolumeDown";
	default: return "Unknown";
	}
}

static struct xrt_quat
compute_inverse_yaw(const struct xrt_quat *q)
{
	// Project forward vector (0, 0, -1) into world space to extract pure horizontal yaw around +Y.
	struct xrt_vec3 fwd_local = {0.0f, 0.0f, -1.0f};
	struct xrt_vec3 fwd_world = {0.0f, 0.0f, -1.0f};
	math_quat_rotate_vec3(q, &fwd_local, &fwd_world);

	float horiz_len = sqrtf(fwd_world.x * fwd_world.x + fwd_world.z * fwd_world.z);
	if (horiz_len < 1e-4f) {
		return (struct xrt_quat)XRT_QUAT_IDENTITY;
	}
	float yaw_rad = atan2f(fwd_world.x, -fwd_world.z);
	struct xrt_vec3 up_axis = {0.0f, 1.0f, 0.0f};
	struct xrt_quat inv_yaw = XRT_QUAT_IDENTITY;
	math_quat_from_angle_vector(yaw_rad, &up_axis, &inv_yaw);
	return inv_yaw;
}

bool
aura_shared_should_enable_oled_locked(struct aura_shared_state *st, uint64_t now_ns)
{
	if (st->shutting_down || !st->hw_active) {
		return false;
	}
	if (st->is_worn) {
		return true;
	}
	if (st->force_unblank_enabled && now_ns < st->force_unblank_deadline_ns) {
		return true;
	}
	return false;
}

struct aura_shared_state *
aura_shared_create(enum u_logging_level log_level)
{
	struct aura_shared_state *st = U_TYPED_CALLOC(struct aura_shared_state);
	os_mutex_init(&st->mutex);
	os_mutex_init(&st->slam_query_mutex);
	st->refcount = 1;
	st->log_level = log_level;
	st->hw_active = true;

	m_imu_3dof_init(&st->fusion, M_IMU_3DOF_USE_GRAVITY_DUR_300MS);
	st->strapdown_rot_xyzw[0] = 0.0;
	st->strapdown_rot_xyzw[1] = 0.0;
	st->strapdown_rot_xyzw[2] = 0.0;
	st->strapdown_rot_xyzw[3] = 1.0;
	st->strapdown_has_prev = false;
	st->last_imu_from_usb = false;
	st->prev_raw_cal_gyro_eye = (struct xrt_vec3)XRT_VEC3_ZERO;
	st->prev_unbiased_gyro_eye = (struct xrt_vec3)XRT_VEC3_ZERO;
	st->residual_gyro_bias_eye = (struct xrt_vec3)XRT_VEC3_ZERO;
	st->quasi_static_dur_ns = 0;
	st->still_bias_dur_ns = 0;
	m_relation_history_create(&st->relation_hist);
	st->yaw_offset = (struct xrt_quat)XRT_QUAT_IDENTITY;
	st->gravity_seeded = false;
	st->has_initial_yaw = false;
	st->last_imu_fusion_ts_ns = 0;
	st->pending_wear_recenter_ns = 0;

	float pitch_deg = AURA_DEFAULT_DISPLAY_PITCH_OFFSET_DEG;
	const char *pitch_env = getenv("AURA_PITCH_OFFSET_DEG");
	if (pitch_env != NULL && pitch_env[0] != '\0') {
		char *endp = NULL;
		float parsed = strtof(pitch_env, &endp);
		if (endp != pitch_env && isfinite(parsed) && parsed >= -60.0f && parsed <= 60.0f) {
			pitch_deg = parsed;
		}
	}
	st->display_pitch_offset_deg = pitch_deg;
	st->display_from_imu0 = build_display_from_imu0_quat(pitch_deg);
	math_quat_invert(&st->display_from_imu0, &st->slam_imu0_from_display.orientation);
	math_quat_normalize(&st->slam_imu0_from_display.orientation);
	st->slam_imu0_from_display.position = k_imu0_p_thirdeye;
	st->slam_recenter_offset = (struct xrt_pose)XRT_POSE_IDENTITY;
	U_LOG_IFL_I(st->log_level, "XREAL Aura: optical display pitch offset = %.2f deg (AURA_PITCH_OFFSET_DEG)",
	            st->display_pitch_offset_deg);

	// Seed relation history with an upright identity orientation & valid 3DoF origin at startup.
	struct xrt_space_relation init_rel = XRT_SPACE_RELATION_ZERO;
	init_rel.relation_flags = (enum xrt_space_relation_flags)(XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
	                                                          XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
	                                                          XRT_SPACE_RELATION_POSITION_VALID_BIT);
	init_rel.pose.orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
	m_relation_history_push(st->relation_hist, &init_rel, os_monotonic_get_ns());

	// Load compiled-in factory FORMAT_V1_CBC distortion meshes immediately (updated live via gRPC ReceiveBlob).
	memcpy(st->mesh_cbc, k_aura_fallback_mesh_cbc, sizeof(st->mesh_cbc));
	st->mesh_generation = 1;
	st->distortion_disabled = debug_get_bool_option_aura_no_distortion();
	const char *dist_env = getenv("AURA_DISTORTION");
	if (dist_env != NULL && strcmp(dist_env, "none") == 0) {
		st->distortion_disabled = true;
	}

	st->hw_button_control = debug_get_bool_option_aura_button_hw_control();

	int br = (int)debug_get_num_option_aura_brightness();
	if (br < 0) {
		br = 0;
	} else if (br > 100) {
		br = 100;
	}
	st->desired_brightness_pct = br;

	int dm = (int)debug_get_num_option_aura_dimming();
	if (dm < 0) {
		dm = 0;
	} else if (dm > 4) {
		dm = 4;
	}
	st->desired_dimming_level = dm;

	// Burn-in guard defaults: unworn -> OLEDs stay disabled!
	st->is_worn = false;
	st->wear_known = false;
	st->force_unblank_enabled = debug_get_bool_option_aura_force_unblank();
	if (st->force_unblank_enabled) {
		st->force_unblank_deadline_ns = os_monotonic_get_ns() + AURA_MAX_FORCE_UNBLANK_NS;
		U_LOG_IFL_W(st->log_level,
		            "XREAL Aura SAFETY: AURA_FORCE_UNBLANK=1 active — desk unblank capped to 60 seconds max!");
	}

	snprintf(st->serial_number, sizeof(st->serial_number), "XREAL-AURA");
	snprintf(st->firmware_version, sizeof(st->firmware_version), "unknown");

	// Start hardware workers (USB 2 kHz IMU + TLS 1.3 gRPC + macOS IOHID Consumer buttons)
	bool windowed_only = false;
	const char *win_no_hw_env = getenv("AURA_WINDOWED_NO_HW");
	if (win_no_hw_env != NULL && strcmp(win_no_hw_env, "1") == 0) {
		windowed_only = true;
	}
	bool is_desktop_window = windowed_only;
	const char *win_env = getenv("AURA_WINDOWED");
	if (win_env != NULL && (strcmp(win_env, "1") == 0 || strcasecmp(win_env, "true") == 0)) {
		is_desktop_window = true;
	}

	st->hw_lsr_enabled = !is_desktop_window && debug_get_bool_option_aura_hw_lsr();
	st->watch_x1_logs = debug_get_bool_option_aura_watch_x1_logs();
	uint64_t create_mono_ns = os_monotonic_get_ns();
	st->lsr_clock_epoch_ns =
	    (create_mono_ns > UINT64_C(1000000000)) ? (create_mono_ns - UINT64_C(1000000000)) : UINT64_C(0);
	st->latest_imu_orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
	st->latest_imu_host_ts_ns = 0;
	st->latest_imu_lsr_ts_ns = 0;
	st->has_latest_imu_pose = false;
#ifdef XRT_FEATURE_SLAM
	st->slam_wanted = !windowed_only && debug_get_bool_option_aura_slam();
#else
	st->slam_wanted = false;
#endif
#ifdef XRT_BUILD_DRIVER_HANDTRACKING
	st->hand_tracking_wanted = !windowed_only && debug_get_bool_option_aura_hand_tracking();
#else
	st->hand_tracking_wanted = false;
#endif
	U_LOG_IFL_I(st->log_level, "XREAL Aura: on-glasses X1 hardware 3DoF/6DoF LSR + GDC = %s (AURA_HW_LSR)",
	            st->hw_lsr_enabled ? "ENABLED (LSR_LOCATION_FRAMES + 1280x1 pixel row)" : "DISABLED (LSR_LOCATION_HOST)");

	if (!windowed_only) {
#if defined(XRT_OS_OSX)
		// Start black CoreGraphics display shield BEFORE USB auto-knock so macOS's white menu bar
		// at row y=0 can never be scanned out to X1 Flinger during Halo DP bring-up!
		st->display_shield = aura_display_shield_start_macos(st);
		// Arm `kIOFirstPublishNotification` BEFORE `aura_usb_imu_start` so we claim UVC perception
		// Interface 3 & 4 ahead of macOS `UVCAssistant` with zero root/suid privileges!
		st->uvc_macos = aura_uvc_macos_start(st);
#elif defined(XRT_OS_LINUX)
		if (st->hw_lsr_enabled) {
			assert(!"XREAL Aura desktop y=0 LSR shield / DRM lease bring-up not implemented on Linux");
		}
#elif defined(XRT_OS_WINDOWS)
		if (st->hw_lsr_enabled) {
			assert(!"XREAL Aura desktop y=0 LSR shield / direct display bring-up not implemented on Windows");
		}
#else
#error "XREAL Aura driver: unsupported target OS"
#endif
		st->usb_imu = aura_usb_imu_start(st);
		st->grpc = aura_grpc_client_start(st);
#if defined(XRT_OS_OSX)
		st->hid_buttons = aura_hid_buttons_start_macos(st);
#elif defined(XRT_OS_LINUX) || defined(XRT_OS_WINDOWS)
		// gRPC Input.OpenStream delivers temple button events cross-platform; optional native HID
		// Consumer Control (0x0C) listener can be slotted in here for Linux hidraw / WindowsRawInput.
		st->hid_buttons = NULL;
#else
#error "XREAL Aura driver: unsupported target OS"
#endif

		// If hardware LSR is enabled and we attached to an already-booted Halo session, wait briefly
		// for ObserveState + WatchLogs (NRPerception NaN detector) to confirm whether a one-time
		// shielded Halo reset is needed BEFORE the compositor binds its CAMetalLayer!
		if (st->hw_lsr_enabled) {
			for (int i = 0; i < 120; i++) {
				bool checked = false;
				bool shielded = false;
				os_mutex_lock(&st->mutex);
				checked = st->initial_lsr_checked;
				shielded = st->boot_was_shielded;
				os_mutex_unlock(&st->mutex);
				if (checked || shielded) {
					break;
				}
#ifdef XRT_OS_OSX
				if (st->display_shield != NULL) {
					aura_display_shield_pump_macos(st->display_shield);
				}
#endif
				os_nanosleep(U_TIME_1MS_IN_NS * 25);
			}

			// Give WatchLogs ~150 ms (~75 NRPerception 500 Hz IMU ticks) to flag any prior NaN state
			// if X1 was sitting parked in LSR_LOCATION_HOST on an unshielded macOS desktop.
			for (int i = 0; i < 6; i++) {
				bool stop_wait = false;
				os_mutex_lock(&st->mutex);
				stop_wait = (st->boot_was_shielded || st->request_shielded_rebounce ||
				             st->rebounce_in_progress);
				os_mutex_unlock(&st->mutex);
				if (stop_wait) {
					break;
				}
#ifdef XRT_OS_OSX
				if (st->display_shield != NULL) {
					aura_display_shield_pump_macos(st->display_shield);
				}
#endif
				os_nanosleep(U_TIME_1MS_IN_NS * 25);
			}

			bool rebouncing = false;
			os_mutex_lock(&st->mutex);
			rebouncing = (st->request_shielded_rebounce || st->rebounce_in_progress);
			os_mutex_unlock(&st->mutex);

			if (rebouncing) {
				for (int i = 0; i < 400; i++) {
					bool ready = false;
					os_mutex_lock(&st->mutex);
					ready = (!st->request_shielded_rebounce && !st->rebounce_in_progress &&
					         st->boot_was_shielded && st->grpc_connected);
					os_mutex_unlock(&st->mutex);
					if (ready) {
						break;
					}
#ifdef XRT_OS_OSX
					if (st->display_shield != NULL) {
						aura_display_shield_pump_macos(st->display_shield);
					}
#endif
					os_nanosleep(U_TIME_1MS_IN_NS * 50);
				}
			}
		}
	}

	return st;
}

struct aura_shared_state *
aura_shared_retain(struct aura_shared_state *st)
{
	if (st == NULL) {
		return NULL;
	}
	os_mutex_lock(&st->mutex);
	st->refcount++;
	os_mutex_unlock(&st->mutex);
	return st;
}

void
aura_shared_shutdown_hardware(struct aura_shared_state *st)
{
	if (st == NULL) {
		return;
	}

	struct aura_grpc_client *grpc = NULL;
	struct aura_usb_imu *usb_imu = NULL;
#ifdef XRT_OS_OSX
	struct aura_hid_buttons *hid_buttons = NULL;
	struct aura_display_shield *display_shield = NULL;
	struct aura_uvc_macos *uvc_macos = NULL;
#endif

	os_mutex_lock(&st->mutex);
	uint64_t usb_n = st->usb_imu_samples;
	uint64_t usb_drops = st->usb_imu_dropped_frames;
	uint64_t grpc_n = st->grpc_imu_samples;
	uint64_t uvc_n = st->uvc_stereo_frames;
	uint64_t uvc_bad = st->uvc_bad_frames;
	double wire_ms = st->last_usb_wire_latency_ms;
	st->shutting_down = true;
	st->hw_active = false;
	st->tracking_sinks_ready = false;
	memset(&st->tracking_sinks, 0, sizeof(st->tracking_sinks));
	grpc = st->grpc;
	st->grpc = NULL;
	usb_imu = st->usb_imu;
	st->usb_imu = NULL;
#ifdef XRT_OS_OSX
	hid_buttons = st->hid_buttons;
	st->hid_buttons = NULL;
	display_shield = st->display_shield;
	st->display_shield = NULL;
	uvc_macos = st->uvc_macos;
	st->uvc_macos = NULL;
#endif
	os_mutex_unlock(&st->mutex);

	if (usb_n > 0 || grpc_n > 0 || uvc_n > 0) {
		U_LOG_IFL_I(st->log_level,
		            "XREAL Aura telemetry: usb_imu=%llu usb_dropped=%llu grpc_imu=%llu uvc_stereo=%llu (bad=%llu) "
		            "last_usb_wire_age=%.2f ms",
		            (unsigned long long)usb_n, (unsigned long long)usb_drops, (unsigned long long)grpc_n,
		            (unsigned long long)uvc_n, (unsigned long long)uvc_bad, wire_ms);
	}

	// 1. Stop gRPC first so it synchronously sends DISPLAY_DISABLED + LSR_LOCATION_HOST before shield release!
	if (grpc != NULL) {
		aura_grpc_client_stop_and_blank(grpc);
	}
#ifdef XRT_OS_OSX
	if (uvc_macos != NULL) {
		aura_uvc_macos_stop(uvc_macos);
	}
	if (hid_buttons != NULL) {
		aura_hid_buttons_stop_macos(hid_buttons);
	}
#endif
	if (usb_imu != NULL) {
		aura_usb_imu_stop(usb_imu);
	}
#ifdef XRT_OS_OSX
	if (display_shield != NULL) {
		// Give X1 Flinger one VBlank (~35 ms) to commit DISPLAY_DISABLED (`no_present = 1`)
		// before removing the black macOS shield window!
		os_nanosleep(U_TIME_1MS_IN_NS * 35);
		aura_display_shield_stop_macos(display_shield);
	}
#endif
}

void
aura_shared_release(struct aura_shared_state *st)
{
	if (st == NULL) {
		return;
	}

	os_mutex_lock(&st->mutex);
	int rem = --st->refcount;
	os_mutex_unlock(&st->mutex);

	if (rem > 0) {
		return;
	}

	aura_shared_shutdown_hardware(st);

	if (st->own_xfctx_active) {
		xrt_frame_context_destroy_nodes(&st->own_xfctx);
		st->own_xfctx_active = false;
	}

	m_imu_3dof_close(&st->fusion);
	m_relation_history_destroy(&st->relation_hist);
	os_mutex_destroy(&st->slam_query_mutex);
	os_mutex_destroy(&st->mutex);
	free(st);
}

void
aura_shared_push_imu_sample(struct aura_shared_state *st,
                            uint64_t host_sync_ts_ns,
                            uint64_t glasses_ts_ns,
                            const struct xrt_vec3 *raw_gyro,
                            const struct xrt_vec3 *raw_accel,
                            float temp_c,
                            bool from_usb)
{
	// 1. Apply factory ICM-45686 bias & scale calibration in IMU_0 frame.
	struct xrt_vec3 gyro_imu = {
	    (raw_gyro->x - k_imu0_gyro_bias.x) * k_imu0_gyro_scale.x,
	    (raw_gyro->y - k_imu0_gyro_bias.y) * k_imu0_gyro_scale.y,
	    (raw_gyro->z - k_imu0_gyro_bias.z) * k_imu0_gyro_scale.z,
	};
	struct xrt_vec3 accel_imu = {
	    (raw_accel->x - k_imu0_accel_bias.x) * k_imu0_accel_scale.x,
	    (raw_accel->y - k_imu0_accel_bias.y) * k_imu0_accel_scale.y,
	    (raw_accel->z - k_imu0_accel_bias.z) * k_imu0_accel_scale.z,
	};

	// 2. Rotate IMU_0 into DISPLAY optical frame (OpenXR HMD reference frame: +X right, +Y up, -Z forward).
	struct xrt_vec3 gyro_cal_eye = XRT_VEC3_ZERO;
	struct xrt_vec3 accel_eye = XRT_VEC3_ZERO;
	math_quat_rotate_vec3(&st->display_from_imu0, &gyro_imu, &gyro_cal_eye);
	math_quat_rotate_vec3(&st->display_from_imu0, &accel_imu, &accel_eye);

	uint64_t now_host_ns = os_monotonic_get_ns();
	uint64_t now_lsr_ns = aura_shared_to_lsr_clock_ns(st, now_host_ns);

	os_mutex_lock(&st->mutex);

	// 3a. Seed 3DoF gravity tilt & initial forward yaw immediately on first valid accelerometer reading
	//     so there is zero startup horizon tilt.
	float accel_len = m_vec3_len(accel_eye);
	if (!st->gravity_seeded && accel_len >= 7.5f && accel_len <= 12.0f) {
		st->fusion.rot = compute_gravity_alignment_quat(&accel_eye);
		st->strapdown_rot_xyzw[0] = (double)st->fusion.rot.x;
		st->strapdown_rot_xyzw[1] = (double)st->fusion.rot.y;
		st->strapdown_rot_xyzw[2] = (double)st->fusion.rot.z;
		st->strapdown_rot_xyzw[3] = (double)st->fusion.rot.w;
		st->yaw_offset = compute_inverse_yaw(&st->fusion.rot);
		st->gravity_seeded = true;
	}

	// 3b. Exact hardware timestamp `dt` without sticky clamping (immune to USB/TCP arrival jitter).
	uint64_t hw_ts_ns = (glasses_ts_ns > 0) ? glasses_ts_ns : now_host_ns;
	double dt = 0.0;
	if (!st->strapdown_has_prev || st->last_imu_from_usb != from_usb) {
		st->last_imu_fusion_ts_ns = hw_ts_ns;
		st->last_imu_from_usb = from_usb;
		st->prev_raw_cal_gyro_eye = gyro_cal_eye;
		st->prev_unbiased_gyro_eye = m_vec3_sub(gyro_cal_eye, st->residual_gyro_bias_eye);
		st->strapdown_has_prev = true;
		st->quasi_static_dur_ns = 0;
		st->still_bias_dur_ns = 0;
	} else {
		int64_t delta_ns = (int64_t)hw_ts_ns - (int64_t)st->last_imu_fusion_ts_ns;
		if (delta_ns <= 0) {
			// Duplicate or out-of-order sample: ignore without advancing state.
			os_mutex_unlock(&st->mutex);
			return;
		}
		st->last_imu_fusion_ts_ns = hw_ts_ns;
		if (delta_ns <= INT64_C(100000000)) {
			dt = (double)delta_ns * 1e-9;
		} else {
			// Discontinuity > 100 ms: step 1 nominal 1 kHz period and reset coning/stillness history.
			dt = 0.001;
			st->prev_raw_cal_gyro_eye = gyro_cal_eye;
			st->prev_unbiased_gyro_eye = m_vec3_sub(gyro_cal_eye, st->residual_gyro_bias_eye);
			st->quasi_static_dur_ns = 0;
			st->still_bias_dur_ns = 0;
		}
	}

	// 3c. Strict stationary residual thermal gyro-bias tracking (requires >= 600 ms continuous stillness).
	float raw_cal_len = m_vec3_len(gyro_cal_eye);
	struct xrt_vec3 raw_step = m_vec3_sub(gyro_cal_eye, st->prev_raw_cal_gyro_eye);
	float raw_step_len = m_vec3_len(raw_step);
	st->prev_raw_cal_gyro_eye = gyro_cal_eye;
	if (dt > 0.0 && dt <= 0.020 && raw_cal_len < 0.025f && raw_step_len < 0.012f &&
	    fabsf(accel_len - 9.80665f) < 0.25f) {
		st->still_bias_dur_ns += (uint64_t)(dt * 1e9);
		if (st->still_bias_dur_ns >= UINT64_C(600000000)) {
			const float bias_alpha = (float)(dt / (2.0 + dt));
			const float k_max_res_bias = 0.012f; // <= 0.69 deg/s guard rail
			st->residual_gyro_bias_eye.x += bias_alpha * (gyro_cal_eye.x - st->residual_gyro_bias_eye.x);
			st->residual_gyro_bias_eye.y += bias_alpha * (gyro_cal_eye.y - st->residual_gyro_bias_eye.y);
			st->residual_gyro_bias_eye.z += bias_alpha * (gyro_cal_eye.z - st->residual_gyro_bias_eye.z);
			st->residual_gyro_bias_eye.x = CLAMP(st->residual_gyro_bias_eye.x, -k_max_res_bias, k_max_res_bias);
			st->residual_gyro_bias_eye.y = CLAMP(st->residual_gyro_bias_eye.y, -k_max_res_bias, k_max_res_bias);
			st->residual_gyro_bias_eye.z = CLAMP(st->residual_gyro_bias_eye.z, -k_max_res_bias, k_max_res_bias);
		}
	} else {
		st->still_bias_dur_ns = 0;
	}

	struct xrt_vec3 gyro_eye = m_vec3_sub(gyro_cal_eye, st->residual_gyro_bias_eye);

	// 3d. Minimum-delay clock mapper from glasses monotonic clock to host `os_monotonic_get_ns()`.
	//     Snaps immediately to lower-latency arrivals so batched packets never map into the future.
	uint64_t host_ts_ns = now_host_ns;
	if (glasses_ts_ns > 0) {
		int64_t sample_offset = (int64_t)now_host_ns - (int64_t)glasses_ts_ns;
		if (!st->clock_offset_valid || llabs(sample_offset - st->host_minus_glasses_ns) > INT64_C(250000000)) {
			st->host_minus_glasses_ns = sample_offset;
			st->clock_offset_valid = true;
		} else if (sample_offset < st->host_minus_glasses_ns) {
			// Fresher packet with lower transport buffering delay -> snap minimum latency bound!
			st->host_minus_glasses_ns = sample_offset;
		} else {
			// Buffered packet -> very gentle upward slew (1/4096) to follow crystal drift without jitter.
			int64_t err = sample_offset - st->host_minus_glasses_ns;
			st->host_minus_glasses_ns += err / 4096;
		}
		int64_t mapped = (int64_t)glasses_ts_ns + st->host_minus_glasses_ns;
		if (mapped > 0) {
			host_ts_ns = (uint64_t)mapped;
		}
		if (host_ts_ns > now_host_ns) {
			host_ts_ns = now_host_ns;
		}
	}

	if (host_ts_ns <= st->last_pushed_host_ts_ns) {
		host_ts_ns = st->last_pushed_host_ts_ns + 1000; // +1 us monotonic forward progress
	}
	st->last_pushed_host_ts_ns = host_ts_ns;

	// 4a. Double-precision 2nd-order Bortz coning + trapezoidal midpoint strapdown gyro integration:
	//       theta = 0.5 * (w_prev + w_cur) * dt + (1/12) * (w_prev x w_cur) * dt^2
	if (dt > 0.0) {
		const struct xrt_vec3 w0 = st->prev_unbiased_gyro_eye;
		const struct xrt_vec3 w1 = gyro_eye;
		const double cx = (double)w0.y * (double)w1.z - (double)w0.z * (double)w1.y;
		const double cy = (double)w0.z * (double)w1.x - (double)w0.x * (double)w1.z;
		const double cz = (double)w0.x * (double)w1.y - (double)w0.y * (double)w1.x;
		const double half_dt = 0.5 * dt;
		const double coning_k = (dt * dt) / 12.0;
		const double rx = ((double)w0.x + (double)w1.x) * half_dt + cx * coning_k;
		const double ry = ((double)w0.y + (double)w1.y) * half_dt + cy * coning_k;
		const double rz = ((double)w0.z + (double)w1.z) * half_dt + cz * coning_k;

		const double angle2 = rx * rx + ry * ry + rz * rz;
		const double angle = sqrt(angle2);
		const double half_a = 0.5 * angle;
		const double k_sin = (angle > 1e-6) ? (sin(half_a) / angle) : (0.5 - angle2 / 48.0);
		const double dqx = rx * k_sin;
		const double dqy = ry * k_sin;
		const double dqz = rz * k_sin;
		const double dqw = cos(half_a);

		const double qx = st->strapdown_rot_xyzw[0];
		const double qy = st->strapdown_rot_xyzw[1];
		const double qz = st->strapdown_rot_xyzw[2];
		const double qw = st->strapdown_rot_xyzw[3];

		// Right-multiply `world_T_body` by body-space rotation `dq`:
		double nx = qw * dqx + qx * dqw + qy * dqz - qz * dqy;
		double ny = qw * dqy - qx * dqz + qy * dqw + qz * dqx;
		double nz = qw * dqz + qx * dqy - qy * dqx + qz * dqw;
		double nw = qw * dqw - qx * dqx - qy * dqy - qz * dqz;
		double nlen = sqrt(nx * nx + ny * ny + nz * nz + nw * nw);
		if (nlen > 1e-12) {
			double inv = 1.0 / nlen;
			st->strapdown_rot_xyzw[0] = nx * inv;
			st->strapdown_rot_xyzw[1] = ny * inv;
			st->strapdown_rot_xyzw[2] = nz * inv;
			st->strapdown_rot_xyzw[3] = nw * inv;
		}
		st->prev_unbiased_gyro_eye = gyro_eye;
	}

	// 4b. Strict quasi-static horizon-only gravity tilt leveling:
	//     Applies ZERO accelerometer torque during any head movement (eliminating centripetal/tangential
	//     turnaround false-gravity latches and stale-axis yaw coupling during fast whip-pans), and gently
	//     levels pure pitch/roll (`corr_axis.y == 0`) only after >= 250 ms of true quasi-static posture.
	float gyro_len = m_vec3_len(gyro_eye);
	if (dt > 0.0 && dt <= 0.020 && gyro_len < 0.08f && fabsf(accel_len - 9.80665f) < 0.35f &&
	    accel_len > 1.0f) {
		st->quasi_static_dur_ns += (uint64_t)(dt * 1e9);
		if (st->quasi_static_dur_ns >= UINT64_C(250000000)) {
			const double inv_a = 1.0 / (double)accel_len;
			const double abx = (double)accel_eye.x * inv_a;
			const double aby = (double)accel_eye.y * inv_a;
			const double abz = (double)accel_eye.z * inv_a;

			const double qx = st->strapdown_rot_xyzw[0];
			const double qy = st->strapdown_rot_xyzw[1];
			const double qz = st->strapdown_rot_xyzw[2];
			const double qw = st->strapdown_rot_xyzw[3];

			// Rotate normalized body accel into world space: a_w = q * a_b * conj(q)
			const double tx = 2.0 * (qy * abz - qz * aby);
			const double ty = 2.0 * (qz * abx - qx * abz);
			const double tz = 2.0 * (qx * aby - qy * abx);
			const double awx = abx + qw * tx + (qy * tz - qz * ty);
			const double awy = aby + qw * ty + (qz * tx - qx * tz);
			const double awz = abz + qw * tz + (qx * ty - qy * tx);

			// Shortest-arc horizontal axis `a_w x +Y = (-awz, 0, awx)` (strictly zero +Y yaw component!)
			const double horiz_len = sqrt(awx * awx + awz * awz);
			if (horiz_len > 1e-6) {
				const double tilt_err = atan2(horiz_len, awy);
				double step = tilt_err * fmin(1.0, 1.8 * dt);
				if (step > 0.35 * dt) {
					step = 0.35 * dt;
				}
				const double half_s = 0.5 * step;
				const double s_sin = sin(half_s) / horiz_len;
				const double cqx = -awz * s_sin;
				const double cqz = awx * s_sin;
				const double cqw = cos(half_s);

				// Left-multiply `q_new = q_corr * q` (with cqy == 0):
				double nx = cqw * qx + cqx * qw - cqz * qy;
				double ny = cqw * qy - cqx * qz + cqz * qx;
				double nz = cqw * qz + cqx * qy + cqz * qw;
				double nw = cqw * qw - cqx * qx - cqz * qz;
				double nlen = sqrt(nx * nx + ny * ny + nz * nz + nw * nw);
				if (nlen > 1e-12) {
					double inv = 1.0 / nlen;
					st->strapdown_rot_xyzw[0] = nx * inv;
					st->strapdown_rot_xyzw[1] = ny * inv;
					st->strapdown_rot_xyzw[2] = nz * inv;
					st->strapdown_rot_xyzw[3] = nw * inv;
				}
			}
		}
	} else {
		st->quasi_static_dur_ns = 0;
	}

	st->fusion.rot.x = (float)st->strapdown_rot_xyzw[0];
	st->fusion.rot.y = (float)st->strapdown_rot_xyzw[1];
	st->fusion.rot.z = (float)st->strapdown_rot_xyzw[2];
	st->fusion.rot.w = (float)st->strapdown_rot_xyzw[3];
	math_quat_normalize(&st->fusion.rot);

	// Light ~1.8ms EMA low-pass filter ONLY on the forward-prediction angular velocity derivative
	// (eliminates high-frequency MEMS white noise during 25ms motion-to-photon prediction while keeping
	// full unfiltered 2nd-order strapdown gyro integration above).
	const float k_gyro_pred_alpha = from_usb ? 0.35f : 0.45f;
	if (!st->gyro_filter_seeded) {
		st->smoothed_gyro_rad_s = gyro_eye;
		st->gyro_filter_seeded = true;
	} else {
		st->smoothed_gyro_rad_s.x += k_gyro_pred_alpha * (gyro_eye.x - st->smoothed_gyro_rad_s.x);
		st->smoothed_gyro_rad_s.y += k_gyro_pred_alpha * (gyro_eye.y - st->smoothed_gyro_rad_s.y);
		st->smoothed_gyro_rad_s.z += k_gyro_pred_alpha * (gyro_eye.z - st->smoothed_gyro_rad_s.z);
	}

	st->last_gyro_rad_s = gyro_eye;
	st->last_accel_m_s2 = accel_eye;
	st->last_temp_c = temp_c;
	if (from_usb) {
		st->usb_imu_samples++;
		if (host_sync_ts_ns > 0 && now_lsr_ns >= host_sync_ts_ns) {
			st->last_usb_wire_latency_ms = (double)(now_lsr_ns - host_sync_ts_ns) / 1e6;
		}
	} else {
		st->grpc_imu_samples++;
	}

	// Auto-center initial horizontal yaw after first 30 samples, and 350ms after putting glasses on.
	uint64_t total_samples = st->usb_imu_samples + st->grpc_imu_samples;
	if (!st->has_initial_yaw && total_samples >= 30) {
		st->yaw_offset = compute_inverse_yaw(&st->fusion.rot);
		st->has_initial_yaw = true;
	}
	if (st->pending_wear_recenter_ns != 0 && now_host_ns >= st->pending_wear_recenter_ns) {
		st->yaw_offset = compute_inverse_yaw(&st->fusion.rot);
		st->slam_recenter_pending = true;
		st->pending_wear_recenter_ns = 0;
		U_LOG_IFL_I(st->log_level, "XREAL Aura: glasses worn & settled -> auto-recentered forward yaw / 6DoF origin");
	}

	// 5. Check if Home button has been held >= 600 ms to trigger 3DoF yaw / 6DoF origin recenter,
	//    or >= 10 s to trigger emergency Monado window teardown & host app exit.
	bool trigger_emergency_exit = false;
	if (st->buttons[AURA_BTN_HOME] && st->home_press_start_ns > 0) {
		if (!st->home_recenter_latch &&
		    now_host_ns >= st->home_press_start_ns + AURA_HOME_RECENTER_HOLD_NS) {
			st->yaw_offset = compute_inverse_yaw(&st->fusion.rot);
			st->slam_recenter_pending = true;
			st->home_recenter_latch = true;
			U_LOG_IFL_I(st->log_level, "XREAL Aura: Home held 600ms -> recentered forward yaw / 6DoF origin");
		}
		if (!st->home_emergency_exit_latch &&
		    now_host_ns >= st->home_press_start_ns + AURA_HOME_EMERGENCY_EXIT_HOLD_NS) {
			st->home_emergency_exit_latch = true;
			trigger_emergency_exit = true;
		}
	}

	struct xrt_quat oriented = XRT_QUAT_IDENTITY;
	math_quat_rotate(&st->yaw_offset, &st->fusion.rot, &oriented);
	math_quat_normalize(&oriented);

	// Track latest unpredicted IMU-integrated head pose & X1-synced session-zeroed LSR timestamp for RemoteLsrPoseData.
	uint64_t lsr_ts_ns = aura_shared_to_lsr_clock_ns(st, host_ts_ns);
	if (from_usb && host_sync_ts_ns > 0 &&
	    llabs((int64_t)now_lsr_ns - (int64_t)host_sync_ts_ns) < INT64_C(5000000000)) {
		lsr_ts_ns = host_sync_ts_ns;
	}
	st->latest_imu_orientation = oriented;
	st->latest_imu_host_ts_ns = host_ts_ns;
	st->latest_imu_lsr_ts_ns = lsr_ts_ns;
	st->has_latest_imu_pose = true;

	// Prepare factory-calibrated IMU_0 sample for Basalt 6DoF SLAM in the exact same host_minus_glasses_ns domain
	// as `aura_shared_push_stereo_frame` (`0xDEADBEAF` exposure timestamps).
	struct xrt_imu_sink *slam_imu_sink = NULL;
	struct xrt_imu_sample slam_imu_sample = {0};
	if (!st->shutting_down && st->clock_offset_valid && st->tracking_sinks_ready &&
	    st->tracking_sinks.imus[0] != NULL && glasses_ts_ns > 0) {
		int64_t mapped_slam_ns = (int64_t)glasses_ts_ns + st->host_minus_glasses_ns;
		if (mapped_slam_ns > 0 && (uint64_t)mapped_slam_ns > st->last_slam_imu_ts_ns) {
			st->last_slam_imu_ts_ns = (uint64_t)mapped_slam_ns;
			slam_imu_sink = st->tracking_sinks.imus[0];
			slam_imu_sample.timestamp_ns = mapped_slam_ns;
			slam_imu_sample.accel_m_s2.x = (double)accel_imu.x;
			slam_imu_sample.accel_m_s2.y = (double)accel_imu.y;
			slam_imu_sample.accel_m_s2.z = (double)accel_imu.z;
			slam_imu_sample.gyro_rad_secs.x = (double)gyro_imu.x;
			slam_imu_sample.gyro_rad_secs.y = (double)gyro_imu.y;
			slam_imu_sample.gyro_rad_secs.z = (double)gyro_imu.z;
		}
	}

	struct xrt_space_relation rel = XRT_SPACE_RELATION_ZERO;
	rel.relation_flags = (enum xrt_space_relation_flags)(XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
	                                                     XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
	                                                     XRT_SPACE_RELATION_POSITION_VALID_BIT |
	                                                     XRT_SPACE_RELATION_ANGULAR_VELOCITY_VALID_BIT);
	rel.pose.orientation = oriented;
	math_quat_rotate_derivative(&oriented, &st->smoothed_gyro_rad_s, &rel.angular_velocity);

	os_mutex_unlock(&st->mutex);

	if (slam_imu_sink != NULL) {
		xrt_sink_push_imu(slam_imu_sink, &slam_imu_sample);
	}

#if defined(XRT_OS_OSX)
	if (trigger_emergency_exit) {
		aura_emergency_teardown_and_exit_macos(st, "imu-loop");
	}
#else
	(void)trigger_emergency_exit;
#endif

	m_relation_history_push(st->relation_hist, &rel, host_ts_ns);
}

void
aura_shared_recenter_yaw(struct aura_shared_state *st)
{
	os_mutex_lock(&st->mutex);
	st->yaw_offset = compute_inverse_yaw(&st->fusion.rot);
	st->has_initial_yaw = true;
	st->slam_recenter_pending = true;
	if (st->has_latest_imu_pose) {
		math_quat_rotate(&st->yaw_offset, &st->fusion.rot, &st->latest_imu_orientation);
		math_quat_normalize(&st->latest_imu_orientation);
	}
	os_mutex_unlock(&st->mutex);
}

static bool
vec3_is_finite_bounded(const struct xrt_vec3 *v, float max_abs)
{
	return isfinite(v->x) && isfinite(v->y) && isfinite(v->z) && fabsf(v->x) <= max_abs &&
	       fabsf(v->y) <= max_abs && fabsf(v->z) <= max_abs;
}

/*!
 * Query Basalt 6DoF SLAM at `at_timestamp_ns` (host monotonic ns) and transform
 * from Basalt Z-up `IMU_0` into OpenXR Y-up `DISPLAY` (`THIRD_EYE` + recenter offset).
 * Returns `false` if SLAM is disabled or has not yet converged on its initial VIO state.
 */
static bool
aura_shared_query_slam_display(struct aura_shared_state *st,
                               int64_t at_timestamp_ns,
                               struct xrt_space_relation *out_relation)
{
#ifdef XRT_FEATURE_SLAM
	if (st == NULL || !st->slam_active || st->slam == NULL) {
		return false;
	}

	struct xrt_space_relation slam_rel = XRT_SPACE_RELATION_ZERO;
	os_mutex_lock(&st->slam_query_mutex);
	if (st->slam != NULL && !st->shutting_down) {
		xrt_tracked_slam_get_tracked_pose(st->slam, at_timestamp_ns, &slam_rel);
	}
	os_mutex_unlock(&st->slam_query_mutex);

	const enum xrt_space_relation_flags needed =
	    (enum xrt_space_relation_flags)(XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
	                                    XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
	                                    XRT_SPACE_RELATION_POSITION_VALID_BIT |
	                                    XRT_SPACE_RELATION_POSITION_TRACKED_BIT);
	if ((slam_rel.relation_flags & needed) != needed) {
		return false;
	}
	if (!math_quat_validate_within_1_percent(&slam_rel.pose.orientation) ||
	    !vec3_is_finite_bounded(&slam_rel.pose.position, 500.0f)) {
		return false;
	}
	math_quat_normalize(&slam_rel.pose.orientation);

	// 1. Transform IMU_0 in Basalt Z-up World -> DISPLAY in OpenXR Y-up World (prior to recentering):
	struct xrt_space_relation raw_disp_rel = XRT_SPACE_RELATION_ZERO;
	struct xrt_relation_chain xrc_raw = {0};
	m_relation_chain_push_pose(&xrc_raw, &st->slam_imu0_from_display);
	m_relation_chain_push_relation(&xrc_raw, &slam_rel);
	m_relation_chain_push_pose(&xrc_raw, &k_oxr_from_basalt_world);
	m_relation_chain_resolve(&xrc_raw, &raw_disp_rel);

	// 2. Seed initial 6DoF origin + horizontal yaw (or apply user recenter) while keeping gravity level.
	struct xrt_pose recenter = XRT_POSE_IDENTITY;
	bool newly_tracked = false;
	os_mutex_lock(&st->mutex);
	if (!st->slam_origin_seeded || st->slam_recenter_pending) {
		struct xrt_quat inv_yaw = compute_inverse_yaw(&raw_disp_rel.pose.orientation);
		struct xrt_vec3 rot_pos = XRT_VEC3_ZERO;
		math_quat_rotate_vec3(&inv_yaw, &raw_disp_rel.pose.position, &rot_pos);
		st->slam_recenter_offset.orientation = inv_yaw;
		st->slam_recenter_offset.position.x = -rot_pos.x;
		st->slam_recenter_offset.position.y = -rot_pos.y;
		st->slam_recenter_offset.position.z = -rot_pos.z;
		if (!st->slam_origin_seeded) {
			st->slam_origin_seeded = true;
			newly_tracked = true;
		}
		st->slam_recenter_pending = false;
	}
	st->slam_tracked = true;
	recenter = st->slam_recenter_offset;
	os_mutex_unlock(&st->mutex);

	if (newly_tracked) {
		U_LOG_IFL_I(st->log_level,
		            "XREAL Aura: Basalt 6DoF Visual-Inertial SLAM CONVERGED -> 6DoF pose & X1 LSR active!");
	}

	struct xrt_space_relation final_rel = XRT_SPACE_RELATION_ZERO;
	struct xrt_relation_chain xrc_final = {0};
	m_relation_chain_push_relation(&xrc_final, &raw_disp_rel);
	m_relation_chain_push_pose(&xrc_final, &recenter);
	m_relation_chain_resolve(&xrc_final, &final_rel);
	math_quat_normalize(&final_rel.pose.orientation);

	*out_relation = final_rel;
	return true;
#else
	(void)st;
	(void)at_timestamp_ns;
	(void)out_relation;
	return false;
#endif
}

static uint32_t
read_meta_le32(const uint8_t *p)
{
	uint32_t v = 0;
	memcpy(&v, p, 4);
	return v;
}

static uint64_t
read_meta_le64(const uint8_t *p)
{
	uint64_t v = 0;
	memcpy(&v, p, 8);
	return v;
}

void
aura_shared_push_stereo_frame(struct aura_shared_state *st, const uint8_t *uvc_frame_640x1026)
{
	if (st == NULL || uvc_frame_640x1026 == NULL) {
		return;
	}

	const size_t plane_bytes = (size_t)AURA_CAM_WIDTH * (size_t)AURA_CAM_HEIGHT;
	const uint8_t *meta = uvc_frame_640x1026 + plane_bytes * 2;

	// X1 `camera_timestamp.ko` hardware shutter latch in row 1024 (`0xDEADBEAF`).
	size_t moff = 0;
	if (read_meta_le32(meta + 0) == 0xDEADBEAFu) {
		moff = 0;
	} else if (read_meta_le32(meta + 4) == 0xDEADBEAFu) {
		moff = 4;
	} else {
		os_mutex_lock(&st->mutex);
		st->uvc_bad_frames++;
		os_mutex_unlock(&st->mutex);
		return;
	}

	uint32_t frame_cnt = read_meta_le32(meta + moff + 4);
	uint64_t exp_ts_ns = read_meta_le64(meta + moff + 20);
	uint64_t exp_dur_ns = read_meta_le64(meta + moff + 28);
	if (exp_ts_ns == 0) {
		return;
	}

	// `exp_ts_ns` is `BEGINNING_OF_EXPOSURE` in `glasses_ts_ns` clock; add half exposure duration
	// (fallback to factory `camera_timestamp_alignment_nanoseconds = 1,900,000 ns`).
	uint64_t align_ns =
	    (exp_dur_ns > 0 && exp_dur_ns <= UINT64_C(33333333)) ? (exp_dur_ns / 2) : UINT64_C(1900000);
	uint64_t cam_glasses_ts_ns = exp_ts_ns + align_ns;

	struct xrt_frame_sink *cam0_sink = NULL;
	struct xrt_frame_sink *cam1_sink = NULL;
	uint64_t cam_host_ts_ns = 0;

	os_mutex_lock(&st->mutex);
	st->uvc_stereo_frames++;
	st->last_uvc_exposure_ns = exp_dur_ns;
	st->last_uvc_frame_counter = frame_cnt;
	if (!st->shutting_down && st->clock_offset_valid && st->tracking_sinks_ready) {
		int64_t mapped = (int64_t)cam_glasses_ts_ns + st->host_minus_glasses_ns;
		if (mapped > 0 && (uint64_t)mapped > st->last_slam_cam_ts_ns) {
			cam_host_ts_ns = (uint64_t)mapped;
			st->last_slam_cam_ts_ns = cam_host_ts_ns;
			cam0_sink = st->tracking_sinks.cams[0];
			cam1_sink = st->tracking_sinks.cams[1];
		}
	}
	os_mutex_unlock(&st->mutex);

	if (cam0_sink == NULL || cam1_sink == NULL || cam_host_ts_ns == 0) {
		return;
	}

	struct xrt_frame *f0 = NULL;
	struct xrt_frame *f1 = NULL;
	u_frame_create_one_off(XRT_FORMAT_L8, AURA_CAM_WIDTH, AURA_CAM_HEIGHT, &f0);
	u_frame_create_one_off(XRT_FORMAT_L8, AURA_CAM_WIDTH, AURA_CAM_HEIGHT, &f1);
	if (f0 == NULL || f1 == NULL) {
		xrt_frame_reference(&f0, NULL);
		xrt_frame_reference(&f1, NULL);
		return;
	}

	memcpy(f0->data, uvc_frame_640x1026, plane_bytes);
	memcpy(f1->data, uvc_frame_640x1026 + plane_bytes, plane_bytes);
	f0->timestamp = cam_host_ts_ns;
	f1->timestamp = cam_host_ts_ns;
	f0->source_timestamp = cam_glasses_ts_ns;
	f1->source_timestamp = cam_glasses_ts_ns;
	f0->source_sequence = frame_cnt;
	f1->source_sequence = frame_cnt;

	// Basalt VIT enforces strict cam0 -> cam1 push order with identical timestamps.
	xrt_sink_push_frame(cam0_sink, f0);
	xrt_sink_push_frame(cam1_sink, f1);

	xrt_frame_reference(&f0, NULL);
	xrt_frame_reference(&f1, NULL);
}

void
aura_shared_setup_slam_and_hand_tracking(struct aura_shared_state *st,
                                         struct xrt_frame_context *xfctx,
                                         struct xrt_device *hmd,
                                         struct xrt_device **out_ht_device)
{
	if (out_ht_device != NULL) {
		*out_ht_device = NULL;
	}
	if (st == NULL || hmd == NULL || (!st->slam_wanted && !st->hand_tracking_wanted)) {
		return;
	}

	if (xfctx == NULL) {
		xfctx = &st->own_xfctx;
		st->own_xfctx_active = true;
	}

	/*
	 * Verified factory stereo fisheye calibration from `openpx_runtime_records` &
	 * `glasses_calibration_device_profile.textproto`:
	 *   cam0 = `trackingC` (Left, top 640x512), cam1 = `trackingD` (Right, bottom 640x512).
	 *   OpenPX `IMU_0_t_CAMERA_tracking{C,D}` stores translation `p` in `IMU_0` meters and
	 *   orientation `q` in JPL (`Hamilton q_imu_cam = (-qx, -qy, -qz, qw)`).
	 */
	const double fx0 = 238.72111511230469;
	const double fy0 = 238.69480895996094;
	const double cx0 = 326.76925659179688 + fx0 * 0.0013584927655756474;
	const double cy0 = 253.16748046875 + fy0 * 0.0029332190752029419;
	const double kb0[4] = {-0.00045283, +0.00796613, -0.00834916, +0.00129955};
	const float rd_max0 = 1.4497478f;

	const double fx1 = 237.59829711914062;
	const double fy1 = 237.77188110351562;
	const double cx1 = 311.32843017578125 + fx1 * (-0.00090400263434275985);
	const double cy1 = 261.78457641601562 + fy1 * 0.0014266053913161159;
	const double kb1[4] = {+0.01001440, -0.00900410, +0.00138913, -0.00052878};
	const float rd_max1 = 1.3952398f;

	struct xrt_pose P_imu_c0 = {
	    .orientation = {.x = -0.99989544f, .y = -0.01273086f, .z = +0.00228055f, .w = +0.00646761f},
	    .position = {-0.00786451f, +0.00292922f, -0.00235690f},
	};
	struct xrt_pose P_imu_c1 = {
	    .orientation = {.x = -0.99610518f, .y = -0.00671478f, .z = -0.08757431f, .w = +0.00775432f},
	    .position = {+0.12819241f, +0.00543593f, +0.00866463f},
	};
	math_quat_normalize(&P_imu_c0.orientation);
	math_quat_normalize(&P_imu_c1.orientation);

	// OpenCV stereo extrinsics `P_c1_c0` (`cam0_cv` -> `cam1_cv`, `t.x ≈ -0.136 m`):
	struct xrt_pose P_c1_imu = XRT_POSE_IDENTITY;
	struct xrt_pose P_c1_c0 = XRT_POSE_IDENTITY;
	math_pose_invert(&P_imu_c1, &P_c1_imu);
	math_pose_transform(&P_c1_imu, &P_imu_c0, &P_c1_c0);
	math_quat_normalize(&P_c1_c0.orientation);
	struct xrt_matrix_3x3 R_c1_c0 = {0};
	math_matrix_3x3_from_quat(&P_c1_c0.orientation, &R_c1_c0);

	struct t_stereo_camera_calibration *stereo_calib = NULL;
	t_stereo_camera_calibration_alloc(&stereo_calib, T_DISTORTION_FISHEYE_KB4);
	stereo_calib->view[0].image_size_pixels.w = AURA_CAM_WIDTH;
	stereo_calib->view[0].image_size_pixels.h = AURA_CAM_HEIGHT;
	t_camera_calibration_fill_intrinsics(&stereo_calib->view[0], fx0, fy0, cx0, cy0);
	stereo_calib->view[0].kb4.k1 = kb0[0];
	stereo_calib->view[0].kb4.k2 = kb0[1];
	stereo_calib->view[0].kb4.k3 = kb0[2];
	stereo_calib->view[0].kb4.k4 = kb0[3];

	stereo_calib->view[1].image_size_pixels.w = AURA_CAM_WIDTH;
	stereo_calib->view[1].image_size_pixels.h = AURA_CAM_HEIGHT;
	t_camera_calibration_fill_intrinsics(&stereo_calib->view[1], fx1, fy1, cx1, cy1);
	stereo_calib->view[1].kb4.k1 = kb1[0];
	stereo_calib->view[1].kb4.k2 = kb1[1];
	stereo_calib->view[1].kb4.k3 = kb1[2];
	stereo_calib->view[1].kb4.k4 = kb1[3];

	stereo_calib->camera_translation[0] = (double)P_c1_c0.position.x;
	stereo_calib->camera_translation[1] = (double)P_c1_c0.position.y;
	stereo_calib->camera_translation[2] = (double)P_c1_c0.position.z;
	for (int r = 0; r < 3; r++) {
		for (int c = 0; c < 3; c++) {
			stereo_calib->camera_rotation[r][c] = (double)R_c1_c0.v[r * 3 + c];
		}
	}

	struct xrt_slam_sinks *slam_sinks = NULL;

#ifdef XRT_FEATURE_SLAM
	if (st->slam_wanted) {
		struct t_slam_calibration slam_calib = {0};
		slam_calib.cam_count = 2;
		// EP 0x87 and gRPC deliver factory-decimated ICM-45686 samples at 500 Hz (2.0 ms period).
		slam_calib.imu.frequency = 500.0;
		slam_calib.imu.base.accel.transform[0][0] = 1.0;
		slam_calib.imu.base.accel.transform[1][1] = 1.0;
		slam_calib.imu.base.accel.transform[2][2] = 1.0;
		slam_calib.imu.base.gyro.transform[0][0] = 1.0;
		slam_calib.imu.base.gyro.transform[1][1] = 1.0;
		slam_calib.imu.base.gyro.transform[2][2] = 1.0;
		for (int k = 0; k < 3; k++) {
			// Continuous-time noise densities (scaled by 2x over bench floor for optical/mount tolerance).
			slam_calib.imu.base.accel.noise_std[k] = 0.00244;
			slam_calib.imu.base.accel.bias_std[k] = 0.00281;
			slam_calib.imu.base.gyro.noise_std[k] = 0.00019;
			slam_calib.imu.base.gyro.bias_std[k] = 0.000033;
		}

		slam_calib.cams[0].base = stereo_calib->view[0];
		math_matrix_4x4_isometry_from_pose(&P_imu_c0, &slam_calib.cams[0].T_imu_cam);
		slam_calib.cams[0].frequency = 30.0;

		slam_calib.cams[1].base = stereo_calib->view[1];
		math_matrix_4x4_isometry_from_pose(&P_imu_c1, &slam_calib.cams[1].T_imu_cam);
		slam_calib.cams[1].frequency = 30.0;

		struct t_slam_tracker_config cfg = {0};
		t_slam_fill_default_config(&cfg);
		cfg.cam_count = 2;
		cfg.slam_calib = &slam_calib;
		cfg.submit_from_start = true;

		if (t_slam_create(xfctx, &cfg, &st->slam, &slam_sinks) == 0 && st->slam != NULL && slam_sinks != NULL) {
			if (t_slam_start(st->slam) == 0) {
				st->slam_active = true;
				U_LOG_IFL_I(st->log_level,
				            "XREAL Aura: Basalt 6DoF Visual-Inertial SLAM started (2x 640x512 KB4 + 2 kHz ICM-45686)!");
			} else {
				U_LOG_IFL_W(st->log_level, "XREAL Aura: t_slam_start failed; continuing in 3DoF mode");
				st->slam = NULL;
				slam_sinks = NULL;
			}
		} else {
			U_LOG_IFL_W(st->log_level,
			            "XREAL Aura: unable to initialize Basalt VIT SLAM (check ~/.local/lib/libbasalt.dylib); "
			            "continuing in 3DoF mode");
			st->slam = NULL;
			slam_sinks = NULL;
		}
	}
#endif

	struct xrt_slam_sinks *hand_sinks = NULL;
#ifdef XRT_BUILD_DRIVER_HANDTRACKING
	if (st->hand_tracking_wanted) {
		struct t_camera_extra_info extra = {0};
		const float cx_arr[2] = {(float)cx0, (float)cx1};
		const float cy_arr[2] = {(float)cy0, (float)cy1};
		const float fx_arr[2] = {(float)fx0, (float)fx1};
		const float rd_arr[2] = {rd_max0, rd_max1};
		for (int i = 0; i < 2; i++) {
			extra.views[i].camera_orientation = CAMERA_ORIENTATION_0;
			extra.views[i].boundary_type = HT_IMAGE_BOUNDARY_CIRCLE;
			extra.views[i].boundary.circle.normalized_center = (struct xrt_vec2){
			    cx_arr[i] / (float)AURA_CAM_WIDTH,
			    cy_arr[i] / (float)AURA_CAM_HEIGHT,
			};
			extra.views[i].boundary.circle.normalized_radius = (fx_arr[i] * rd_arr[i]) / (float)AURA_CAM_WIDTH;
		}

		struct t_hand_tracking_create_info ht_info = {
		    .cams_info = extra,
		    .masks_sink = (slam_sinks != NULL) ? slam_sinks->masks[0] : NULL,
		};

		struct xrt_device *raw_ht = NULL;
		if (ht_device_create(xfctx, stereo_calib, ht_info, &hand_sinks, &raw_ht) == 0 && raw_ht != NULL &&
		    hand_sinks != NULL) {
			/*
			 * Mercury outputs hand poses in `cam0_oxr` (`+X right, +Y up, -Z forward`).
			 * `multi_create_tracking_override` inverts `offset` into `offset_inv = P_disp_cam0_oxr`, so
			 * `offset` must be `P_cam0_oxr_disp = (P_disp_imu * P_imu_c0_cv * R_x(180))^-1`.
			 */
			struct xrt_pose Rx180 = {
			    .orientation = {.x = 1.0f, .y = 0.0f, .z = 0.0f, .w = 0.0f},
			    .position = {0.0f, 0.0f, 0.0f},
			};
			struct xrt_pose P_imu_c0_oxr = XRT_POSE_IDENTITY;
			math_pose_transform(&P_imu_c0, &Rx180, &P_imu_c0_oxr);

			struct xrt_pose P_disp_imu = XRT_POSE_IDENTITY;
			math_pose_invert(&st->slam_imu0_from_display, &P_disp_imu);

			struct xrt_pose P_disp_c0_oxr = XRT_POSE_IDENTITY;
			math_pose_transform(&P_disp_imu, &P_imu_c0_oxr, &P_disp_c0_oxr);

			struct xrt_pose P_c0_oxr_disp = XRT_POSE_IDENTITY;
			math_pose_invert(&P_disp_c0_oxr, &P_c0_oxr_disp);
			math_quat_normalize(&P_c0_oxr_disp.orientation);

			struct xrt_device *attached_ht = multi_create_tracking_override(
			    XRT_TRACKING_OVERRIDE_ATTACHED, raw_ht, hmd, XRT_INPUT_GENERIC_HEAD_POSE, &P_c0_oxr_disp);
			if (attached_ht != NULL) {
				st->hand_tracking_active = true;
				if (out_ht_device != NULL) {
					*out_ht_device = attached_ht;
				}
				U_LOG_IFL_I(st->log_level,
				            "XREAL Aura: Mercury stereo fisheye optical hand tracking started (XR_EXT_hand_tracking)!");
			} else {
				xrt_device_destroy(&raw_ht);
				hand_sinks = NULL;
			}
		} else {
			U_LOG_IFL_W(st->log_level,
			            "XREAL Aura: unable to initialize Mercury hand tracking (check ~/.local/share/monado/hand-tracking-models)");
			hand_sinks = NULL;
		}
	}
#endif

	t_stereo_camera_calibration_reference(&stereo_calib, NULL);

	struct xrt_slam_sinks entry = {0};
	if (slam_sinks != NULL && hand_sinks != NULL) {
		struct xrt_frame_sink *split0 = NULL;
		struct xrt_frame_sink *split1 = NULL;
		u_sink_split_create(xfctx, slam_sinks->cams[0], hand_sinks->cams[0], &split0);
		u_sink_split_create(xfctx, slam_sinks->cams[1], hand_sinks->cams[1], &split1);
		entry = *slam_sinks;
		entry.cams[0] = split0;
		entry.cams[1] = split1;
	} else if (slam_sinks != NULL) {
		entry = *slam_sinks;
	} else if (hand_sinks != NULL) {
		entry = *hand_sinks;
	}

	if (entry.cams[0] != NULL && entry.cams[1] != NULL) {
		os_mutex_lock(&st->mutex);
		st->tracking_sinks = entry;
		st->tracking_sinks_ready = true;
		os_mutex_unlock(&st->mutex);
	}
}

static uint32_t
aura_legacy_crc32c(const uint8_t *data, size_t len)
{
	// X1 Flinger `legacy_crc`: Castagnoli polynomial 0x82f63b78, initial value 0, no final XOR.
	uint32_t crc = 0;
	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (int b = 0; b < 8; b++) {
			crc = (crc & 1u) ? ((crc >> 1) ^ 0x82f63b78u) : (crc >> 1);
		}
	}
	return crc;
}

static inline void
put_f32_le(uint8_t *dst, float v)
{
	memcpy(dst, &v, sizeof(float));
}

static inline void
put_f64_le(uint8_t *dst, double v)
{
	memcpy(dst, &v, sizeof(double));
}

static inline void
put_u32_le(uint8_t *dst, uint32_t v)
{
	memcpy(dst, &v, sizeof(uint32_t));
}

static inline void
put_u64_le(uint8_t *dst, uint64_t v)
{
	memcpy(dst, &v, sizeof(uint64_t));
}

void
aura_shared_encode_lsr_pixels(struct aura_shared_state *st,
                              const struct xrt_pose *render_head_pose,
                              const struct xrt_fov fovs[2],
                              int64_t predicted_display_time_ns,
                              uint32_t out_pixels[1280])
{
	struct xrt_quat q_render = render_head_pose ? render_head_pose->orientation : (struct xrt_quat)XRT_QUAT_IDENTITY;
	if (math_quat_dot(&q_render, &q_render) > 0.0f) {
		math_quat_normalize(&q_render);
	} else {
		q_render = (struct xrt_quat)XRT_QUAT_IDENTITY;
	}
	struct xrt_vec3 p_render = render_head_pose ? render_head_pose->position : (struct xrt_vec3)XRT_VEC3_ZERO;

	struct xrt_quat q_base = q_render;
	struct xrt_vec3 p_base = p_render;
	struct xrt_vec3 v_base = XRT_VEC3_ZERO;
	uint64_t base_host_ts_ns = 0;
	uint64_t base_ts_ns = 0;
	bool ready_for_lsr = false;
	struct aura_grpc_client *notify_grpc = NULL;

	os_mutex_lock(&st->mutex);
	if (st->usb_timesync_converged && st->has_latest_imu_pose && st->latest_imu_lsr_ts_ns > 0 &&
	    st->has_initial_yaw) {
		q_base = st->latest_imu_orientation;
		base_host_ts_ns = st->latest_imu_host_ts_ns;
		base_ts_ns = st->latest_imu_lsr_ts_ns;
		// Guarantee strictly increasing timestamp_ns (dt >= 1 ms > 0) so NRPerception's tracking
		// filter never divides by dt == 0 if two VBlanks ever sample the same IMU packet.
		if (base_ts_ns <= st->last_encoded_lsr_ts_ns) {
			base_ts_ns = st->last_encoded_lsr_ts_ns + UINT64_C(1000000);
		}
		st->last_encoded_lsr_ts_ns = base_ts_ns;
		ready_for_lsr = true;
		st->lsr_valid_frames_encoded++;
		if (st->lsr_valid_frames_encoded == 2) {
			notify_grpc = st->grpc;
		}
	}
	os_mutex_unlock(&st->mutex);

	if (ready_for_lsr && base_host_ts_ns > 0 && st->slam_active) {
		struct xrt_space_relation base_slam_rel = XRT_SPACE_RELATION_ZERO;
		if (aura_shared_query_slam_display(st, (int64_t)base_host_ts_ns, &base_slam_rel)) {
			q_base = base_slam_rel.pose.orientation;
			p_base = base_slam_rel.pose.position;
			if ((base_slam_rel.relation_flags & XRT_SPACE_RELATION_LINEAR_VELOCITY_VALID_BIT) != 0 &&
			    vec3_is_finite_bounded(&base_slam_rel.linear_velocity, 50.0f)) {
				v_base = base_slam_rel.linear_velocity;
			}
		}
	}

	if (!ready_for_lsr) {
		// Before USB interface 7 time-sync (`NRRgbCameraSetHostTimeOffset`) converges, emit an
		// all-black 1280x1 row (`empty` in X1 Flinger) so NRPerception never sees an unsynced host clock.
		for (size_t i = 0; i < 1280; i++) {
			out_pixels[i] = 0xFF000000u;
		}
		return;
	}

	if (notify_grpc != NULL) {
		aura_grpc_client_notify(notify_grpc);
	}
	if (math_quat_dot(&q_base, &q_base) > 0.0f) {
		math_quat_normalize(&q_base);
	} else {
		q_base = q_render;
	}
	// Keep q_render and q_base in the same quaternion hemisphere so SLERP/delta never flips sign.
	if (math_quat_dot(&q_render, &q_base) < 0.0f) {
		q_base.x = -q_base.x;
		q_base.y = -q_base.y;
		q_base.z = -q_base.z;
		q_base.w = -q_base.w;
	}

	uint64_t disp_ns = (predicted_display_time_ns > 0)
	                       ? aura_shared_to_lsr_clock_ns(st, (uint64_t)predicted_display_time_ns)
	                       : base_ts_ns;
	if (disp_ns < base_ts_ns) {
		disp_ns = base_ts_ns;
	}
	uint32_t mid_illumi_us = (uint32_t)(disp_ns / UINT64_C(1000));

	/*
	 * 160-byte `RemoteLsrPoseData` wire payload (`persist.cpm.frames_lsr_dp_old_format = false`,
	 * `this->0x5f1d5 = 1` -> `use_wxyz = 0` + `legacy_crc` verified against `CPM::CPM` `0x1ec268`,
	 * `CPM::updateRemoteLsrPoseData` `0x1f06dc`, `CPM::printRemoteLsrPoseData` `"(Currently using x,y,z,w)"`,
	 * and `libvulkan_compositor.so` `0xd58650`):
	 *   +0x00: float  render_orientation_xyzw[4]  = {x, y, z, w}  (world_T_view in OpenXR Y-up THIRD_EYE)
	 *   +0x10: float  render_position[3]          = {x, y, z}
	 *   +0x1c: uint32 mid_illumination_us
	 *   +0x20: uint64 timestamp_ns                (X1-synced host monotonic timestamp of q_base)
	 *   +0x28: double base_orientation_xyzw[4]    = {x, y, z, w}  (world_T_view in OpenXR Y-up THIRD_EYE)
	 *   +0x48: float  base_position[3]            = {0, 0, 0}
	 *   +0x54: float  linear_velocity[3]          = {0, 0, 0}
	 *   +0x60: float  accel_bias[3]               = {0, 0, 0}
	 *   +0x6c: float  gyro_bias[3]                = {0, 0, 0}
	 *   +0x78: float  right_eye_fov[4]            = {L, R, U, D} in signed radians (eye 1!)
	 *   +0x88: float  left_eye_fov[4]             = {L, R, U, D} in signed radians (eye 0!)
	 *   +0x98: uint32 debug_flags                 = 0
	 *   +0x9c: uint32 checksum_crc32              = aura_legacy_crc32c(wire, 156)
	 */
	uint8_t wire[160];
	memset(wire, 0, sizeof(wire));

	put_f32_le(wire + 0x00, q_render.x);
	put_f32_le(wire + 0x04, q_render.y);
	put_f32_le(wire + 0x08, q_render.z);
	put_f32_le(wire + 0x0c, q_render.w);

	put_f32_le(wire + 0x10, p_render.x);
	put_f32_le(wire + 0x14, p_render.y);
	put_f32_le(wire + 0x18, p_render.z);

	put_u32_le(wire + 0x1c, mid_illumi_us);
	put_u64_le(wire + 0x20, base_ts_ns);

	put_f64_le(wire + 0x28, (double)q_base.x);
	put_f64_le(wire + 0x30, (double)q_base.y);
	put_f64_le(wire + 0x38, (double)q_base.z);
	put_f64_le(wire + 0x40, (double)q_base.w);

	put_f32_le(wire + 0x48, p_base.x);
	put_f32_le(wire + 0x4c, p_base.y);
	put_f32_le(wire + 0x50, p_base.z);

	put_f32_le(wire + 0x54, v_base.x);
	put_f32_le(wire + 0x58, v_base.y);
	put_f32_le(wire + 0x5c, v_base.z);

	// +0x78 is RIGHT eye (fovs[1]), +0x88 is LEFT eye (fovs[0])!
	put_f32_le(wire + 0x78, fovs[1].angle_left);
	put_f32_le(wire + 0x7c, fovs[1].angle_right);
	put_f32_le(wire + 0x80, fovs[1].angle_up);
	put_f32_le(wire + 0x84, fovs[1].angle_down);

	put_f32_le(wire + 0x88, fovs[0].angle_left);
	put_f32_le(wire + 0x8c, fovs[0].angle_right);
	put_f32_le(wire + 0x90, fovs[0].angle_up);
	put_f32_le(wire + 0x94, fovs[0].angle_down);

	put_u32_le(wire + 0x98, 0u);
	put_u32_le(wire + 0x9c, aura_legacy_crc32c(wire, 156));

	// Expand 160 bytes -> 1280 opaque black/white pixels LSB-first (`bit ? 0xFFFFFFFF : 0xFF000000`).
	for (size_t i = 0; i < 160; i++) {
		uint8_t b = wire[i];
		uint32_t *dst = &out_pixels[i * 8];
		dst[0] = (b & 0x01u) ? 0xFFFFFFFFu : 0xFF000000u;
		dst[1] = (b & 0x02u) ? 0xFFFFFFFFu : 0xFF000000u;
		dst[2] = (b & 0x04u) ? 0xFFFFFFFFu : 0xFF000000u;
		dst[3] = (b & 0x08u) ? 0xFFFFFFFFu : 0xFF000000u;
		dst[4] = (b & 0x10u) ? 0xFFFFFFFFu : 0xFF000000u;
		dst[5] = (b & 0x20u) ? 0xFFFFFFFFu : 0xFF000000u;
		dst[6] = (b & 0x40u) ? 0xFFFFFFFFu : 0xFF000000u;
		dst[7] = (b & 0x80u) ? 0xFFFFFFFFu : 0xFF000000u;
	}
}

void
aura_shared_get_head_pose(struct aura_shared_state *st,
                          int64_t at_timestamp_ns,
                          struct xrt_space_relation *out_relation)
{
	if (st != NULL && st->slam_active) {
		struct xrt_space_relation slam_disp_rel = XRT_SPACE_RELATION_ZERO;
		if (aura_shared_query_slam_display(st, at_timestamp_ns, &slam_disp_rel)) {
			*out_relation = slam_disp_rel;
			return;
		}
	}

	struct xrt_space_relation rel = XRT_SPACE_RELATION_ZERO;
	const enum xrt_space_relation_flags valid_flags =
	    (enum xrt_space_relation_flags)(XRT_SPACE_RELATION_ORIENTATION_VALID_BIT |
	                                    XRT_SPACE_RELATION_ORIENTATION_TRACKED_BIT |
	                                    XRT_SPACE_RELATION_POSITION_VALID_BIT);

	m_relation_history_get(st->relation_hist, at_timestamp_ns, &rel);
	rel.relation_flags = (enum xrt_space_relation_flags)(rel.relation_flags | valid_flags);
	rel.pose.position = (struct xrt_vec3)XRT_VEC3_ZERO; // 3DoF fallback while SLAM initializes or when disabled

	if (math_quat_dot(&rel.pose.orientation, &rel.pose.orientation) > 0.0f) {
		math_quat_normalize(&rel.pose.orientation);
	} else {
		rel.pose.orientation = (struct xrt_quat)XRT_QUAT_IDENTITY;
	}

	*out_relation = rel;
}

void
aura_shared_set_button(struct aura_shared_state *st,
                       enum aura_button_id btn,
                       bool pressed,
                       const char *source_tag)
{
	if (btn < 0 || btn >= AURA_BTN_COUNT) {
		return;
	}
	uint64_t now_ns = os_monotonic_get_ns();
	bool notify_grpc = false;

	os_mutex_lock(&st->mutex);
	bool prev = st->buttons[btn];
	st->buttons[btn] = pressed;
	st->button_timestamps_ns[btn] = now_ns;

	bool trigger_emergency_exit = false;
	if (btn == AURA_BTN_HOME) {
		if (pressed && !prev) {
			st->home_press_start_ns = now_ns;
			st->home_recenter_latch = false;
			st->home_emergency_exit_latch = false;
		} else if (pressed && prev && !st->home_emergency_exit_latch && st->home_press_start_ns > 0 &&
		           now_ns >= st->home_press_start_ns + AURA_HOME_EMERGENCY_EXIT_HOLD_NS) {
			st->home_emergency_exit_latch = true;
			trigger_emergency_exit = true;
		} else if (!pressed) {
			if (prev && !st->home_emergency_exit_latch && st->home_press_start_ns > 0 &&
			    now_ns >= st->home_press_start_ns + AURA_HOME_EMERGENCY_EXIT_HOLD_NS) {
				st->home_emergency_exit_latch = true;
				trigger_emergency_exit = true;
			} else if (prev && !st->home_recenter_latch && st->home_press_start_ns > 0 &&
			           now_ns >= st->home_press_start_ns + AURA_HOME_RECENTER_HOLD_NS) {
				st->yaw_offset = compute_inverse_yaw(&st->fusion.rot);
				st->slam_recenter_pending = true;
				U_LOG_IFL_I(st->log_level, "XREAL Aura: Home long-press -> recentered yaw / 6DoF origin");
			}
			st->home_press_start_ns = 0;
			st->home_recenter_latch = false;
			st->home_emergency_exit_latch = false;
		}
	}

	// Optional hardware dimming/brightness control via temple buttons when AURA_BUTTON_HW_CONTROL=1
	if (st->hw_button_control && pressed && !prev) {
		if (btn == AURA_BTN_BRIGHTNESS) {
			st->desired_dimming_level = (st->desired_dimming_level + 1) % 5;
			notify_grpc = true;
		} else if (btn == AURA_BTN_VOL_UP) {
			st->desired_brightness_pct = MIN(100, st->desired_brightness_pct + 10);
			notify_grpc = true;
		} else if (btn == AURA_BTN_VOL_DOWN) {
			st->desired_brightness_pct = MAX(10, st->desired_brightness_pct - 10);
			notify_grpc = true;
		}
	}

	struct aura_grpc_client *grpc = st->grpc;
	os_mutex_unlock(&st->mutex);

	if (prev != pressed) {
		U_LOG_IFL_I(st->log_level, "XREAL Aura button [%s] %s (%s)", button_name(btn),
		            pressed ? "PRESSED" : "RELEASED", source_tag);
	}
	if (notify_grpc && grpc != NULL) {
		aura_grpc_client_notify(grpc);
	}
#if defined(XRT_OS_OSX)
	if (trigger_emergency_exit) {
		aura_emergency_teardown_and_exit_macos(st, source_tag);
	}
#else
	(void)trigger_emergency_exit;
#endif
}

void
aura_shared_set_wear_state(struct aura_shared_state *st, bool is_worn, const char *source_tag)
{
	struct aura_grpc_client *grpc = NULL;
	bool changed = false;

	uint64_t now_ns = os_monotonic_get_ns();
	bool force_active = false;
	os_mutex_lock(&st->mutex);
	bool was_worn = st->wear_known && st->is_worn;
	changed = (!st->wear_known || st->is_worn != is_worn);
	st->wear_known = true;
	st->is_worn = is_worn;
	force_active = (st->force_unblank_enabled && now_ns < st->force_unblank_deadline_ns);
	if (is_worn && !was_worn) {
		// Schedule horizontal yaw recenter 350ms after putting glasses on so they settle on nose/ears first.
		st->pending_wear_recenter_ns = now_ns + UINT64_C(350000000);
	} else if (!is_worn) {
		st->pending_wear_recenter_ns = 0;
	}
	grpc = st->grpc;
	os_mutex_unlock(&st->mutex);

	if (changed) {
		U_LOG_IFL_I(st->log_level, "XREAL Aura wear sensor (%s): is_worn=%d -> %s", source_tag,
		            is_worn ? 1 : 0,
		            is_worn ? "permitting OLED display output"
		                    : (force_active ? "unworn (AURA_FORCE_UNBLANK active, <=60s cap)"
		                                    : "IMMEDIATELY BLANKING OLEDs (burn-in guard)"));
	}
	if (grpc != NULL) {
		aura_grpc_client_notify(grpc);
	}
}
