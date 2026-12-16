// Copyright 2026, Collabora, Ltd. & contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  macOS IOUSBHostInterface UVC 1.00 bulk perception camera (`EP 0x83`,
 *         `640x1026` Y8 @ 30/60 Hz) streamer for XREAL Aura (`3318:043a`).
 *
 * Uses `IOUSBHostObjectInitOptionsDeviceSeize` on ONLY Interface 3 & 4 so
 * macOS's `UVCAssistant` (which claims all `bInterfaceClass == 0x0e` interfaces
 * under UID `_cmiodalassistants` despite ignoring `'Y8  '`) releases the
 * perception camera without disturbing Interface 5/6 (`AppleUSBNCMData` CDC-NCM
 * IPv6 TLS 1.3 gRPC), Interface 7/8 (2 kHz `libusb` IMU + time-sync), or
 * Interface 12 (`IOHID` Consumer Control temple buttons).
 */

#pragma once

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOUSBHost/IOUSBHost.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define AURA_UVC_VID 0x3318
#define AURA_UVC_PID 0x043a
#define AURA_UVC_IFACE_CTRL 3
#define AURA_UVC_IFACE_STREAM 4
#define AURA_UVC_EP_BULK_IN 0x83
#define AURA_UVC_RAW_FRAME_BYTES (640u * 1026u)
#define AURA_UVC_PIPE_SLOTS 4
#define AURA_UVC_PIPE_MAGIC 0x41555643u /* 'AUVC' */

struct aura_uvc_pipe_hdr
{
	uint32_t magic;
	uint32_t length;
};

typedef void (*aura_uvc_frame_cb_t)(void *user, const uint8_t *frame_640x1026);

enum aura_uvc_open_result
{
	AURA_UVC_OPEN_OK = 0,
	AURA_UVC_OPEN_NOT_FOUND = -1,
	AURA_UVC_OPEN_NOT_PRIVILEGED = -2,
	AURA_UVC_OPEN_IO_ERROR = -3,
};

struct aura_uvc_iohost
{
	IOUSBHostInterface *if_ctrl;
	IOUSBHostInterface *if_stream;
	IOUSBHostPipe *pipe;
	NSMutableData *bufs[AURA_UVC_PIPE_SLOTS];
	uint32_t max_payload;

	volatile bool stopping;
	volatile bool device_lost;

	uint8_t cur_fid;
	bool has_fid;
	bool frame_bad;
	size_t frame_len;
	uint8_t *frame_buf;

	aura_uvc_frame_cb_t on_frame;
	void *on_frame_user;
};

static inline io_service_t
aura_uvc_find_iousbhost_iface(int target_iface_num)
{
	io_iterator_t iter = IO_OBJECT_NULL;
	if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostInterface"), &iter) !=
	    KERN_SUCCESS) {
		return IO_OBJECT_NULL;
	}

	io_service_t svc = IO_OBJECT_NULL;
	io_service_t found = IO_OBJECT_NULL;
	while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
		CFNumberRef vid_ref = (CFNumberRef)IORegistryEntrySearchCFProperty(
		    svc, kIOServicePlane, CFSTR("idVendor"), kCFAllocatorDefault,
		    kIORegistryIterateRecursively | kIORegistryIterateParents);
		CFNumberRef pid_ref = (CFNumberRef)IORegistryEntrySearchCFProperty(
		    svc, kIOServicePlane, CFSTR("idProduct"), kCFAllocatorDefault,
		    kIORegistryIterateRecursively | kIORegistryIterateParents);
		CFNumberRef cls_ref = (CFNumberRef)IORegistryEntryCreateCFProperty(
		    svc, CFSTR("bInterfaceClass"), kCFAllocatorDefault, 0);
		CFNumberRef ifn_ref = (CFNumberRef)IORegistryEntryCreateCFProperty(
		    svc, CFSTR("bInterfaceNumber"), kCFAllocatorDefault, 0);

		int vid = 0;
		int pid = 0;
		int cls = -1;
		int ifn = -1;
		if (vid_ref != NULL) {
			CFNumberGetValue(vid_ref, kCFNumberIntType, &vid);
			CFRelease(vid_ref);
		}
		if (pid_ref != NULL) {
			CFNumberGetValue(pid_ref, kCFNumberIntType, &pid);
			CFRelease(pid_ref);
		}
		if (cls_ref != NULL) {
			CFNumberGetValue(cls_ref, kCFNumberIntType, &cls);
			CFRelease(cls_ref);
		}
		if (ifn_ref != NULL) {
			CFNumberGetValue(ifn_ref, kCFNumberIntType, &ifn);
			CFRelease(ifn_ref);
		}

		if (vid == AURA_UVC_VID && pid == AURA_UVC_PID && cls == 14 /* USB_CLASS_VIDEO */ &&
		    ifn == target_iface_num) {
			found = svc;
			break;
		}
		IOObjectRelease(svc);
	}
	IOObjectRelease(iter);
	return found;
}

