// Copyright 2026, Collabora, Ltd. & contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unprivileged macOS `IOUSBHostInterface` UVC 1.00 bulk perception camera
 *         (`Interface 3/4`, `EP 0x83`, `640x1026` Y8 @ 30/60 Hz) streamer for
 *         XREAL Aura (`3318:043a`).
 *
 * On macOS 12+, `UVCAssistant` automatically opens every `bInterfaceClass == 0x0e`
 * interface ~20-30 ms after USB enumeration even though it ignores `'Y8  '` and
 * exposes no CoreMediaIO stream for the perception cameras. By registering an
 * `IONotificationPortRef` (`kIOFirstPublishNotification`) on a high-QoS thread
 * (and issuing a lightweight unprivileged `USBDeviceReEnumerate(dev, 0)` if
 * `UVCAssistant` already claimed Interface 3/4 prior to launch), we claim
 * ONLY Interface 3 & 4 via `IOUSBHostObjectInitOptionsNone` with zero root/suid
 * privileges while leaving `en21` (CDC-NCM TLS 1.3 gRPC), Interface 7/8 (2 kHz
 * `libusb` IMU + time-sync), and Interface 12 (`IOHID` buttons) untouched.
 */

#import "uvc/aura_uvc_stream.h"

#import <IOKit/IOCFPlugIn.h>
#import <IOKit/usb/IOUSBLib.h>

#include "aura_internal.h"
#include "aura_interface.h"

#include "os/os_threading.h"
#include "os/os_time.h"
#include "util/u_debug.h"
#include "util/u_logging.h"
#include "util/u_misc.h"

#include <dispatch/dispatch.h>
#include <pthread/qos.h>

DEBUG_GET_ONCE_NUM_OPTION(aura_cam_fps_macos, "AURA_CAM_FPS", 30)

struct aura_uvc_macos
{
	struct aura_shared_state *st;
	struct os_thread_helper oth;
	dispatch_semaphore_t ready_sem;
	CFRunLoopRef run_loop;

	IONotificationPortRef notify_port;
	io_iterator_t publish_iter;

	IOUSBHostInterface *pending_if_ctrl;
	IOUSBHostInterface *pending_if_stream;
	struct aura_uvc_iohost active_ctx;
	bool stream_configured;
	bool logged_first_frame;
	bool tried_fallback_reenum;
	int fps;
};

static bool
is_uvc_paused_for_rebounce(struct aura_uvc_macos *uvc)
{
	bool paused = false;
	os_mutex_lock(&uvc->st->mutex);
	paused = (uvc->st->shutting_down || uvc->st->request_shielded_rebounce || uvc->st->rebounce_in_progress);
	os_mutex_unlock(&uvc->st->mutex);
	return paused;
}

static bool
is_x1_imu_stream_ready(struct aura_uvc_macos *uvc)
{
	// On a cold `Gaid` boot of X1, `g_uvc` comes up ~1.5s before `NRPerception` & `frames_grpc_server`
	// finish opening the ICM-45686 IMU stream. We still claim `IOUSBHostInterface` immediately on
	// `kIOFirstPublishNotification` (zero USB traffic, blocking `UVCAssistant`), and wait until the
	// first IMU sample arrives before issuing `VS_PROBE_CONTROL` / `VS_COMMIT_CONTROL`.
	bool ready = false;
	os_mutex_lock(&uvc->st->mutex);
	ready = (uvc->st->usb_imu_samples > 0 || uvc->st->grpc_imu_samples > 0);
	os_mutex_unlock(&uvc->st->mutex);
	return ready;
}

