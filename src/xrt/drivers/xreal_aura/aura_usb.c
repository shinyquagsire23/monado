// Copyright 2026, XREAL Aura macOS OpenXR Port Contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  2 kHz USB IMU (`interface 8`, `com.google.frames-protocol-imu`, `EP 0x87` IN)
 *         + 1 Hz USB time-sync (`interface 7`, `EP 0x03/0x86`, `msg_type=10000`)
 *         + automatic `aura_knock` mode-switch trigger for XREAL Aura (`3318:043a`).
 * @ingroup drv_xreal_aura
 */

#include "aura_internal.h"
#include "aura_interface.h"

#include "xrt/xrt_config_os.h"

#include "util/u_debug.h"
#include "util/u_misc.h"

#include <libusb.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(XRT_OS_OSX)
#include <dlfcn.h>
#include <limits.h>
#include <pthread/qos.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
#endif

DEBUG_GET_ONCE_BOOL_OPTION(aura_auto_knock, "AURA_AUTO_KNOCK", true)
DEBUG_GET_ONCE_BOOL_OPTION(aura_force_rebounce, "AURA_FORCE_REBOUNCE", false)
DEBUG_GET_ONCE_BOOL_OPTION(aura_lsr_clean_boot, "AURA_LSR_CLEAN_BOOT", true)
DEBUG_GET_ONCE_OPTION(aura_knock_path, "AURA_KNOCK_PATH", NULL)
#if !defined(XRT_OS_OSX)
DEBUG_GET_ONCE_NUM_OPTION(aura_cam_fps, "AURA_CAM_FPS", 30)
#endif

#define AURA_IFACE_UVC_CTRL 3
#define AURA_IFACE_UVC_STREAM 4
#define AURA_EP_UVC_IN 0x83
#define AURA_UVC_NUM_URBS 6
#define AURA_UVC_DEFAULT_MAX_PAYLOAD 262144u
#define AURA_UVC_SET_CUR 0x01
#define AURA_UVC_GET_CUR 0x81
#define AURA_UVC_VS_PROBE_CONTROL 0x0100
#define AURA_UVC_VS_COMMIT_CONTROL 0x0200

#define AURA_IFACE_TIMESYNC 7
#define AURA_EP_TIMESYNC_OUT 0x03
#define AURA_EP_TIMESYNC_IN 0x86
#define AURA_MSG_TIMESYNC 10000

#define AURA_IFACE_IMU 8
#define AURA_EP_IMU_IN 0x87
#define AURA_MSG_IMU 11002
#define AURA_IMU_SAMPLE_BYTES 128
#define AURA_IMU_NUM_URBS 64
#define AURA_IMU_URB_BUF_SIZE 1024

struct aura_usb_imu
{
	struct aura_shared_state *st;
	struct os_mutex dev_mutex;
	struct os_thread_helper oth;
	libusb_context *ctx;
	libusb_device_handle *dev;
	int active_io;
	bool closing_dev;
	bool claimed_imu;
	bool claimed_timesync;
	bool claimed_uvc_ctrl;
	bool claimed_uvc_stream;
	bool timesync_converged;
	bool tried_auto_knock;

	struct libusb_transfer *urbs[AURA_IMU_NUM_URBS];
	uint8_t urb_bufs[AURA_IMU_NUM_URBS][AURA_IMU_URB_BUF_SIZE];
	struct libusb_transfer *uvc_urbs[AURA_UVC_NUM_URBS];
	uint8_t *uvc_urb_bufs[AURA_UVC_NUM_URBS];
	uint32_t uvc_max_payload;
	uint8_t uvc_frame_buf[AURA_UVC_FRAME_BYTES];
	size_t uvc_frame_len;
	uint8_t uvc_cur_fid;
	bool uvc_has_fid;
	bool uvc_frame_bad;
	bool logged_first_uvc_frame;
	struct libusb_transfer *ts_in_urb;
	uint8_t ts_in_buf[1024];
	struct libusb_transfer *ts_out_req_urb;
	uint8_t ts_out_req_buf[41];
	bool ts_req_busy;
	struct libusb_transfer *ts_out_delay_urb;
	uint8_t ts_out_delay_buf[41];
	bool ts_delay_busy;
	uint64_t next_ts_req_ns;
	int urbs_in_flight;
	bool stopping_urbs;
	bool urb_device_lost;
	bool logged_first_usb_imu;
	bool logged_claim_failure;
	bool has_last_frame_id;
	uint32_t last_frame_id;
};

static uint32_t
read_le32(const uint8_t *p)
{
	uint32_t v = 0;
	memcpy(&v, p, 4);
	return v;
}

static uint64_t
read_le64(const uint8_t *p)
{
	uint64_t v = 0;
	memcpy(&v, p, 8);
	return v;
}

static float
read_lef32(const uint8_t *p)
{
	float v = 0.0f;
	memcpy(&v, p, 4);
	return v;
}

#if !defined(XRT_OS_OSX)
static void
write_le16(uint8_t *p, uint16_t v)
{
	memcpy(p, &v, 2);
}

static void
write_le32(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, 4);
}

/*!
 * Negotiate UVC 1.00 `VS_PROBE_CONTROL` / `VS_COMMIT_CONTROL` on Interface 4
 * (`XREAL AURA Perception`, Bulk `EP 0x83`):
 *   Format 1 (`FORMAT_UNCOMPRESSED` `Y8  `), Frame 1 (`640x1026`), 30/60 FPS.
 */
