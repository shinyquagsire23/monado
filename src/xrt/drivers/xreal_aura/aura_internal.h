// Copyright 2026, XREAL Aura macOS OpenXR Port Contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Shared state and internal module declarations for XREAL Aura driver.
 * @ingroup drv_xreal_aura
 */

#pragma once

#include "xrt/xrt_config_build.h"
#include "xrt/xrt_config_drivers.h"
#include "xrt/xrt_config_os.h"
#include "xrt/xrt_defines.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_frame.h"
#include "xrt/xrt_tracking.h"

#include "os/os_threading.h"
#include "os/os_time.h"

#include "math/m_api.h"
#include "math/m_imu_3dof.h"
#include "math/m_relation_history.h"

#include "util/u_logging.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AURA_PANEL_WIDTH 1920
#define AURA_PANEL_HEIGHT 1200
#define AURA_COMBINED_WIDTH 3840
#define AURA_COMBINED_HEIGHT 1200

#define AURA_CAM_WIDTH 640
#define AURA_CAM_HEIGHT 512
#define AURA_UVC_STACKED_HEIGHT 1026
#define AURA_UVC_FRAME_BYTES (AURA_CAM_WIDTH * AURA_UVC_STACKED_HEIGHT)

#define AURA_CBC_ROWS 39
#define AURA_CBC_COLS 61
#define AURA_CBC_FLOATS_PER_EYE (AURA_CBC_ROWS * AURA_CBC_COLS * 4)
#define AURA_CBC_BYTES_PER_EYE (AURA_CBC_FLOATS_PER_EYE * sizeof(float))
#define AURA_CBC_STRIDE_PX 32.0f

//! Factory binocular IPD from `device_profile` (`62.98495 mm`).
#define AURA_DEFAULT_IPD_M 0.062985f

//! Maximum duration (`60 s`) allowed for `AURA_FORCE_UNBLANK=1` desk testing.
#define AURA_MAX_FORCE_UNBLANK_NS (UINT64_C(60) * UINT64_C(1000000000))

//! Hold duration (`600 ms`) on the Home temple button to recenter 3DoF yaw.
#define AURA_HOME_RECENTER_HOLD_NS (UINT64_C(600) * UINT64_C(1000000))

//! Hold duration (`10 s`) on the Home temple button to tear down Monado windows and exit the host app.
#define AURA_HOME_EMERGENCY_EXIT_HOLD_NS (UINT64_C(10) * UINT64_C(1000000000))

enum aura_button_id
{
	AURA_BTN_HOME = 0,
	AURA_BTN_BRIGHTNESS = 1,
	AURA_BTN_VOL_UP = 2,
	AURA_BTN_VOL_DOWN = 3,
	AURA_BTN_COUNT = 4,
};

struct aura_grpc_client;
struct aura_usb_imu;
struct aura_hid_buttons;
struct aura_display_shield;
struct aura_uvc_macos;

/*!
 * Refcounted shared hardware state across the HMD and left/right companion
 * controller `xrt_device` instances.
 */
struct aura_shared_state
{
	struct os_mutex mutex;
	int refcount;
	enum u_logging_level log_level;

	//! Subsystems (owned while `hw_active` is true; torn down when HMD destroys).
	bool hw_active;
	struct aura_grpc_client *grpc;
	struct aura_usb_imu *usb_imu;
	struct aura_hid_buttons *hid_buttons;
	struct aura_display_shield *display_shield;
	struct aura_uvc_macos *uvc_macos;

	//! 3DoF sensor fusion & pose history (`DISPLAY` optical frame in OpenXR right-handed coords).
	struct m_imu_3dof fusion;
	double strapdown_rot_xyzw[4];
	bool strapdown_has_prev;
	bool last_imu_from_usb;
	struct xrt_vec3 prev_raw_cal_gyro_eye;
	struct xrt_vec3 prev_unbiased_gyro_eye;
	struct xrt_vec3 residual_gyro_bias_eye;
	uint64_t quasi_static_dur_ns;
	uint64_t still_bias_dur_ns;
	struct m_relation_history *relation_hist;
	struct xrt_quat yaw_offset;
	struct xrt_quat display_from_imu0;
	float display_pitch_offset_deg;
	bool gravity_seeded;
	bool has_initial_yaw;
	uint64_t last_imu_fusion_ts_ns;
	uint64_t pending_wear_recenter_ns;

	//! Monotonic timestamp mapping from glasses clock to host `os_monotonic_get_ns()`.
	bool clock_offset_valid;
	int64_t host_minus_glasses_ns;
	uint64_t last_pushed_host_ts_ns;

	//! Telemetry / last IMU reading & smoothed body-space angular velocity for pose prediction.
	struct xrt_vec3 last_gyro_rad_s;
	struct xrt_vec3 smoothed_gyro_rad_s;
	bool gyro_filter_seeded;
	struct xrt_vec3 last_accel_m_s2;
	float last_temp_c;
	uint64_t usb_imu_samples;
	uint64_t usb_imu_dropped_frames;
	uint64_t grpc_imu_samples;
	double last_usb_wire_latency_ms;