static bool
trigger_unprivileged_usb_reenumerate(enum u_logging_level log_level)
{
	CFMutableDictionaryRef dict = IOServiceMatching(kIOUSBDeviceClassName);
	if (dict == NULL) {
		return false;
	}
	io_iterator_t iter = IO_OBJECT_NULL;
	if (IOServiceGetMatchingServices(kIOMainPortDefault, dict, &iter) != KERN_SUCCESS) {
		return false;
	}

	io_service_t dev_svc = IO_OBJECT_NULL;
	bool ok = false;
	while ((dev_svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
		CFNumberRef vid_ref =
		    (CFNumberRef)IORegistryEntryCreateCFProperty(dev_svc, CFSTR("idVendor"), kCFAllocatorDefault, 0);
		CFNumberRef pid_ref =
		    (CFNumberRef)IORegistryEntryCreateCFProperty(dev_svc, CFSTR("idProduct"), kCFAllocatorDefault, 0);
		int vid = 0;
		int pid = 0;
		if (vid_ref != NULL) {
			CFNumberGetValue(vid_ref, kCFNumberIntType, &vid);
			CFRelease(vid_ref);
		}
		if (pid_ref != NULL) {
			CFNumberGetValue(pid_ref, kCFNumberIntType, &pid);
			CFRelease(pid_ref);
		}

		if (vid == AURA_UVC_VID && pid == AURA_UVC_PID) {
			IOCFPlugInInterface **plug = NULL;
			SInt32 score = 0;
			if (IOCreatePlugInInterfaceForService(dev_svc, kIOUSBDeviceUserClientTypeID,
			                                      kIOCFPlugInInterfaceID, &plug,
			                                      &score) == kIOReturnSuccess &&
			    plug != NULL) {
				IOUSBDeviceInterface187 **dev = NULL;
				if ((*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID187),
				                            (LPVOID *)&dev) == S_OK &&
				    dev != NULL) {
					IOReturn kr_open = (*dev)->USBDeviceOpenSeize(dev);
					IOReturn kr_reenum = (*dev)->USBDeviceReEnumerate(dev, 0);
					if (kr_open == kIOReturnSuccess && kr_reenum != kIOReturnSuccess) {
						(*dev)->USBDeviceClose(dev);
					}
					(*dev)->Release(dev);
					ok = (kr_reenum == kIOReturnSuccess);
					if (ok) {
						U_LOG_IFL_I(log_level,
						            "XREAL Aura: triggered unprivileged USB re-enumeration to claim "
						            "perception UVC Interface 3/4 ahead of UVCAssistant");
					}
				}
				(*plug)->Release(plug);
			}
			IOObjectRelease(dev_svc);
			break;
		}
		IOObjectRelease(dev_svc);
	}
	IOObjectRelease(iter);
	return ok;
}

static void
on_uvc_stereo_frame(void *user, const uint8_t *frame_640x1026)
{
	struct aura_uvc_macos *uvc = (struct aura_uvc_macos *)user;
	if (!uvc->logged_first_frame) {
		uvc->logged_first_frame = true;
		U_LOG_IFL_I(uvc->st->log_level,
		            "XREAL Aura: receiving live 640x1026 Y8 stereo perception frames on EP 0x83 (%d Hz)!",
		            uvc->fps);
	}
	aura_shared_push_stereo_frame(uvc->st, frame_640x1026);
}

static void
close_active_uvc_iohost_only(struct aura_uvc_macos *uvc)
{
	if (uvc->stream_configured) {
		aura_uvc_iohost_close(&uvc->active_ctx);
		uvc->stream_configured = false;
	}
}

static void
stop_active_uvc_stream(struct aura_uvc_macos *uvc)
{
	close_active_uvc_iohost_only(uvc);
	if (uvc->pending_if_stream != nil) {
		[uvc->pending_if_stream destroy];
		uvc->pending_if_stream = nil;
	}
	if (uvc->pending_if_ctrl != nil) {
		[uvc->pending_if_ctrl destroy];
		uvc->pending_if_ctrl = nil;
	}
}