static inline void
aura_uvc_iohost_handle_packet(struct aura_uvc_iohost *ctx, const uint8_t *buf, size_t len)
{
	if (ctx == NULL || ctx->frame_buf == NULL || buf == NULL || len < 2) {
		return;
	}

	uint8_t hdr_len = buf[0];
	uint8_t hdr_info = buf[1];
	if (hdr_len >= 2 && hdr_len <= 12 && len >= (size_t)hdr_len && (hdr_info & 0x80u) != 0) {
		uint8_t fid = (uint8_t)(hdr_info & 0x01u);
		bool eof = (hdr_info & 0x02u) != 0;
		bool err = (hdr_info & 0x40u) != 0;

		if (ctx->has_fid && fid != ctx->cur_fid) {
			if (!ctx->frame_bad && ctx->frame_len == AURA_UVC_RAW_FRAME_BYTES && ctx->on_frame != NULL) {
				ctx->on_frame(ctx->on_frame_user, ctx->frame_buf);
			}
			ctx->frame_len = 0;
			ctx->frame_bad = false;
		}
		ctx->cur_fid = fid;
		ctx->has_fid = true;

		if (err) {
			ctx->frame_bad = true;
		}

		size_t chunk = len - (size_t)hdr_len;
		if (chunk > 0) {
			if (ctx->frame_len + chunk <= AURA_UVC_RAW_FRAME_BYTES) {
				memcpy(ctx->frame_buf + ctx->frame_len, buf + hdr_len, chunk);
				ctx->frame_len += chunk;
			} else {
				ctx->frame_bad = true;
			}
		}

		if (eof || len < (size_t)ctx->max_payload) {
			if (!ctx->frame_bad && ctx->frame_len == AURA_UVC_RAW_FRAME_BYTES && ctx->on_frame != NULL) {
				ctx->on_frame(ctx->on_frame_user, ctx->frame_buf);
			}
			ctx->frame_len = 0;
			ctx->frame_bad = false;
		}
	} else if (len > 0) {
		if (ctx->frame_len + len <= AURA_UVC_RAW_FRAME_BYTES) {
			memcpy(ctx->frame_buf + ctx->frame_len, buf, len);
			ctx->frame_len += len;
		} else {
			ctx->frame_bad = true;
		}
	}
}

static inline void
aura_uvc_iohost_enqueue_slot(struct aura_uvc_iohost *ctx, int slot)
{
	if (ctx == NULL || ctx->stopping || ctx->device_lost || ctx->pipe == nil || ctx->bufs[slot] == nil) {
		return;
	}

	NSMutableData *buf = ctx->bufs[slot];
	NSError *err = nil;
	BOOL ok = [ctx->pipe
	    enqueueIORequestWithData:buf
	           completionTimeout:0
	                       error:&err
	           completionHandler:^(IOReturn status, NSUInteger bytesTransferred) {
		           if (ctx->stopping) {
			           return;
		           }
		           if (status == kIOReturnSuccess && bytesTransferred > 0) {
			           aura_uvc_iohost_handle_packet(ctx, (const uint8_t *)ctx->bufs[slot].bytes,
			                                         (size_t)bytesTransferred);
		           } else if (status != kIOReturnSuccess) {
			           ctx->device_lost = true;
			           return;
		           }
		           if (!ctx->stopping && !ctx->device_lost) {
			           aura_uvc_iohost_enqueue_slot(ctx, slot);
		           }
	           }];
	if (!ok) {
		ctx->device_lost = true;
	}
}

static inline void
aura_uvc_iohost_close(struct aura_uvc_iohost *ctx)
{
	if (ctx == NULL) {
		return;
	}
	ctx->stopping = true;
	if (ctx->pipe != nil) {
		[ctx->pipe abortWithOption:IOUSBHostAbortOptionSynchronous error:nil];
		[ctx->pipe clearStallWithError:nil];
		ctx->pipe = nil;
	}
	for (int i = 0; i < AURA_UVC_PIPE_SLOTS; i++) {
		ctx->bufs[i] = nil;
	}
	if (ctx->if_stream != nil) {
		[ctx->if_stream destroy];
		ctx->if_stream = nil;
	}
	if (ctx->if_ctrl != nil) {
		[ctx->if_ctrl destroy];
		ctx->if_ctrl = nil;
	}
	if (ctx->frame_buf != NULL) {
		free(ctx->frame_buf);
		ctx->frame_buf = NULL;
	}
}

/*!
 * Seize Interface 3 & 4 via `IOUSBHostObjectInitOptionsDeviceSeize`, optionally
 * drop `suid` privileges right after opening the kernel user clients, negotiate
 * UVC 1.00 `640x1026` `Y8` @ `fps`, and start 4 async bulk IN requests on `EP 0x83`.
 */