	//! Physical temple button state (merged from gRPC `Input.OpenStream` + USB HID `0x0C`).
	bool buttons[AURA_BTN_COUNT];
	uint64_t button_timestamps_ns[AURA_BTN_COUNT];
	uint64_t home_press_start_ns;
	bool home_recenter_latch;
	bool home_emergency_exit_latch;
	bool hw_button_control;

	//! Wear sensor & strict OLED burn-in protection state.
	bool grpc_connected;
	bool wear_known;
	bool is_worn;
	bool force_unblank_enabled;
	uint64_t force_unblank_deadline_ns;
	bool force_unblank_expired_logged;
	bool display_power_enabled;
	bool shutting_down;

	//! Desired & observed display parameters.
	int desired_brightness_pct;
	int desired_dimming_level;
	int observed_brightness_raw;
	int observed_dimming_level;

	//! Factory `FORMAT_V1_CBC` per-eye distortion meshes (`float32[39][61][4]`).
	float mesh_cbc[2][AURA_CBC_FLOATS_PER_EYE];
	uint32_t mesh_generation;
	bool distortion_disabled;

	//! On-glasses X1 hardware 3DoF LSR + GDC distortion (`LSR_LOCATION_FRAMES`, `1280x1` pixel row at `y=0`).
	bool hw_lsr_enabled;
	bool watch_x1_logs;
	bool usb_timesync_converged;
	bool initial_lsr_checked;
	bool boot_was_shielded;
	bool request_shielded_rebounce;
	bool rebounce_in_progress;
	//! Immutable host monotonic epoch (`os_monotonic_get_ns() - 1s`) exported to X1 USB time-sync &
	//! `RemoteLsrPoseData` so multi-day macOS uptime (`> 10^6 s`) never overflows `uint32_t mid_illumination_us`
	//! (`4294.97 s`) or quantizes X1 `NRPerception`'s `float32` tracking timestamps (`0.25 s` ULP @ 44d uptime).
	uint64_t lsr_clock_epoch_ns;
	uint64_t lsr_valid_frames_encoded;
	uint64_t last_encoded_lsr_ts_ns;
	struct xrt_quat latest_imu_orientation;
	uint64_t latest_imu_host_ts_ns;
	uint64_t latest_imu_lsr_ts_ns;
	bool has_latest_imu_pose;

	//! Stereo fisheye UVC perception stream (`640x1026` Y8 on EP 0x83), Basalt 6DoF SLAM, and Mercury hand tracking.
	struct os_mutex slam_query_mutex;
	bool slam_wanted;
	bool hand_tracking_wanted;
	bool slam_active;
	bool slam_tracked;
	bool slam_origin_seeded;
	bool slam_recenter_pending;
	bool hand_tracking_active;
	bool own_xfctx_active;
	struct xrt_frame_context own_xfctx;
	struct xrt_tracked_slam *slam;
	struct xrt_slam_sinks tracking_sinks;
	bool tracking_sinks_ready;
	struct xrt_pose slam_imu0_from_display;
	struct xrt_pose slam_recenter_offset;
	uint64_t last_slam_imu_ts_ns;
	uint64_t last_slam_cam_ts_ns;
	uint64_t uvc_stereo_frames;
	uint64_t uvc_bad_frames;
	uint64_t last_uvc_exposure_ns;
	uint32_t last_uvc_frame_counter;

	//! Device identification read over gRPC `PRODUCT_INFO` / `SOFTWARE_INFO`.
	char serial_number[64];
	char firmware_version[64];
};

/*!
 * Map a host `os_monotonic_get_ns()` timestamp into the session-zeroed LSR clock
 * domain (`starts at 1.0 s` at driver creation) shared with X1 USB time-sync
 * (`NRRgbCameraSetHostTimeOffset`) and `RemoteLsrPoseData`.
 */
static inline uint64_t
aura_shared_to_lsr_clock_ns(const struct aura_shared_state *st, uint64_t host_mono_ns)
{
	if (st == NULL || host_mono_ns <= st->lsr_clock_epoch_ns) {
		return UINT64_C(1000000000);
	}
	return host_mono_ns - st->lsr_clock_epoch_ns;
}

struct aura_shared_state *
aura_shared_create(enum u_logging_level log_level);

/*!
 * Initialize Basalt 6DoF Visual-Inertial SLAM and/or Mercury stereo fisheye
 * optical hand tracking attached to `hmd` and `xfctx`.
 */
void
aura_shared_setup_slam_and_hand_tracking(struct aura_shared_state *st,
                                         struct xrt_frame_context *xfctx,
                                         struct xrt_device *hmd,
                                         struct xrt_device **out_ht_device);