static bool
start_uvc_stream_from_claimed_interfaces(struct aura_uvc_macos *uvc)
{
	if (uvc->stream_configured || uvc->pending_if_stream == nil) {
		return uvc->stream_configured;
	}

	struct aura_uvc_iohost *ctx = &uvc->active_ctx;
	ctx->if_ctrl = uvc->pending_if_ctrl;
	ctx->if_stream = uvc->pending_if_stream;
	uvc->pending_if_ctrl = nil;
	uvc->pending_if_stream = nil;

	ctx->pipe = nil;
	for (int i = 0; i < AURA_UVC_PIPE_SLOTS; i++) {
		ctx->bufs[i] = nil;
	}
	ctx->max_payload = 0;
	ctx->stopping = false;
	ctx->device_lost = false;
	ctx->cur_fid = 0;
	ctx->has_fid = false;
	ctx->frame_bad = false;
	ctx->frame_len = 0;
	ctx->frame_buf = (uint8_t *)malloc(AURA_UVC_RAW_FRAME_BYTES);
	ctx->on_frame = on_uvc_stereo_frame;
	ctx->on_frame_user = uvc;

	if (ctx->frame_buf == NULL) {
		aura_uvc_iohost_close(ctx);
		return false;
	}

	uint8_t ctrl[26];
	memset(ctrl, 0, sizeof(ctrl));
	uint32_t interval_100ns = (uvc->fps >= 60) ? 166666u : 333333u;
	ctrl[2] = 1; // bFormatIndex = 1 ('Y8  ')
	ctrl[3] = 1; // bFrameIndex  = 1 (640x1026)
	memcpy(ctrl + 4, &interval_100ns, 4);

	NSMutableData *probe = [NSMutableData dataWithBytes:ctrl length:sizeof(ctrl)];
	IOUSBDeviceRequest set_probe = {
	    .bmRequestType = 0x21,
	    .bRequest = 0x01, // UVC_SET_CUR
	    .wValue = 0x0100, // VS_PROBE_CONTROL << 8
	    .wIndex = AURA_UVC_IFACE_STREAM,
	    .wLength = sizeof(ctrl),
	};
	NSUInteger xfer = 0;
	NSError *io_err = nil;
	if (![ctx->if_stream sendDeviceRequest:set_probe
	                                  data:probe
	                      bytesTransferred:&xfer
	                     completionTimeout:1.0
	                                 error:&io_err]) {
		U_LOG_IFL_W(uvc->st->log_level, "XREAL Aura: UVC VS_PROBE_CONTROL SET_CUR failed");
		aura_uvc_iohost_close(ctx);
		return false;
	}

	IOUSBDeviceRequest get_probe = set_probe;
	get_probe.bmRequestType = 0xA1;
	get_probe.bRequest = 0x81; // UVC_GET_CUR
	NSMutableData *cur_probe = [NSMutableData dataWithLength:sizeof(ctrl)];
	if ([ctx->if_stream sendDeviceRequest:get_probe
	                                 data:cur_probe
	                     bytesTransferred:&xfer
	                    completionTimeout:1.0
	                                error:&io_err] &&
	    xfer >= 26) {
		probe = cur_probe;
		uint8_t *p = (uint8_t *)probe.mutableBytes;
		p[2] = 1;
		p[3] = 1;
		memcpy(p + 4, &interval_100ns, 4);
	}

	const uint8_t *negotiated = (const uint8_t *)probe.bytes;
	uint32_t max_payload = 0;
	memcpy(&max_payload, negotiated + 22, 4);
	if (max_payload < 4096u || max_payload > (1024u * 1024u)) {
		max_payload = 262144u; // X1 f_uvc default (256 KiB)
	}
	ctx->max_payload = max_payload;

	IOUSBDeviceRequest set_commit = set_probe;
	set_commit.wValue = 0x0200; // VS_COMMIT_CONTROL << 8
	if (![ctx->if_stream sendDeviceRequest:set_commit
	                                  data:probe
	                      bytesTransferred:&xfer
	                     completionTimeout:1.0
	                                 error:&io_err]) {
		U_LOG_IFL_W(uvc->st->log_level, "XREAL Aura: UVC VS_COMMIT_CONTROL SET_CUR failed");
		aura_uvc_iohost_close(ctx);
		return false;
	}

	ctx->pipe = [ctx->if_stream copyPipeWithAddress:AURA_UVC_EP_BULK_IN error:&io_err];
	if (ctx->pipe == nil) {
		U_LOG_IFL_W(uvc->st->log_level, "XREAL Aura: failed to open UVC perception bulk pipe EP 0x83");
		aura_uvc_iohost_close(ctx);
		return false;
	}
	[ctx->pipe clearStallWithError:nil];

	for (int i = 0; i < AURA_UVC_PIPE_SLOTS; i++) {
		ctx->bufs[i] = [ctx->if_stream ioDataWithCapacity:ctx->max_payload error:nil];
		if (ctx->bufs[i] == nil) {
			ctx->bufs[i] = [NSMutableData dataWithLength:ctx->max_payload];
		}
		aura_uvc_iohost_enqueue_slot(ctx, i);
	}

	uvc->stream_configured = true;
	U_LOG_IFL_I(uvc->st->log_level,
	            "XREAL Aura: configured UVC perception stereo camera (iface 3/4, EP 0x83, 640x1026 Y8 @ %d Hz, "
	            "max_payload=%u B)",
	            uvc->fps, ctx->max_payload);
	return true;
}

