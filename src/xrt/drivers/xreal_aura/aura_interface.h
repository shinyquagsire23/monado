// Copyright 2026, XREAL Aura macOS OpenXR Port Contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Public interface to the XREAL Aura (`3318:043a`) HMD + button driver.
 * @ingroup drv_xreal_aura
 */

#pragma once

#include "xrt/xrt_device.h"
#include "xrt/xrt_frame.h"
#include "xrt/xrt_prober.h"
#include "util/u_logging.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XREAL_AURA_VID 0x3318
#define XREAL_AURA_PID 0x043a

//! Width in pixels of the top-left `(x=0..1279, y=0)` LSR pose metadata bar (`160 bytes * 8 bits`).
#define XREAL_AURA_LSR_PIXEL_WIDTH 1280

/*!
 * Return true if `xdev` is an XREAL Aura HMD (`drv_xreal_aura`).
 */
bool
xreal_aura_is_aura_hmd(struct xrt_device *xdev);

/*!
 * Return true if `xdev` is an XREAL Aura HMD running with on-glasses hardware
 * Late-Stage Reprojection (`LSR_LOCATION_FRAMES` + `LSR_TRANSPORT_PIXELS`).
 */
bool
xreal_aura_hmd_uses_hw_lsr(struct xrt_device *xdev);

/*!
 * Encode the 160-byte `RemoteLsrPoseData` (`old_format` + `legacy_crc32c`) for
 * the current rendered stereo frame into `1280` opaque black/white RGBA8/BGRA8
 * pixels (`0xFF000000` / `0xFFFFFFFF`) to be copied to `(x=0..1279, y=0)` of
 * the `3840x1200` swapchain image.
 */
bool
xreal_aura_hmd_encode_lsr_pixels(struct xrt_device *xdev,
                                 const struct xrt_pose *render_head_pose,
                                 const struct xrt_fov fovs[2],
                                 int64_t predicted_display_time_ns,
                                 uint32_t out_pixels[XREAL_AURA_LSR_PIXEL_WIDTH]);

/*!
 * Create the XREAL Aura system builder (registered before `xreal_air`).
 */
struct xrt_builder *
xreal_aura_builder_create(void);

/*!
 * Return true if an XREAL Aura (`3318:043a`) is attached either on USB (`libusb`)
 * or on an Apple Silicon USB-C PD port (`aura_knock list` Discover Identity VDO),
 * even before the 13-interface Halo USB gadget has enumerated.
 */
bool
xreal_aura_is_present(enum u_logging_level log_level);

/*!
 * Create the XREAL Aura HMD (`XRT_DEVICE_VIVE_PRO`) and companion left/right
 * controller devices (`XRT_DEVICE_TOUCH_CONTROLLER`) sharing the live TLS 1.3
 * `Frames` gRPC control channel, 2 kHz USB IMU stream, OLED burn-in safety
 * gate, factory `FORMAT_V1_CBC` distortion meshes, and physical temple buttons.
 */
int
xreal_aura_create_devices(struct xrt_frame_context *xfctx,
                          enum u_logging_level log_level,
                          struct xrt_device **out_hmd,
                          struct xrt_device **out_left_ctrl,
                          struct xrt_device **out_right_ctrl,
                          struct xrt_device **out_ht_left,
                          struct xrt_device **out_ht_right);

#ifdef __cplusplus
}
#endif