static bool
configure_aura_uvc_perception_stream(struct aura_usb_imu *imu)
{
	uint8_t ctrl[26];
	memset(ctrl, 0, sizeof(ctrl));

	// Read device default probe block if supported (UVC 1.00 26-byte structure).
	(void)libusb_control_transfer(imu->dev,
	                              (uint8_t)(LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS |
	                                        LIBUSB_RECIPIENT_INTERFACE),
	                              AURA_UVC_GET_CUR, AURA_UVC_VS_PROBE_CONTROL, AURA_IFACE_UVC_STREAM, ctrl,
	                              sizeof(ctrl), 500);

	int req_fps = (int)debug_get_num_option_aura_cam_fps();
	uint32_t interval_100ns = (req_fps >= 60) ? 166666u : (req_fps <= 10 ? 1000000u : 333333u);

	write_le16(ctrl + 0, 0x0001u); // bmHint: dwFrameInterval fixed
	ctrl[2] = 1;                   // bFormatIndex = 1 (Y8)
	ctrl[3] = 1;                   // bFrameIndex  = 1 (640x1026)
	write_le32(ctrl + 4, interval_100ns);

	int rc = libusb_control_transfer(
	    imu->dev, (uint8_t)(LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE),
	    AURA_UVC_SET_CUR, AURA_UVC_VS_PROBE_CONTROL, AURA_IFACE_UVC_STREAM, ctrl, sizeof(ctrl), 500);
	if (rc < 0) {
		U_LOG_IFL_W(imu->st->log_level, "XREAL Aura: UVC VS_PROBE_CONTROL SET_CUR failed: %s",
		            libusb_error_name(rc));
		return false;
	}

	uint8_t negotiated[26];
	memset(negotiated, 0, sizeof(negotiated));
	rc = libusb_control_transfer(
	    imu->dev, (uint8_t)(LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE),
	    AURA_UVC_GET_CUR, AURA_UVC_VS_PROBE_CONTROL, AURA_IFACE_UVC_STREAM, negotiated, sizeof(negotiated), 500);
	if (rc >= 26) {
		memcpy(ctrl, negotiated, sizeof(ctrl));
	}

	// Re-assert desired format/frame/interval before COMMIT in case GET_CUR returned stale fields.
	write_le16(ctrl + 0, 0x0001u);
	ctrl[2] = 1;
	ctrl[3] = 1;
	write_le32(ctrl + 4, interval_100ns);

	uint32_t max_frame = read_le32(ctrl + 18);
	uint32_t max_payload = read_le32(ctrl + 22);
	if (max_payload < 4096u || max_payload > 1048576u) {
		max_payload = AURA_UVC_DEFAULT_MAX_PAYLOAD;
	}

	rc = libusb_control_transfer(
	    imu->dev, (uint8_t)(LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE),
	    AURA_UVC_SET_CUR, AURA_UVC_VS_COMMIT_CONTROL, AURA_IFACE_UVC_STREAM, ctrl, sizeof(ctrl), 500);
	if (rc < 0) {
		U_LOG_IFL_W(imu->st->log_level, "XREAL Aura: UVC VS_COMMIT_CONTROL SET_CUR failed: %s",
		            libusb_error_name(rc));
		return false;
	}

	(void)libusb_clear_halt(imu->dev, AURA_EP_UVC_IN);
	imu->uvc_max_payload = max_payload;
	imu->uvc_frame_len = 0;
	imu->uvc_has_fid = false;
	imu->uvc_frame_bad = false;
	imu->logged_first_uvc_frame = false;

	U_LOG_IFL_I(imu->st->log_level,
	            "XREAL Aura: configured UVC perception stereo camera (iface 3/4, EP 0x83, 640x1026 Y8 @ %.1f Hz, "
	            "max_frame=%u B, max_payload=%u B)",
	            1e7 / (double)interval_100ns, max_frame, max_payload);
	return true;
}
#endif

/*!
 * Inspect whether `3318:043a` is attached, and return:
 *   0 = not attached
 *   1 = attached in 9-interface External Display mode (`bcdDevice == 0x0000`)
 *   2 = attached in 13-interface Full Halo mode (`bcdDevice >= 0x0400` or `num_ifaces >= 12`)
 */
static int
check_aura_usb_personality(libusb_context *ctx)
{
	libusb_device **list = NULL;
	ssize_t cnt = libusb_get_device_list(ctx, &list);
	if (cnt < 0 || list == NULL) {
		return 0;
	}

	int mode = 0;
	for (ssize_t i = 0; i < cnt; i++) {
		struct libusb_device_descriptor desc;
		if (libusb_get_device_descriptor(list[i], &desc) != 0) {
			continue;
		}
		if (desc.idVendor == XREAL_AURA_VID && desc.idProduct == XREAL_AURA_PID) {
			struct libusb_config_descriptor *cfg = NULL;
			uint8_t num_ifaces = 0;
			if (libusb_get_active_config_descriptor(list[i], &cfg) == 0 && cfg != NULL) {
				num_ifaces = cfg->bNumInterfaces;
				libusb_free_config_descriptor(cfg);
			}
			if (desc.bcdDevice >= 0x0400 || num_ifaces >= 12) {
				mode = 2;
			} else {
				mode = 1;
			}
			break;
		}
	}

	libusb_free_device_list(list, 1);
	return mode;
}

#if defined(XRT_OS_OSX)
static void
probe_knock_candidate(const char *candidate,
                      char *best_any,
                      size_t best_any_size,
                      char *best_suid,
                      size_t best_suid_size)
{
	if (candidate == NULL || candidate[0] == '\0' || access(candidate, X_OK) != 0) {
		return;
	}
	struct stat sb;
	if (stat(candidate, &sb) != 0 || !S_ISREG(sb.st_mode)) {
		return;
	}
	char resolved[PATH_MAX];
	const char *canon = (realpath(candidate, resolved) != NULL) ? resolved : candidate;
	if (best_any[0] == '\0') {
		snprintf(best_any, best_any_size, "%s", canon);
	}
	bool has_privs = (geteuid() == 0) || (sb.st_uid == 0 && (sb.st_mode & S_ISUID) != 0);
	if (has_privs && best_suid[0] == '\0') {
		snprintf(best_suid, best_suid_size, "%s", canon);
	}
}

/*!
 * Locate the `aura_knock` helper executable in priority order:
 *   1. `AURA_KNOCK_PATH` environment override (if explicitly set)
 *   2. Relative to the loaded Monado library/executable (`build/src/xrt/drivers/aura_knock`
 *      for uninstalled CMake build trees, or `<prefix>/bin/aura_knock` when installed)
 *   3. `PATH` entries plus `/usr/local/bin/aura_knock` and `/opt/homebrew/bin/aura_knock`
 * Prefers a root-owned `suid` (`04755`) binary when multiple candidates exist.
 */