static void
drain_publish_iterator(struct aura_uvc_macos *uvc, io_iterator_t iter, bool claim_interfaces)
{
	io_service_t svc = IO_OBJECT_NULL;
	while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
		if (!claim_interfaces) {
			IOObjectRelease(svc);
			continue;
		}
		CFNumberRef ifn_ref =
		    (CFNumberRef)IORegistryEntryCreateCFProperty(svc, CFSTR("bInterfaceNumber"), kCFAllocatorDefault, 0);
		CFNumberRef cls_ref =
		    (CFNumberRef)IORegistryEntryCreateCFProperty(svc, CFSTR("bInterfaceClass"), kCFAllocatorDefault, 0);
		int ifn = -1;
		int cls = -1;
		if (ifn_ref != NULL) {
			CFNumberGetValue(ifn_ref, kCFNumberIntType, &ifn);
			CFRelease(ifn_ref);
		}
		if (cls_ref != NULL) {
			CFNumberGetValue(cls_ref, kCFNumberIntType, &cls);
			CFRelease(cls_ref);
		}

		if (cls == 14 /* USB_CLASS_VIDEO */ &&
		    (ifn == AURA_UVC_IFACE_CTRL || ifn == AURA_UVC_IFACE_STREAM)) {
			CFNumberRef vid_ref = (CFNumberRef)IORegistryEntrySearchCFProperty(
			    svc, kIOServicePlane, CFSTR("idVendor"), kCFAllocatorDefault,
			    kIORegistryIterateRecursively | kIORegistryIterateParents);
			CFNumberRef pid_ref = (CFNumberRef)IORegistryEntrySearchCFProperty(
			    svc, kIOServicePlane, CFSTR("idProduct"), kCFAllocatorDefault,
			    kIORegistryIterateRecursively | kIORegistryIterateParents);
			int vid = 0;
			int pid = 0;
			if (vid_ref != NULL) {
				CFNumberGetValue(vid_ref, kCFNumberIntType, &vid);
				CFRelease(vid_ref);
			}
			if (pid_ref != NULL) {
				CFNumberGetValue(pid_ref, kCFNumberIntType, &pid);
				CFRelease(pid_ref);
			}

			if (vid == AURA_UVC_VID && pid == AURA_UVC_PID) {
				if (uvc->stream_configured) {
					// A fresh USB re-enumeration just published Interface 3/4; tear down
					// the stale pre-bounce stream immediately so we beat UVCAssistant!
					close_active_uvc_iohost_only(uvc);
				}
				NSError *err = nil;
				IOUSBHostInterface *h =
				    [[IOUSBHostInterface alloc] initWithIOService:svc
				                                          options:IOUSBHostObjectInitOptionsNone
				                                            queue:nil
				                                            error:&err
				                                  interestHandler:nil];
				if (h != nil) {
					if (ifn == AURA_UVC_IFACE_CTRL) {
						if (uvc->pending_if_ctrl != nil) {
							[uvc->pending_if_ctrl destroy];
						}
						uvc->pending_if_ctrl = h;
					} else if (ifn == AURA_UVC_IFACE_STREAM) {
						if (uvc->pending_if_stream != nil) {
							[uvc->pending_if_stream destroy];
						}
						uvc->pending_if_stream = h;
					}
				}
			}
		}
		IOObjectRelease(svc);
	}
}

static void
on_iousbhost_interface_published(void *refcon, io_iterator_t iter)
{
	struct aura_uvc_macos *uvc = (struct aura_uvc_macos *)refcon;
	@autoreleasepool {
		drain_publish_iterator(uvc, iter, true /* claim_interfaces */);
	}
}