/*!
 * Slice a completed `640x1026` Y8 UVC perception frame (`top 640x512 = trackingC`,
 * `bottom 640x512 = trackingD`, `row 1024 = 0xDEADBEAF` GPIO shutter timestamp)
 * into synchronized `XRT_FORMAT_L8` stereo frames and push to SLAM / Mercury sinks.
 */
void
aura_shared_push_stereo_frame(struct aura_shared_state *st, const uint8_t *uvc_frame_640x1026);

struct aura_shared_state *
aura_shared_retain(struct aura_shared_state *st);

void
aura_shared_shutdown_hardware(struct aura_shared_state *st);

void
aura_shared_release(struct aura_shared_state *st);

/*!
 * Ingest a raw `IMU_0` sample (glasses timestamp in ns, `gyro` in rad/s,
 * `accel` in m/s^2). Applies factory `ICM-45686` scale/bias + `IMU_0 -> THIRD_EYE`
 * rotation, updates 3DoF fusion, and pushes to `relation_hist`.
 */
void
aura_shared_push_imu_sample(struct aura_shared_state *st,
                            uint64_t host_sync_ts_ns,
                            uint64_t glasses_ts_ns,
                            const struct xrt_vec3 *raw_gyro,
                            const struct xrt_vec3 *raw_accel,
                            float temp_c,
                            bool from_usb);

/*!
 * Recenter 3DoF horizontal yaw so current head look direction maps to `-Z` forward.
 */
void
aura_shared_recenter_yaw(struct aura_shared_state *st);

/*!
 * Query interpolated/predicted 3DoF head pose (`THIRD_EYE`) at `at_timestamp_ns`.
 */
void
aura_shared_get_head_pose(struct aura_shared_state *st,
                          int64_t at_timestamp_ns,
                          struct xrt_space_relation *out_relation);

/*!
 * Serialize 160-byte `RemoteLsrPoseData` (`old_format` + `legacy_crc32c`) into
 * `1280` `uint32_t` pixels (`0xFF000000` / `0xFFFFFFFF`) for X1 `Flinger`.
 */
void
aura_shared_encode_lsr_pixels(struct aura_shared_state *st,
                              const struct xrt_pose *render_head_pose,
                              const struct xrt_fov fovs[2],
                              int64_t predicted_display_time_ns,
                              uint32_t out_pixels[1280]);

/*!
 * Record a temple button press/release (`Home`, `Brightness`, `Vol+`, `Vol-`).
 */
void
aura_shared_set_button(struct aura_shared_state *st,
                       enum aura_button_id btn,
                       bool pressed,
                       const char *source_tag);

/*!
 * Update wear sensor state (`is_worn`) and trigger immediate OLED power evaluation.
 */
void
aura_shared_set_wear_state(struct aura_shared_state *st, bool is_worn, const char *source_tag);

/*!
 * Return true if the OLED panels are permitted to be powered ON right now.
 */
bool
aura_shared_should_enable_oled_locked(struct aura_shared_state *st, uint64_t now_ns);

/* --- Subsystem lifecycles --- */

struct aura_grpc_client *
aura_grpc_client_start(struct aura_shared_state *st);

void
aura_grpc_client_notify(struct aura_grpc_client *client);

void
aura_grpc_client_stop_and_blank(struct aura_grpc_client *client);

struct aura_usb_imu *
aura_usb_imu_start(struct aura_shared_state *st);

void
aura_usb_imu_stop(struct aura_usb_imu *imu);

#if defined(XRT_OS_OSX)
struct aura_hid_buttons *
aura_hid_buttons_start_macos(struct aura_shared_state *st);

void
aura_hid_buttons_stop_macos(struct aura_hid_buttons *hid);

struct aura_display_shield *
aura_display_shield_start_macos(struct aura_shared_state *st);

void
aura_display_shield_pump_macos(struct aura_display_shield *shield);

bool
aura_display_shield_is_covering_macos(struct aura_display_shield *shield);

void
aura_display_shield_stop_macos(struct aura_display_shield *shield);

void
aura_emergency_teardown_and_exit_macos(struct aura_shared_state *st, const char *source_tag);

struct aura_uvc_macos *
aura_uvc_macos_start(struct aura_shared_state *st);

void
aura_uvc_macos_stop(struct aura_uvc_macos *uvc);
#elif defined(XRT_OS_LINUX) || defined(XRT_OS_WINDOWS)
/*
 * Platform extension points for future Linux/Windows ports once USB-C PD
 * Structured VDM (SVID 0x3318, VDO 0x33180001) Halo mode-switching is supported:
 *   - Top-row (y=0..1) black display shield before/after OpenXR swapchain present
 *     so desktop UI pixels never poison X1 NRPerception's LSR tracking filter.
 *   - Optional non-seized USB HID Consumer Control (0x0C) button fallback.
 */
#else
#error "XREAL Aura driver: unsupported target OS"
#endif

struct xrt_device *
aura_controller_create(struct aura_shared_state *st, enum xrt_device_type hand_type);

#ifdef __cplusplus
}
#endif