static bool
resolve_aura_knock_path(char *out_path, size_t out_size, bool *out_has_privs)
{
	if (out_path == NULL || out_size == 0) {
		return false;
	}
	out_path[0] = '\0';
	if (out_has_privs != NULL) {
		*out_has_privs = false;
	}

	const char *env_override = debug_get_option_aura_knock_path();
	if (env_override != NULL && env_override[0] != '\0') {
		if (access(env_override, X_OK) != 0) {
			return false;
		}
		struct stat sb;
		if (stat(env_override, &sb) != 0 || !S_ISREG(sb.st_mode)) {
			return false;
		}
		char resolved[PATH_MAX];
		const char *canon = (realpath(env_override, resolved) != NULL) ? resolved : env_override;
		snprintf(out_path, out_size, "%s", canon);
		if (out_has_privs != NULL) {
			*out_has_privs = (geteuid() == 0) || (sb.st_uid == 0 && (sb.st_mode & S_ISUID) != 0);
		}
		return true;
	}

	char best_any[PATH_MAX] = {0};
	char best_suid[PATH_MAX] = {0};

	Dl_info dli;
	if (dladdr((const void *)&xreal_aura_is_present, &dli) != 0 && dli.dli_fname != NULL) {
		char mod_path[PATH_MAX];
		const char *fname = (realpath(dli.dli_fname, mod_path) != NULL) ? mod_path : dli.dli_fname;
		const char *slash = strrchr(fname, '/');
		if (slash != NULL) {
			char dir[PATH_MAX];
			size_t dlen = (size_t)(slash - fname);
			if (dlen > 0 && dlen < sizeof(dir)) {
				memcpy(dir, fname, dlen);
				dir[dlen] = '\0';

				static const char *const k_rel_candidates[] = {
				    "../../drivers/aura_knock",
				    "../../../drivers/aura_knock",
				    "../bin/aura_knock",
				    "aura_knock",
				};
				for (size_t i = 0; i < ARRAY_SIZE(k_rel_candidates); i++) {
					char cand[PATH_MAX];
					int n = snprintf(cand, sizeof(cand), "%s/%s", dir, k_rel_candidates[i]);
					if (n > 0 && (size_t)n < sizeof(cand)) {
						probe_knock_candidate(cand, best_any, sizeof(best_any), best_suid,
						                      sizeof(best_suid));
					}
				}
			}
		}
	}

	const char *path_env = getenv("PATH");
	if (path_env != NULL && path_env[0] != '\0') {
		const char *p = path_env;
		while (*p != '\0' && best_suid[0] == '\0') {
			const char *colon = strchr(p, ':');
			size_t len = (colon != NULL) ? (size_t)(colon - p) : strlen(p);
			if (len > 0 && len + 16 < PATH_MAX) {
				char cand[PATH_MAX];
				memcpy(cand, p, len);
				snprintf(cand + len, sizeof(cand) - len, "/aura_knock");
				probe_knock_candidate(cand, best_any, sizeof(best_any), best_suid, sizeof(best_suid));
			}
			if (colon == NULL) {
				break;
			}
			p = colon + 1;
		}
	}

	probe_knock_candidate("/usr/local/bin/aura_knock", best_any, sizeof(best_any), best_suid, sizeof(best_suid));
	probe_knock_candidate("/opt/homebrew/bin/aura_knock", best_any, sizeof(best_any), best_suid,
	                      sizeof(best_suid));

	if (best_suid[0] != '\0') {
		snprintf(out_path, out_size, "%s", best_suid);
		if (out_has_privs != NULL) {
			*out_has_privs = true;
		}
		return true;
	}
	if (best_any[0] != '\0') {
		snprintf(out_path, out_size, "%s", best_any);
		if (out_has_privs != NULL) {
			*out_has_privs = false;
		}
		return true;
	}
	return false;
}
#endif

/*!
 * Query platform USB-C PD controller to detect XREAL Aura (`3318:043a`) even when
 * its standalone extended-display idle timer has suspended the USB gadget.
 */
static bool
check_aura_on_usb_pd(void)
{
#if defined(XRT_OS_OSX)
	char knock_bin[PATH_MAX];
	bool has_privs = false;
	if (!resolve_aura_knock_path(knock_bin, sizeof(knock_bin), &has_privs) || !has_privs) {
		return false;
	}

	int pipefd[2];
	if (pipe(pipefd) != 0) {
		return false;
	}

	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_addclose(&actions, pipefd[0]);
	posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
	posix_spawn_file_actions_addclose(&actions, pipefd[1]);

	pid_t pid = 0;
	char *const argv[] = {
	    (char *)knock_bin,
	    (char *)"list",
	    NULL,
	};
	int rc = posix_spawn(&pid, knock_bin, &actions, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&actions);
	close(pipefd[1]);

	if (rc != 0) {
		close(pipefd[0]);
		return false;
	}

	char out[4096];
	size_t total = 0;
	while (total + 1 < sizeof(out)) {
		ssize_t n = read(pipefd[0], out + total, sizeof(out) - 1 - total);
		if (n <= 0) {
			break;
		}
		total += (size_t)n;
	}
	out[total] = '\0';
	close(pipefd[0]);

	int wstatus = 0;
	(void)waitpid(pid, &wstatus, 0);

	return (strstr(out, "<-- XREAL") != NULL || (strstr(out, "3318") != NULL && strstr(out, "043a") != NULL));
#elif defined(XRT_OS_LINUX)
	// TODO(linux): Probe /sys/class/typec/port*-partner/identity for SVID/VID 0x3318 PID 0x043a.
	return false;
#elif defined(XRT_OS_WINDOWS)
	// TODO(windows): Probe UcmTcpci / USB Type-C Partner identity for VID 0x3318 PID 0x043a.
	return false;
#else
#error "XREAL Aura driver: unsupported target OS for USB-C PD detection"
#endif
}

bool
xreal_aura_is_present(enum u_logging_level log_level)
{
	libusb_context *ctx = NULL;
	if (libusb_init(&ctx) == 0 && ctx != NULL) {
		int mode = check_aura_usb_personality(ctx);
		libusb_exit(ctx);
		if (mode > 0) {
			return true;
		}
	}
	if (check_aura_on_usb_pd()) {
		U_LOG_IFL_I(log_level, "XREAL Aura detected on USB-C PD port");
		return true;
	}
	return false;
}

/*!
 * Transition `3318:043a` from 9-interface External Display mode (DP Pin C, 4-lane DP + USB 2.0)
 * into 13-interface Halo mode (DP Pin D, 2-lane HBR2 DP + SuperSpeed USB3) by transmitting
 * USB-C PD Structured VDM SVID `0x3318` VDO `0x33180001` prior to DP Alt Mode `Discover Modes`.
 */
static bool
try_auto_knock_into_halo_mode(struct aura_shared_state *st, libusb_context *ctx, enum u_logging_level log_level)
{
#if defined(XRT_OS_OSX)
	char knock_bin[PATH_MAX];
	bool has_privs = false;
	if (!resolve_aura_knock_path(knock_bin, sizeof(knock_bin), &has_privs)) {
		const char *env_override = debug_get_option_aura_knock_path();
		U_LOG_IFL_W(log_level,
		            "XREAL Aura: aura_knock helper not found (%s) — build target 'aura_knock' or set "
		            "AURA_KNOCK_PATH",
		            (env_override && env_override[0] != '\0') ? env_override : "auto-search");
		return false;
	}
	if (!has_privs) {
		U_LOG_IFL_W(log_level,
		            "XREAL Aura: '%s' requires root privileges to access AppleHPM USB-C PD — run once:\n"
		            "  sudo chown root:wheel '%s' && sudo chmod u+s '%s'",
		            knock_bin, knock_bin, knock_bin);
		return false;
	}

	U_LOG_IFL_I(log_level,
	            "XREAL Aura: running shielded Halo mode-switch ('%s watch --bounce --once')...",
	            knock_bin);

	for (int knock_try = 0; knock_try < 2; knock_try++) {
		pid_t pid = 0;
		char *const argv[] = {
		    (char *)knock_bin,
		    (char *)"watch",
		    (char *)"--bounce",
		    (char *)"--once",
		    NULL,
		};
		int rc = posix_spawn(&pid, knock_bin, NULL, NULL, argv, environ);
		if (rc != 0) {
			U_LOG_IFL_W(log_level, "XREAL Aura: posix_spawn(%s) failed: %d", knock_bin, rc);
			return false;
		}

		int wstatus = 0;
		while (waitpid(pid, &wstatus, WNOHANG) == 0) {
			if (st != NULL && st->display_shield != NULL) {
				aura_display_shield_pump_macos(st->display_shield);
			}
			os_nanosleep(U_TIME_1MS_IN_NS * 15);
		}

		// Poll up to 5.5s for 13-interface SuperSpeed re-enumeration AND DisplayPort hotplug black-shield
		// coverage (DisplayPort `0x2` registers in CGGetActiveDisplayList ~250 ms after SuperSpeed USB).
		bool logged_usb_ready = false;
		for (int attempt = 0; attempt < 110; attempt++) {
			bool shield_ok = true;
			if (st != NULL && st->display_shield != NULL) {
				aura_display_shield_pump_macos(st->display_shield);
				shield_ok = aura_display_shield_is_covering_macos(st->display_shield);
			}
			if (check_aura_usb_personality(ctx) == 2) {
				if (!logged_usb_ready) {
					logged_usb_ready = true;
					U_LOG_IFL_I(log_level, "XREAL Aura: 13-interface SuperSpeed Halo personality active!");
				}
				if (shield_ok || attempt >= 80) {
					return true;
				}
			}
			os_nanosleep(U_TIME_1MS_IN_NS * 50);
		}
	}
	return (check_aura_usb_personality(ctx) == 2);
#elif defined(XRT_OS_LINUX)
	// TODO(linux): Cold-bounce Type-C port and inject USB-C PD Structured VDM 0x33180001
	// immediately after Discover Identity (before Discover Modes) via cros_ec_pd / tcpci / ucsi.
	(void)st;
	U_LOG_IFL_E(log_level,
	            "XREAL Aura USB-C PD Structured VDM (0x33180001) Halo mode-switch is not implemented on Linux");
	assert(!"XREAL Aura USB-C PD Halo mode-switch not implemented on Linux");
	return (check_aura_usb_personality(ctx) == 2);
#elif defined(XRT_OS_WINDOWS)
	// TODO(windows): Inject USB-C PD Structured VDM 0x33180001 prior to DP Alt Mode negotiation.
	(void)st;
	U_LOG_IFL_E(log_level,
	            "XREAL Aura USB-C PD Structured VDM (0x33180001) Halo mode-switch is not implemented on Windows");
	assert(!"XREAL Aura USB-C PD Halo mode-switch not implemented on Windows");
	return (check_aura_usb_personality(ctx) == 2);
#else
#error "XREAL Aura driver: unsupported target OS for USB-C PD Halo mode-switch"
#endif
}