static void *
aura_uvc_macos_thread(void *ptr)
{
	struct aura_uvc_macos *uvc = (struct aura_uvc_macos *)ptr;
	(void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

	@autoreleasepool {
		bool expect_clean_boot_bounce = uvc->st->hw_lsr_enabled;
		uvc->run_loop = CFRunLoopGetCurrent();
		uvc->notify_port = IONotificationPortCreate(kIOMainPortDefault);
		if (uvc->notify_port != NULL) {
			CFRunLoopAddSource(uvc->run_loop, IONotificationPortGetRunLoopSource(uvc->notify_port),
			                   kCFRunLoopDefaultMode);
			IOServiceAddMatchingNotification(uvc->notify_port, kIOFirstPublishNotification,
			                                 IOServiceMatching("IOUSBHostInterface"),
			                                 on_iousbhost_interface_published, uvc, &uvc->publish_iter);
			// Arm the iterator; if `hw_lsr_enabled` is about to bounce the port via `aura_knock`,
			// don't open the pre-bounce interfaces that are about to reset.
			drain_publish_iterator(uvc, uvc->publish_iter, !expect_clean_boot_bounce);
		}

		// If hardware LSR won't bounce via `aura_knock` and Interface 4 is already present but held
		// by `UVCAssistant`, re-enumerate right now BEFORE `aura_usb_imu_start` opens Interface 7/8!
		if (!uvc->st->hw_lsr_enabled && uvc->pending_if_stream == nil) {
			io_service_t existing4 = aura_uvc_find_iousbhost_iface(AURA_UVC_IFACE_STREAM);
			if (existing4 != IO_OBJECT_NULL) {
				IOObjectRelease(existing4);
				uvc->tried_fallback_reenum = true;
				if (trigger_unprivileged_usb_reenumerate(uvc->st->log_level)) {
					for (int i = 0; i < 40 && uvc->pending_if_stream == nil; i++) {
						CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.025, false);
					}
				}
			}
		}

		dispatch_semaphore_signal(uvc->ready_sem);

		uint64_t boot_ns = os_monotonic_get_ns();

		os_thread_helper_lock(&uvc->oth);
		while (os_thread_helper_is_running_locked(&uvc->oth)) {
			os_thread_helper_unlock(&uvc->oth);

			@autoreleasepool {
				CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.025, false);

				if (is_uvc_paused_for_rebounce(uvc)) {
					close_active_uvc_iohost_only(uvc);
				} else {
					if (uvc->stream_configured && uvc->active_ctx.device_lost) {
						close_active_uvc_iohost_only(uvc);
					}
					if (!uvc->stream_configured && uvc->pending_if_stream != nil &&
					    is_x1_imu_stream_ready(uvc)) {
						(void)start_uvc_stream_from_claimed_interfaces(uvc);
					}
					// Fallback if `AURA_HW_LSR=1` skipped clean-boot knock (`AURA_LSR_CLEAN_BOOT=0`)
					// and `UVCAssistant` was already holding Interface 4:
					if (!uvc->stream_configured && uvc->pending_if_stream == nil &&
					    !uvc->tried_fallback_reenum &&
					    (os_monotonic_get_ns() - boot_ns) > UINT64_C(2000000000)) {
						io_service_t s4 = aura_uvc_find_iousbhost_iface(AURA_UVC_IFACE_STREAM);
						if (s4 != IO_OBJECT_NULL) {
							IOObjectRelease(s4);
							uvc->tried_fallback_reenum = true;
							(void)trigger_unprivileged_usb_reenumerate(uvc->st->log_level);
						}
					}
				}
			}

			os_thread_helper_lock(&uvc->oth);
		}
		os_thread_helper_unlock(&uvc->oth);

		stop_active_uvc_stream(uvc);
		if (uvc->publish_iter != IO_OBJECT_NULL) {
			IOObjectRelease(uvc->publish_iter);
			uvc->publish_iter = IO_OBJECT_NULL;
		}
		if (uvc->notify_port != NULL) {
			IONotificationPortDestroy(uvc->notify_port);
			uvc->notify_port = NULL;
		}
		uvc->run_loop = NULL;
	}
	return NULL;
}

struct aura_uvc_macos *
aura_uvc_macos_start(struct aura_shared_state *st)
{
	if (st == NULL || (!st->slam_wanted && !st->hand_tracking_wanted)) {
		return NULL;
	}

	struct aura_uvc_macos *uvc = U_TYPED_CALLOC(struct aura_uvc_macos);
	uvc->st = st;
	uvc->fps = ((int)debug_get_num_option_aura_cam_fps_macos() >= 60) ? 60 : 30;
	uvc->ready_sem = dispatch_semaphore_create(0);

	os_thread_helper_init(&uvc->oth);
	if (os_thread_helper_start(&uvc->oth, aura_uvc_macos_thread, uvc) != 0) {
		os_thread_helper_destroy(&uvc->oth);
		free(uvc);
		return NULL;
	}

	// Wait until `kIOFirstPublishNotification` (and any pre-IMU `USBDeviceReEnumerate`) is armed!
	(void)dispatch_semaphore_wait(uvc->ready_sem, dispatch_time(DISPATCH_TIME_NOW, 3LL * NSEC_PER_SEC));
	return uvc;
}

void
aura_uvc_macos_stop(struct aura_uvc_macos *uvc)
{
	if (uvc == NULL) {
		return;
	}
	os_thread_helper_lock(&uvc->oth);
	CFRunLoopRef rl = uvc->run_loop;
	if (rl != NULL) {
		CFRunLoopWakeUp(rl);
	}
	os_thread_helper_unlock(&uvc->oth);

	os_thread_helper_stop_and_wait(&uvc->oth);
	os_thread_helper_destroy(&uvc->oth);
	free(uvc);
}