static inline enum aura_uvc_open_result
aura_uvc_iohost_open(struct aura_uvc_iohost *ctx,
                     int fps,
                     bool drop_suid_after_seize,
                     aura_uvc_frame_cb_t cb,
                     void *cb_user)
{
	ctx->if_ctrl = nil;
	ctx->if_stream = nil;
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
	ctx->frame_buf = NULL;
	ctx->on_frame = cb;
	ctx->on_frame_user = cb_user;

	io_service_t s3 = aura_uvc_find_iousbhost_iface(AURA_UVC_IFACE_CTRL);
	io_service_t s4 = aura_uvc_find_iousbhost_iface(AURA_UVC_IFACE_STREAM);
	if (s3 == IO_OBJECT_NULL || s4 == IO_OBJECT_NULL) {
		if (s3 != IO_OBJECT_NULL) {
			IOObjectRelease(s3);
		}
		if (s4 != IO_OBJECT_NULL) {
			IOObjectRelease(s4);
		}
		return AURA_UVC_OPEN_NOT_FOUND;
	}

	static const IOUSBHostObjectInitOptions k_try_opts[] = {
	    IOUSBHostObjectInitOptionsDeviceCapture,
	    (IOUSBHostObjectInitOptions)(IOUSBHostObjectInitOptionsDeviceCapture | IOUSBHostObjectInitOptionsDeviceSeize),
	    IOUSBHostObjectInitOptionsDeviceSeize,
	    IOUSBHostObjectInitOptionsNone,
	};

	NSError *err3 = nil;
	NSError *err4 = nil;
	for (size_t i = 0; i < sizeof(k_try_opts) / sizeof(k_try_opts[0]); i++) {
		if (ctx->if_ctrl == nil) {
			err3 = nil;
			ctx->if_ctrl = [[IOUSBHostInterface alloc] initWithIOService:s3
			                                                     options:k_try_opts[i]
			                                                       queue:nil
			                                                       error:&err3
			                                             interestHandler:nil];
		}
		if (ctx->if_stream == nil) {
			err4 = nil;
			ctx->if_stream = [[IOUSBHostInterface alloc] initWithIOService:s4
			                                                       options:k_try_opts[i]
			                                                         queue:nil
			                                                         error:&err4
			                                               interestHandler:nil];
		}
		if (ctx->if_stream != nil) {
			break;
		}
	}
	IOObjectRelease(s3);
	IOObjectRelease(s4);

	if (ctx->if_stream == nil) {
		NSInteger code = (err4 != nil) ? err4.code : ((err3 != nil) ? err3.code : 0);
		aura_uvc_iohost_close(ctx);
		// Note: `-[IOUSBHostInterface initWithIOService:...]` wraps `[super init]` privilege/exclusive
		// failures into `kIOReturnInternalError` (`0xe00002c9`, "Failed [super init]").
		if (geteuid() != 0 || (IOReturn)code == kIOReturnNotPermitted ||
		    (IOReturn)code == kIOReturnNotPrivileged || (IOReturn)code == kIOReturnExclusiveAccess ||
		    (IOReturn)code == kIOReturnInternalError) {
			return AURA_UVC_OPEN_NOT_PRIVILEGED;
		}
		return AURA_UVC_OPEN_IO_ERROR;
	}

	if (drop_suid_after_seize && geteuid() == 0 && getuid() != 0) {
		(void)setgid(getgid());
		(void)setuid(getuid());
	}

	ctx->frame_buf = (uint8_t *)malloc(AURA_UVC_RAW_FRAME_BYTES);
	if (ctx->frame_buf == NULL) {
		aura_uvc_iohost_close(ctx);
		return AURA_UVC_OPEN_IO_ERROR;
	}

	uint8_t ctrl[26];
	memset(ctrl, 0, sizeof(ctrl));
	uint32_t interval_100ns = (fps >= 60) ? 166666u : 333333u;
	ctrl[2] = 1; // bFormatIndex = 1 ('Y8  ')
	ctrl[3] = 1; // bFrameIndex = 1 (640x1026)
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
		aura_uvc_iohost_close(ctx);
		return AURA_UVC_OPEN_IO_ERROR;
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
		aura_uvc_iohost_close(ctx);
		return AURA_UVC_OPEN_IO_ERROR;
	}

	ctx->pipe = [ctx->if_stream copyPipeWithAddress:AURA_UVC_EP_BULK_IN error:&io_err];
	if (ctx->pipe == nil) {
		aura_uvc_iohost_close(ctx);
		return AURA_UVC_OPEN_IO_ERROR;
	}
	[ctx->pipe clearStallWithError:nil];

	for (int i = 0; i < AURA_UVC_PIPE_SLOTS; i++) {
		ctx->bufs[i] = [ctx->if_stream ioDataWithCapacity:ctx->max_payload error:nil];
		if (ctx->bufs[i] == nil) {
			ctx->bufs[i] = [NSMutableData dataWithLength:ctx->max_payload];
		}
		aura_uvc_iohost_enqueue_slot(ctx, i);
	}

	return AURA_UVC_OPEN_OK;
}