static bool
open_aura_usb_interfaces(struct aura_usb_imu *imu)
{
	os_mutex_lock(&imu->dev_mutex);
	if (imu->dev != NULL) {
		os_mutex_unlock(&imu->dev_mutex);
		return true;
	}

	int mode = check_aura_usb_personality(imu->ctx);
	// When hardware LSR is enabled (`AURA_HW_LSR=1`), X1's background `parse_puck_pixel_data`
	// scans row y=0 on the macOS desktop whenever no OpenXR app is running, so macOS's white
	// Menu Bar (`0xFFFFFFFF`) poisons `NRPerception` with `NaN`. Performing a single shielded
	// Halo bounce while `AuraShieldWindow` covers `(0,0..3840,1200)` in black guarantees a
	// 100% NaN-free `NRPerception` on every launch!
	bool lsr_clean_boot = (imu->st != NULL && imu->st->hw_lsr_enabled && debug_get_bool_option_aura_lsr_clean_boot());
	bool force_bounce = (!imu->tried_auto_knock && (debug_get_bool_option_aura_force_rebounce() || lsr_clean_boot));
	if ((mode != 2 || force_bounce) && !imu->tried_auto_knock && debug_get_bool_option_aura_auto_knock()) {
		imu->tried_auto_knock = true;
		if (force_bounce || mode == 1 || check_aura_on_usb_pd()) {
			os_mutex_lock(&imu->st->mutex);
			imu->st->rebounce_in_progress = true;
			imu->st->usb_timesync_converged = false;
			imu->st->lsr_valid_frames_encoded = 0;
			imu->st->last_encoded_lsr_ts_ns = 0;
			imu->st->has_latest_imu_pose = false;
			os_mutex_unlock(&imu->st->mutex);

			bool knocked = try_auto_knock_into_halo_mode(imu->st, imu->ctx, imu->st->log_level);
			os_mutex_lock(&imu->st->mutex);
			imu->st->rebounce_in_progress = false;
			if (knocked) {
				imu->st->boot_was_shielded = true;
			}
			os_mutex_unlock(&imu->st->mutex);
			mode = check_aura_usb_personality(imu->ctx);
		}
	}
	if (mode != 2) {
		os_mutex_unlock(&imu->dev_mutex);
		return false;
	}

	imu->dev = libusb_open_device_with_vid_pid(imu->ctx, XREAL_AURA_VID, XREAL_AURA_PID);
	if (imu->dev == NULL) {
		os_mutex_unlock(&imu->dev_mutex);
		return false;
	}

#if !defined(XRT_OS_OSX)
	// On macOS, libusb's auto-detach invokes USBDeviceReEnumerate(kUSBReEnumerateCaptureDeviceMask)
	// across the entire composite device, which would detach AppleUSBNCMData (CDC-NCM TLS gRPC)!
	// Interface 7 & 8 are Vendor-Specific (0xFF) and claim cleanly without detaching kernel drivers,
	// while Interface 3 & 4 (UVC perception) are seized per-interface via IOUSBHostInterface.
	(void)libusb_set_auto_detach_kernel_driver(imu->dev, 1);
#endif

	int rc = libusb_claim_interface(imu->dev, AURA_IFACE_IMU);
	if (rc != 0) {
		if (!imu->logged_claim_failure) {
			imu->logged_claim_failure = true;
			U_LOG_IFL_W(
			    imu->st->log_level,
			    "XREAL Aura: failed to claim USB interface 8 (IMU EP 0x87): %s (falling back to 500 Hz gRPC IMU)",
			    libusb_error_name(rc));
		}
		libusb_close(imu->dev);
		imu->dev = NULL;
		os_mutex_unlock(&imu->dev_mutex);
		return false;
	}
	imu->claimed_imu = true;
	imu->logged_claim_failure = false;
	imu->timesync_converged = false;

	if (libusb_claim_interface(imu->dev, AURA_IFACE_TIMESYNC) == 0) {
		imu->claimed_timesync = true;
	}

#if !defined(XRT_OS_OSX)
	if (imu->st != NULL && (imu->st->slam_wanted || imu->st->hand_tracking_wanted)) {
		int rc_ctrl = libusb_claim_interface(imu->dev, AURA_IFACE_UVC_CTRL);
		int rc_strm = libusb_claim_interface(imu->dev, AURA_IFACE_UVC_STREAM);
		if (rc_ctrl == 0) {
			imu->claimed_uvc_ctrl = true;
		}
		if (rc_strm == 0) {
			imu->claimed_uvc_stream = true;
			if (!configure_aura_uvc_perception_stream(imu)) {
				(void)libusb_release_interface(imu->dev, AURA_IFACE_UVC_STREAM);
				imu->claimed_uvc_stream = false;
				if (imu->claimed_uvc_ctrl) {
					(void)libusb_release_interface(imu->dev, AURA_IFACE_UVC_CTRL);
					imu->claimed_uvc_ctrl = false;
				}
			}
		} else {
			U_LOG_IFL_W(imu->st->log_level,
			            "XREAL Aura: failed to claim UVC perception interface 4 (EP 0x83): %s",
			            libusb_error_name(rc_strm));
			if (imu->claimed_uvc_ctrl) {
				(void)libusb_release_interface(imu->dev, AURA_IFACE_UVC_CTRL);
				imu->claimed_uvc_ctrl = false;
			}
		}
	}
#endif

	U_LOG_IFL_I(imu->st->log_level,
	            "XREAL Aura: claimed 2 kHz USB IMU interface 8 (EP 0x87%s%s)",
	            imu->claimed_timesync ? " + interface 7 USB time-sync" : "",
	            imu->claimed_uvc_stream ? " + interface 3/4 UVC perception camera" : "");
	os_mutex_unlock(&imu->dev_mutex);
	return true;
}

static void
close_aura_usb_interfaces(struct aura_usb_imu *imu)
{
	os_mutex_lock(&imu->dev_mutex);
	if (imu->dev == NULL || imu->closing_dev) {
		os_mutex_unlock(&imu->dev_mutex);
		return;
	}
	imu->closing_dev = true;
	while (imu->active_io > 0) {
		os_mutex_unlock(&imu->dev_mutex);
		os_nanosleep(U_TIME_1MS_IN_NS * 2);
		os_mutex_lock(&imu->dev_mutex);
	}
	if (imu->claimed_uvc_stream) {
		(void)libusb_release_interface(imu->dev, AURA_IFACE_UVC_STREAM);
		imu->claimed_uvc_stream = false;
	}
	if (imu->claimed_uvc_ctrl) {
		(void)libusb_release_interface(imu->dev, AURA_IFACE_UVC_CTRL);
		imu->claimed_uvc_ctrl = false;
	}
	if (imu->claimed_timesync) {
		(void)libusb_release_interface(imu->dev, AURA_IFACE_TIMESYNC);
		imu->claimed_timesync = false;
	}
	if (imu->claimed_imu) {
		(void)libusb_release_interface(imu->dev, AURA_IFACE_IMU);
		imu->claimed_imu = false;
	}
	imu->timesync_converged = false;
	os_mutex_lock(&imu->st->mutex);
	imu->st->usb_timesync_converged = false;
	imu->st->lsr_valid_frames_encoded = 0;
	imu->st->last_encoded_lsr_ts_ns = 0;
	os_mutex_unlock(&imu->st->mutex);
	libusb_close(imu->dev);
	imu->dev = NULL;
	imu->closing_dev = false;
	os_mutex_unlock(&imu->dev_mutex);
}

static void
mark_usb_timesync_converged(struct aura_usb_imu *imu, const char *reason)
{
	bool newly = false;
	os_mutex_lock(&imu->dev_mutex);
	if (!imu->timesync_converged) {
		imu->timesync_converged = true;
		newly = true;
	}
	os_mutex_unlock(&imu->dev_mutex);

	if (newly) {
		struct aura_grpc_client *grpc = NULL;
		os_mutex_lock(&imu->st->mutex);
		imu->st->usb_timesync_converged = true;
		grpc = imu->st->grpc;
		os_mutex_unlock(&imu->st->mutex);
		U_LOG_IFL_I(imu->st->log_level, "XREAL Aura: USB interface 7 time-sync CONVERGED (%s)!", reason);
		if (grpc != NULL) {
			aura_grpc_client_notify(grpc);
		}
	}
}

static void LIBUSB_CALL
aura_ts_out_req_cb(struct libusb_transfer *xfer)
{
	struct aura_usb_imu *imu = (struct aura_usb_imu *)xfer->user_data;
	imu->ts_req_busy = false;
	if (xfer->status == LIBUSB_TRANSFER_NO_DEVICE || xfer->status == LIBUSB_TRANSFER_STALL) {
		imu->urb_device_lost = true;
	}
	if (imu->urbs_in_flight > 0) {
		imu->urbs_in_flight--;
	}
}

static void LIBUSB_CALL
aura_ts_out_delay_cb(struct libusb_transfer *xfer)
{
	struct aura_usb_imu *imu = (struct aura_usb_imu *)xfer->user_data;
	imu->ts_delay_busy = false;
	if (xfer->status == LIBUSB_TRANSFER_NO_DEVICE || xfer->status == LIBUSB_TRANSFER_STALL) {
		imu->urb_device_lost = true;
	}
	if (imu->urbs_in_flight > 0) {
		imu->urbs_in_flight--;
	}
}

static void LIBUSB_CALL
aura_ts_in_cb(struct libusb_transfer *xfer)
{
	struct aura_usb_imu *imu = (struct aura_usb_imu *)xfer->user_data;

	if (xfer->status == LIBUSB_TRANSFER_COMPLETED && xfer->actual_length >= 9) {
		const uint8_t *rx = xfer->buffer;
		uint32_t r_plen = read_le32(rx + 0);
		uint32_t r_mtype = read_le32(rx + 4);
		if (r_mtype == AURA_MSG_TIMESYNC && rx[8] == 3 /* CONVERGED */) {
			mark_usb_timesync_converged(imu, "kind=3 CONVERGED -> 2 kHz EP 0x87 IMU unlocked");
		} else if (xfer->actual_length >= 41 && r_plen == 33 && r_mtype == AURA_MSG_TIMESYNC &&
		           rx[8] == 0 /* SYNC_RESPONSE */) {
			if (!imu->stopping_urbs && !imu->ts_delay_busy && xfer->dev_handle != NULL) {
				if (imu->ts_out_delay_urb == NULL) {
					imu->ts_out_delay_urb = libusb_alloc_transfer(0);
				}
				if (imu->ts_out_delay_urb != NULL) {
					int64_t t4 = (int64_t)aura_shared_to_lsr_clock_ns(imu->st, os_monotonic_get_ns());
					memcpy(imu->ts_out_delay_buf, rx, 41); // preserves t1 (9..16), t2 (17..24), t3 (25..32)
					imu->ts_out_delay_buf[8] = 2;          // kind = 2 (DELAY_REQUEST)
					memcpy(imu->ts_out_delay_buf + 33, &t4, 8);
					libusb_fill_interrupt_transfer(imu->ts_out_delay_urb, xfer->dev_handle,
					                               AURA_EP_TIMESYNC_OUT, imu->ts_out_delay_buf, 41,
					                               aura_ts_out_delay_cb, imu, 50);
					if (libusb_submit_transfer(imu->ts_out_delay_urb) == 0) {
						imu->ts_delay_busy = true;
						imu->urbs_in_flight++;
					}
				}
			}
		}
	}

	if (!imu->stopping_urbs && xfer->status != LIBUSB_TRANSFER_CANCELLED &&
	    xfer->status != LIBUSB_TRANSFER_NO_DEVICE && xfer->status != LIBUSB_TRANSFER_ERROR &&
	    xfer->status != LIBUSB_TRANSFER_STALL) {
		if (libusb_submit_transfer(xfer) == 0) {
			return;
		}
	}
	if (xfer->status == LIBUSB_TRANSFER_NO_DEVICE || xfer->status == LIBUSB_TRANSFER_STALL) {
		imu->urb_device_lost = true;
	}
	if (imu->urbs_in_flight > 0) {
		imu->urbs_in_flight--;
	}
}

static void
maybe_send_async_timesync_req(struct aura_usb_imu *imu, libusb_device_handle *dev)
{
	if (!imu->claimed_timesync || imu->stopping_urbs || imu->ts_req_busy || dev == NULL) {
		return;
	}
	uint64_t now_ns = os_monotonic_get_ns();
	if (now_ns < imu->next_ts_req_ns) {
		return;
	}

	if (imu->ts_out_req_urb == NULL) {
		imu->ts_out_req_urb = libusb_alloc_transfer(0);
		if (imu->ts_out_req_urb == NULL) {
			return;
		}
	}

	memset(imu->ts_out_req_buf, 0, sizeof(imu->ts_out_req_buf));
	uint32_t plen = 33;
	uint32_t mtype = AURA_MSG_TIMESYNC;
	int64_t t1 = (int64_t)aura_shared_to_lsr_clock_ns(imu->st, now_ns);
	memcpy(imu->ts_out_req_buf + 0, &plen, 4);
	memcpy(imu->ts_out_req_buf + 4, &mtype, 4);
	imu->ts_out_req_buf[8] = 1; // kind = 1 (SYNC_REQUEST)
	memcpy(imu->ts_out_req_buf + 9, &t1, 8);

	libusb_fill_interrupt_transfer(imu->ts_out_req_urb, dev, AURA_EP_TIMESYNC_OUT, imu->ts_out_req_buf, 41,
	                               aura_ts_out_req_cb, imu, 50);
	if (libusb_submit_transfer(imu->ts_out_req_urb) == 0) {
		imu->ts_req_busy = true;
		imu->urbs_in_flight++;
		// 25 ms burst during initial convergence (~0.5s), then 250 ms keepalive (20 x 250 ms = 5.0s,
		// beating X1's 7.50s NRRgbCameraSetHostTimeOffset=0 watchdog just like stock `frames_host`).
		uint64_t interval_ms = imu->timesync_converged ? 250 : 25;
		imu->next_ts_req_ns = now_ns + U_TIME_1MS_IN_NS * interval_ms;
	}
}

static void LIBUSB_CALL
aura_imu_urb_cb(struct libusb_transfer *xfer)
{
	struct aura_usb_imu *imu = (struct aura_usb_imu *)xfer->user_data;

	if (xfer->status == LIBUSB_TRANSFER_COMPLETED && xfer->actual_length >= 8 + AURA_IMU_SAMPLE_BYTES) {
		const uint8_t *buf = xfer->buffer;
		int len = xfer->actual_length;
		uint32_t plen = read_le32(buf + 0);
		uint32_t mtype = read_le32(buf + 4);
		if (mtype == AURA_MSG_IMU && plen == (uint32_t)(len - 8)) {
			if (!imu->logged_first_usb_imu) {
				imu->logged_first_usb_imu = true;
				U_LOG_IFL_I(imu->st->log_level,
				            "XREAL Aura: receiving live 2 kHz async USB IMU stream on EP 0x87 (%d B/pkt)",
				            len);
			}
			for (int off = 8; off + AURA_IMU_SAMPLE_BYTES <= len; off += AURA_IMU_SAMPLE_BYTES) {
				const uint8_t *s = buf + off;
				uint64_t host_sync_ts_ns = read_le64(s + 0x00);
				uint64_t glasses_ts_ns = read_le64(s + 0x08);
				if (host_sync_ts_ns > 0 && glasses_ts_ns > 0 && !imu->timesync_converged) {
					uint64_t now_lsr_ns = aura_shared_to_lsr_clock_ns(imu->st, os_monotonic_get_ns());
					int64_t sync_diff_ns = (int64_t)now_lsr_ns - (int64_t)host_sync_ts_ns;
					if (llabs(sync_diff_ns) < INT64_C(50000000) /* within 50 ms of session-zeroed LSR clock */) {
						mark_usb_timesync_converged(imu, "EP 0x87 host_sync_ts synced (<50 ms, session LSR clock)");
					}
				}
				struct xrt_vec3 raw_gyro = {
				    read_lef32(s + 0x1c),
				    read_lef32(s + 0x20),
				    read_lef32(s + 0x24),
				};
				struct xrt_vec3 raw_accel = {
				    read_lef32(s + 0x28),
				    read_lef32(s + 0x2c),
				    read_lef32(s + 0x30),
				};
				float temp_c = read_lef32(s + 0x40);
				uint32_t frame_id = read_le32(s + 0x48);
				if (imu->has_last_frame_id && frame_id > imu->last_frame_id + 1 &&
				    (frame_id - imu->last_frame_id) < 100000u) {
					uint32_t dropped = frame_id - imu->last_frame_id - 1u;
					os_mutex_lock(&imu->st->mutex);
					imu->st->usb_imu_dropped_frames += dropped;
					os_mutex_unlock(&imu->st->mutex);
				}
				imu->last_frame_id = frame_id;
				imu->has_last_frame_id = true;

				aura_shared_push_imu_sample(imu->st, host_sync_ts_ns, glasses_ts_ns, &raw_gyro,
				                            &raw_accel, temp_c, true /* from_usb */);
			}
		}
	}

	if (!imu->stopping_urbs && xfer->status != LIBUSB_TRANSFER_CANCELLED &&
	    xfer->status != LIBUSB_TRANSFER_NO_DEVICE && xfer->status != LIBUSB_TRANSFER_ERROR &&
	    xfer->status != LIBUSB_TRANSFER_STALL) {
		int rc = libusb_submit_transfer(xfer);
		if (rc == 0) {
			return;
		}
		if (rc == LIBUSB_ERROR_NO_DEVICE || rc == LIBUSB_ERROR_NOT_FOUND) {
			imu->urb_device_lost = true;
		}
	}

	if (xfer->status == LIBUSB_TRANSFER_NO_DEVICE || xfer->status == LIBUSB_TRANSFER_ERROR ||
	    xfer->status == LIBUSB_TRANSFER_STALL) {
		imu->urb_device_lost = true;
	}
	if (imu->urbs_in_flight > 0) {
		imu->urbs_in_flight--;
	}
}

static void LIBUSB_CALL
aura_uvc_urb_cb(struct libusb_transfer *xfer)
{
	struct aura_usb_imu *imu = (struct aura_usb_imu *)xfer->user_data;

	if (xfer->status == LIBUSB_TRANSFER_COMPLETED && xfer->actual_length >= 2) {
		const uint8_t *buf = xfer->buffer;
		int len = xfer->actual_length;
		uint8_t hdr_len = buf[0];
		uint8_t hdr_info = buf[1];

		if (hdr_len >= 2 && hdr_len <= 12 && len >= (int)hdr_len && (hdr_info & 0x80u) != 0) {
			uint8_t fid = (uint8_t)(hdr_info & 0x01u);
			bool eof = (hdr_info & 0x02u) != 0;
			bool err = (hdr_info & 0x40u) != 0;

			if (imu->uvc_has_fid && fid != imu->uvc_cur_fid) {
				if (!imu->uvc_frame_bad && imu->uvc_frame_len == AURA_UVC_FRAME_BYTES) {
					if (!imu->logged_first_uvc_frame) {
						imu->logged_first_uvc_frame = true;
						U_LOG_IFL_I(imu->st->log_level,
						            "XREAL Aura: receiving live 640x1026 Y8 stereo perception frames on EP 0x83!");
					}
					aura_shared_push_stereo_frame(imu->st, imu->uvc_frame_buf);
				} else if (imu->uvc_frame_len > 0) {
					os_mutex_lock(&imu->st->mutex);
					imu->st->uvc_bad_frames++;
					os_mutex_unlock(&imu->st->mutex);
				}
				imu->uvc_frame_len = 0;
				imu->uvc_frame_bad = false;
			}
			imu->uvc_cur_fid = fid;
			imu->uvc_has_fid = true;

			if (err) {
				imu->uvc_frame_bad = true;
			}

			size_t chunk = (size_t)(len - (int)hdr_len);
			if (chunk > 0) {
				if (imu->uvc_frame_len + chunk <= AURA_UVC_FRAME_BYTES) {
					memcpy(imu->uvc_frame_buf + imu->uvc_frame_len, buf + hdr_len, chunk);
					imu->uvc_frame_len += chunk;
				} else {
					imu->uvc_frame_bad = true;
				}
			}

			if (eof || len < (int)imu->uvc_max_payload) {
				if (!imu->uvc_frame_bad && imu->uvc_frame_len == AURA_UVC_FRAME_BYTES) {
					if (!imu->logged_first_uvc_frame) {
						imu->logged_first_uvc_frame = true;
						U_LOG_IFL_I(imu->st->log_level,
						            "XREAL Aura: receiving live 640x1026 Y8 stereo perception frames on EP 0x83!");
					}
					aura_shared_push_stereo_frame(imu->st, imu->uvc_frame_buf);
				} else if (imu->uvc_frame_len > 0) {
					os_mutex_lock(&imu->st->mutex);
					imu->st->uvc_bad_frames++;
					os_mutex_unlock(&imu->st->mutex);
				}
				imu->uvc_frame_len = 0;
				imu->uvc_frame_bad = false;
			}
		} else if (len > 0) {
			// Continuation packet if host XHCI ever split below dwMaxPayloadTransferSize
			size_t chunk = (size_t)len;
			if (imu->uvc_frame_len + chunk <= AURA_UVC_FRAME_BYTES) {
				memcpy(imu->uvc_frame_buf + imu->uvc_frame_len, buf, chunk);
				imu->uvc_frame_len += chunk;
			} else {
				imu->uvc_frame_bad = true;
			}
		}
	}

	if (!imu->stopping_urbs && xfer->status != LIBUSB_TRANSFER_CANCELLED &&
	    xfer->status != LIBUSB_TRANSFER_NO_DEVICE && xfer->status != LIBUSB_TRANSFER_ERROR &&
	    xfer->status != LIBUSB_TRANSFER_STALL) {
		if (libusb_submit_transfer(xfer) == 0) {
			return;
		}
	}
	if (xfer->status == LIBUSB_TRANSFER_NO_DEVICE) {
		imu->urb_device_lost = true;
	}
	if (imu->urbs_in_flight > 0) {
		imu->urbs_in_flight--;
	}
}

static bool
start_async_imu_urbs(struct aura_usb_imu *imu, libusb_device_handle *dev)
{
	if (imu->urbs_in_flight > 0) {
		return true;
	}
	imu->stopping_urbs = false;
	imu->urb_device_lost = false;
	imu->ts_req_busy = false;
	imu->ts_delay_busy = false;
	imu->next_ts_req_ns = 0;

	int submitted = 0;
	for (int i = 0; i < AURA_IMU_NUM_URBS; i++) {
		if (imu->urbs[i] == NULL) {
			imu->urbs[i] = libusb_alloc_transfer(0);
			if (imu->urbs[i] == NULL) {
				continue;
			}
		}
		libusb_fill_interrupt_transfer(imu->urbs[i], dev, AURA_EP_IMU_IN, imu->urb_bufs[i],
		                               AURA_IMU_URB_BUF_SIZE, aura_imu_urb_cb, imu, 0 /* unlimited */);
		int rc = libusb_submit_transfer(imu->urbs[i]);
		if (rc == 0) {
			imu->urbs_in_flight++;
			submitted++;
		} else if (rc == LIBUSB_ERROR_NO_DEVICE || rc == LIBUSB_ERROR_NOT_FOUND) {
			imu->urb_device_lost = true;
			break;
		}
	}

	if (submitted > 0 && imu->claimed_timesync) {
		if (imu->ts_in_urb == NULL) {
			imu->ts_in_urb = libusb_alloc_transfer(0);
		}
		if (imu->ts_in_urb != NULL) {
			libusb_fill_interrupt_transfer(imu->ts_in_urb, dev, AURA_EP_TIMESYNC_IN, imu->ts_in_buf,
			                               sizeof(imu->ts_in_buf), aura_ts_in_cb, imu, 0 /* unlimited */);
			if (libusb_submit_transfer(imu->ts_in_urb) == 0) {
				imu->urbs_in_flight++;
			}
		}
	}

	if (submitted > 0 && imu->claimed_uvc_stream && imu->uvc_max_payload >= 4096u) {
		for (int i = 0; i < AURA_UVC_NUM_URBS; i++) {
			if (imu->uvc_urb_bufs[i] == NULL) {
				imu->uvc_urb_bufs[i] = (uint8_t *)malloc(imu->uvc_max_payload);
			}
			if (imu->uvc_urbs[i] == NULL) {
				imu->uvc_urbs[i] = libusb_alloc_transfer(0);
			}
			if (imu->uvc_urb_bufs[i] == NULL || imu->uvc_urbs[i] == NULL) {
				continue;
			}
			libusb_fill_bulk_transfer(imu->uvc_urbs[i], dev, AURA_EP_UVC_IN, imu->uvc_urb_bufs[i],
			                          (int)imu->uvc_max_payload, aura_uvc_urb_cb, imu, 0 /* unlimited */);
			if (libusb_submit_transfer(imu->uvc_urbs[i]) == 0) {
				imu->urbs_in_flight++;
			}
		}
	}
	return submitted > 0;
}

static void
stop_and_drain_async_imu_urbs(struct aura_usb_imu *imu)
{
	imu->stopping_urbs = true;
	for (int i = 0; i < AURA_IMU_NUM_URBS; i++) {
		if (imu->urbs[i] != NULL) {
			(void)libusb_cancel_transfer(imu->urbs[i]);
		}
	}
	for (int i = 0; i < AURA_UVC_NUM_URBS; i++) {
		if (imu->uvc_urbs[i] != NULL) {
			(void)libusb_cancel_transfer(imu->uvc_urbs[i]);
		}
	}
	if (imu->ts_in_urb != NULL) {
		(void)libusb_cancel_transfer(imu->ts_in_urb);
	}
	if (imu->ts_out_req_urb != NULL && imu->ts_req_busy) {
		(void)libusb_cancel_transfer(imu->ts_out_req_urb);
	}
	if (imu->ts_out_delay_urb != NULL && imu->ts_delay_busy) {
		(void)libusb_cancel_transfer(imu->ts_out_delay_urb);
	}
	for (int attempt = 0; attempt < 25 && imu->urbs_in_flight > 0; attempt++) {
		struct timeval tv = {.tv_sec = 0, .tv_usec = 10000};
		(void)libusb_handle_events_timeout_completed(imu->ctx, &tv, NULL);
	}
	imu->urbs_in_flight = 0;
	imu->ts_req_busy = false;
	imu->ts_delay_busy = false;
	for (int i = 0; i < AURA_IMU_NUM_URBS; i++) {
		if (imu->urbs[i] != NULL) {
			libusb_free_transfer(imu->urbs[i]);
			imu->urbs[i] = NULL;
		}
	}
	for (int i = 0; i < AURA_UVC_NUM_URBS; i++) {
		if (imu->uvc_urbs[i] != NULL) {
			libusb_free_transfer(imu->uvc_urbs[i]);
			imu->uvc_urbs[i] = NULL;
		}
		if (imu->uvc_urb_bufs[i] != NULL) {
			free(imu->uvc_urb_bufs[i]);
			imu->uvc_urb_bufs[i] = NULL;
		}
	}
	if (imu->ts_in_urb != NULL) {
		libusb_free_transfer(imu->ts_in_urb);
		imu->ts_in_urb = NULL;
	}
	if (imu->ts_out_req_urb != NULL) {
		libusb_free_transfer(imu->ts_out_req_urb);
		imu->ts_out_req_urb = NULL;
	}
	if (imu->ts_out_delay_urb != NULL) {
		libusb_free_transfer(imu->ts_out_delay_urb);
		imu->ts_out_delay_urb = NULL;
	}
}

static void *
aura_usb_imu_thread(void *ptr)
{
	struct aura_usb_imu *imu = (struct aura_usb_imu *)ptr;
#ifdef XRT_OS_OSX
	(void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif

	os_thread_helper_lock(&imu->oth);
	while (os_thread_helper_is_running_locked(&imu->oth)) {
		os_thread_helper_unlock(&imu->oth);

		bool do_rebounce = false;
		os_mutex_lock(&imu->st->mutex);
		if (imu->st->request_shielded_rebounce) {
			imu->st->request_shielded_rebounce = false;
			imu->st->rebounce_in_progress = true;
			imu->st->usb_timesync_converged = false;
			imu->st->lsr_valid_frames_encoded = 0;
			imu->st->last_encoded_lsr_ts_ns = 0;
			imu->st->has_latest_imu_pose = false;
			do_rebounce = true;
		}
		os_mutex_unlock(&imu->st->mutex);

		if (do_rebounce && debug_get_bool_option_aura_auto_knock()) {
			U_LOG_IFL_I(imu->st->log_level,
			            "XREAL Aura: performing one-time shielded Halo reset to clear prior macOS menu-bar LSR state...");
			stop_and_drain_async_imu_urbs(imu);
			close_aura_usb_interfaces(imu);
			bool bounced_ok = try_auto_knock_into_halo_mode(imu->st, imu->ctx, imu->st->log_level);
			os_mutex_lock(&imu->st->mutex);
			if (bounced_ok) {
				imu->st->boot_was_shielded = true;
			}
			imu->st->rebounce_in_progress = false;
			os_mutex_unlock(&imu->st->mutex);
			imu->logged_first_usb_imu = false;
		} else if (do_rebounce) {
			os_mutex_lock(&imu->st->mutex);
			imu->st->rebounce_in_progress = false;
			os_mutex_unlock(&imu->st->mutex);
		}

		if (!open_aura_usb_interfaces(imu)) {
			os_nanosleep(U_TIME_1MS_IN_NS * 250);
			os_thread_helper_lock(&imu->oth);
			continue;
		}

		libusb_device_handle *dev = NULL;
		os_mutex_lock(&imu->dev_mutex);
		if (imu->dev != NULL && !imu->closing_dev && imu->claimed_imu) {
			dev = imu->dev;
			imu->active_io++;
		}
		os_mutex_unlock(&imu->dev_mutex);
		if (dev == NULL) {
			os_nanosleep(U_TIME_1MS_IN_NS * 20);
			os_thread_helper_lock(&imu->oth);
			continue;
		}

		bool ok = start_async_imu_urbs(imu, dev);
		if (ok && !imu->urb_device_lost) {
			maybe_send_async_timesync_req(imu, dev);
			struct timeval tv = {.tv_sec = 0, .tv_usec = 15000};
			(void)libusb_handle_events_timeout_completed(imu->ctx, &tv, NULL);
		}

		bool lost = (!ok || imu->urb_device_lost);
		if (lost) {
			stop_and_drain_async_imu_urbs(imu);
		}

		os_mutex_lock(&imu->dev_mutex);
		imu->active_io--;
		os_mutex_unlock(&imu->dev_mutex);

		if (lost) {
			close_aura_usb_interfaces(imu);
			os_nanosleep(U_TIME_1MS_IN_NS * 100);
		}

		os_thread_helper_lock(&imu->oth);
	}
	os_thread_helper_unlock(&imu->oth);

	stop_and_drain_async_imu_urbs(imu);
	return NULL;
}

struct aura_usb_imu *
aura_usb_imu_start(struct aura_shared_state *st)
{
	struct aura_usb_imu *imu = U_TYPED_CALLOC(struct aura_usb_imu);
	imu->st = st;
	os_mutex_init(&imu->dev_mutex);
	if (libusb_init(&imu->ctx) != 0) {
		os_mutex_destroy(&imu->dev_mutex);
		free(imu);
		return NULL;
	}

	// Perform initial synchronous check/knock so CDC-NCM & DP 3840x1200 are ready right away!
	(void)open_aura_usb_interfaces(imu);

	os_thread_helper_init(&imu->oth);
	if (os_thread_helper_start(&imu->oth, aura_usb_imu_thread, imu) != 0) {
		close_aura_usb_interfaces(imu);
		os_thread_helper_destroy(&imu->oth);
		libusb_exit(imu->ctx);
		os_mutex_destroy(&imu->dev_mutex);
		free(imu);
		return NULL;
	}

	return imu;
}

void
aura_usb_imu_stop(struct aura_usb_imu *imu)
{
	if (imu == NULL) {
		return;
	}
	os_thread_helper_stop_and_wait(&imu->oth);
	os_thread_helper_destroy(&imu->oth);
	close_aura_usb_interfaces(imu);
	if (imu->ctx != NULL) {
		libusb_exit(imu->ctx);
		imu->ctx = NULL;
	}
	os_mutex_destroy(&imu->dev_mutex);
	free(imu);
}
