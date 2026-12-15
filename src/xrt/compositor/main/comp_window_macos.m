// Copyright 2026, XREAL Aura macOS OpenXR Port.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  macOS Cocoa / CAMetalLayer direct-scanout and windowed compositor target.
 * @ingroup comp_main
 */

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_config_vulkan.h"

#ifdef VK_USE_PLATFORM_METAL_EXT

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CVDisplayLink.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "main/comp_window.h"
#include "os/os_time.h"
#include "util/u_debug.h"
#include "util/u_misc.h"
#include "util/u_pacing.h"
#include "util/u_time.h"

DEBUG_GET_ONCE_BOOL_OPTION(force_windowed, "XRT_COMPOSITOR_FORCE_WINDOWED", false)
DEBUG_GET_ONCE_BOOL_OPTION(aura_windowed, "AURA_WINDOWED", false)
DEBUG_GET_ONCE_BOOL_OPTION(aura_allow_windowed_fallback, "AURA_ALLOW_WINDOWED_FALLBACK", false)
DEBUG_GET_ONCE_BOOL_OPTION(aura_capture_display, "AURA_CAPTURE_DISPLAY", false)
DEBUG_GET_ONCE_BOOL_OPTION(aura_use_display_timing, "AURA_USE_DISPLAY_TIMING", false)
DEBUG_GET_ONCE_NUM_OPTION(aura_refresh_hz, "AURA_REFRESH_HZ", 72)

#define DEFAULT_HMD_WIDTH 3840
#define DEFAULT_HMD_HEIGHT 1200
#define VENDOR_XREAL 0x3318
/* EDID manufacturer IDs "MRG" (0x3647, XREAL 1 Ultra / Aura) and "XRL" (0x624c) */
#define EDID_VENDOR_MRG 0x3647
#define EDID_VENDOR_XRL 0x624c

@interface MonadoDirectWindow : NSWindow
@end

@implementation MonadoDirectWindow
- (NSRect)constrainFrameRect:(NSRect)frameRect toScreen:(NSScreen *)screen
{
	if ((self.styleMask & NSWindowStyleMaskBorderless) != 0) {
		return frameRect;
	}
	return [super constrainFrameRect:frameRect toScreen:screen];
}
- (BOOL)canBecomeKeyWindow
{
	return YES;
}
@end

@interface MonadoMetalView : NSView
@property(nonatomic, assign) CGSize lockedDrawableSize;
@end

@implementation MonadoMetalView
- (BOOL)wantsUpdateLayer
{
	return YES;
}
+ (Class)layerClass
{
	return [CAMetalLayer class];
}
- (CALayer *)makeBackingLayer
{
	return [CAMetalLayer layer];
}
- (BOOL)isOpaque
{
	return YES;
}
- (void)enforceDrawableSize
{
	if (self.lockedDrawableSize.width > 0 && self.lockedDrawableSize.height > 0 &&
	    [self.layer isKindOfClass:[CAMetalLayer class]]) {
		CAMetalLayer *ml = (CAMetalLayer *)self.layer;
		if (self.window != nil && self.window.screen != nil) {
			ml.contentsScale = self.window.screen.backingScaleFactor;
		}
		ml.drawableSize = self.lockedDrawableSize;
	}
}
- (void)setFrameSize:(NSSize)newSize
{
	[super setFrameSize:newSize];
	[self enforceDrawableSize];
}
- (void)viewDidChangeBackingProperties
{
	[super viewDidChangeBackingProperties];
	[self enforceDrawableSize];
}
@end

struct comp_window_macos
{
	struct comp_target_swapchain base;

	CGDirectDisplayID display_id;
	CGDisplayModeRef original_mode;
	uint32_t target_w;
	uint32_t target_h;
	bool display_captured;
	bool is_windowed;

	NSWindow *window;
	MonadoMetalView *view;
	CAMetalLayer *metal_layer;
	id<NSObject> app_nap_activity;

	CVDisplayLinkRef display_link;
	uint32_t mach_tb_numer;
	uint32_t mach_tb_denom;
	_Atomic(int64_t) last_hw_vblank_ns;
	_Atomic(bool) pump_pending;
	int64_t consumed_vblank_ns;
	bool qos_elevated;
	VkResult (*orig_update_timings)(struct comp_target *ct);

	float refresh_rates_hz[XRT_MAX_SUPPORTED_REFRESH_RATES];
	uint32_t refresh_rate_count;
	float current_refresh_hz;
	uint32_t flush_count;
};

static pthread_mutex_t s_active_macos_win_mu = PTHREAD_MUTEX_INITIALIZER;
static struct comp_window_macos *s_active_macos_win = NULL;

static inline struct vk_bundle *
get_vk(struct comp_window_macos *w)
{
	return &w->base.base.c->base.vk;
}

static void
run_on_main_thread_sync(dispatch_block_t block)
{
	if ([NSThread isMainThread]) {
		block();
	} else {
		dispatch_sync(dispatch_get_main_queue(), block);
	}
}

static NSScreen *
find_nsscreen_for_display(CGDirectDisplayID target_id)
{
	for (NSScreen *screen in [NSScreen screens]) {
		NSNumber *num = screen.deviceDescription[@"NSScreenNumber"];
		if (num != nil && (CGDirectDisplayID)[num unsignedIntValue] == target_id) {
			return screen;
		}
	}
	return nil;
}

static bool
display_has_target_resolution(CGDirectDisplayID did, uint32_t target_w, uint32_t target_h)
{
	NSDictionary *opts = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes : @YES};
	CFArrayRef modes = CGDisplayCopyAllDisplayModes(did, (__bridge CFDictionaryRef)opts);
	if (modes == NULL) {
		return false;
	}
	bool found = false;
	CFIndex count = CFArrayGetCount(modes);
	for (CFIndex i = 0; i < count; i++) {
		CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
		size_t pw = CGDisplayModeGetPixelWidth(m);
		size_t ph = CGDisplayModeGetPixelHeight(m);
		if (pw == target_w && ph == target_h) {
			found = true;
			break;
		}
	}
	CFRelease(modes);
	return found;
}

static bool
find_hmd_display(struct comp_compositor *c, uint32_t target_w, uint32_t target_h, CGDirectDisplayID *out_did)
{
	CGDirectDisplayID displays[32];
	uint32_t count = 0;
	if (CGGetActiveDisplayList(ARRAY_SIZE(displays), displays, &count) != kCGErrorSuccess || count == 0) {
		COMP_ERROR(c, "CGGetActiveDisplayList returned no active displays");
		return false;
	}

	CGDirectDisplayID best_match = kCGNullDirectDisplay;
	int best_score = 0;

	for (uint32_t i = 0; i < count; i++) {
		CGDirectDisplayID did = displays[i];
		bool builtin = CGDisplayIsBuiltin(did) != 0;
		uint32_t vendor = CGDisplayVendorNumber(did);
		uint32_t model = CGDisplayModelNumber(did);
		size_t cur_w = CGDisplayPixelsWide(did);
		size_t cur_h = CGDisplayPixelsHigh(did);

		NSScreen *ns = find_nsscreen_for_display(did);
		const char *name = "Unknown";
		if (ns != nil && [ns respondsToSelector:@selector(localizedName)] && ns.localizedName != nil) {
			name = [ns.localizedName UTF8String];
		}

		bool has_native_res = !builtin && display_has_target_resolution(did, target_w, target_h);
		COMP_INFO(c, "Display[%u] id=0x%x builtin=%d vendor=0x%x model=0x%x cur=%zux%zu match_%ux%u=%d name='%s'",
		          i, did, builtin ? 1 : 0, vendor, model, cur_w, cur_h, target_w, target_h,
		          has_native_res ? 1 : 0, name);

		if (builtin) {
			continue;
		}

		int score = 0;
		if (strcasestr(name, "XREAL") != NULL || strcasestr(name, "AURA") != NULL) {
			score += 100;
		}
		if (vendor == EDID_VENDOR_MRG || vendor == EDID_VENDOR_XRL || vendor == VENDOR_XREAL) {
			score += 50;
		}
		if (has_native_res) {
			score += 40;
		}
		if (cur_w == target_w && cur_h == target_h) {
			score += 20;
		}

		if (score > best_score && (has_native_res || score >= 100)) {
			best_score = score;
			best_match = did;
		}
	}

	if (best_match == kCGNullDirectDisplay) {
		return false;
	}

	*out_did = best_match;
	return true;
}

static void
sync_compositor_frame_interval(struct comp_window_macos *w, double active_hz)
{
	struct comp_compositor *c = w->base.base.c;
	if (active_hz <= 1.0) {
		active_hz = 60.0;
	}
	int64_t new_interval_ns = (int64_t)((double)U_TIME_1S_IN_NS / active_hz);
	bool changed = (c->frame_interval_ns != new_interval_ns);

	c->frame_interval_ns = new_interval_ns;
	c->settings.nominal_frame_interval_ns = new_interval_ns;
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		c->xdev->hmd->screens[0].nominal_frame_interval_ns = (uint64_t)new_interval_ns;
	}
	if (changed && w->base.upc != NULL) {
		u_pc_destroy(&w->base.upc);
		u_pc_fake_create(new_interval_ns, os_monotonic_get_ns(), &w->base.upc);
	}
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static CVReturn
macos_display_link_cb(CVDisplayLinkRef displayLink,
                      const CVTimeStamp *inNow,
                      const CVTimeStamp *inOutputTime,
                      CVOptionFlags flagsIn,
                      CVOptionFlags *flagsOut,
                      void *displayLinkContext)
{
	(void)displayLink;
	(void)flagsIn;
	(void)flagsOut;
	struct comp_window_macos *w = (struct comp_window_macos *)displayLinkContext;
	int64_t now_mono_ns = os_monotonic_get_ns();
	int64_t vblank_ns = now_mono_ns;

	if (inNow != NULL && inOutputTime != NULL && (inNow->flags & kCVTimeStampHostTimeValid) != 0 &&
	    (inOutputTime->flags & kCVTimeStampHostTimeValid) != 0 && w->mach_tb_denom != 0) {
		int64_t delta_ticks = (int64_t)inOutputTime->hostTime - (int64_t)inNow->hostTime;
		int64_t delta_ns =
		    (int64_t)((__int128)delta_ticks * (int64_t)w->mach_tb_numer / (int64_t)w->mach_tb_denom);
		int64_t period_ns = w->base.base.c ? w->base.base.c->frame_interval_ns : 16666667;
		int64_t target_ns = now_mono_ns + delta_ns;
		while (target_ns > now_mono_ns && period_ns > 0) {
			target_ns -= period_ns;
		}
		vblank_ns = target_ns;
	}

	atomic_store_explicit(&w->last_hw_vblank_ns, vblank_ns, memory_order_release);
	return kCVReturnSuccess;
}

static void
start_macos_display_link(struct comp_window_macos *w)
{
	struct comp_compositor *c = w->base.base.c;
	mach_timebase_info_data_t tb = {0, 0};
	mach_timebase_info(&tb);
	w->mach_tb_numer = tb.numer;
	w->mach_tb_denom = tb.denom;

	CVReturn cvret;
	if (!w->is_windowed && w->display_id != kCGNullDirectDisplay) {
		cvret = CVDisplayLinkCreateWithCGDisplay(w->display_id, &w->display_link);
	} else {
		cvret = CVDisplayLinkCreateWithActiveCGDisplays(&w->display_link);
	}
	if (cvret != kCVReturnSuccess || w->display_link == NULL) {
		COMP_WARN(c, "CVDisplayLinkCreate failed (%d); continuing with software pacer", (int)cvret);
		w->display_link = NULL;
		return;
	}

	CVDisplayLinkSetOutputCallback(w->display_link, macos_display_link_cb, w);
	if (CVDisplayLinkStart(w->display_link) == kCVReturnSuccess) {
		COMP_INFO(c, "Started hardware CVDisplayLink VBlank pacer on display 0x%x (%.2f Hz)", w->display_id,
		          w->current_refresh_hz);
	}
}

static void
stop_macos_display_link(struct comp_window_macos *w)
{
	if (w->display_link != NULL) {
		CVDisplayLinkStop(w->display_link);
		CVDisplayLinkRelease(w->display_link);
		w->display_link = NULL;
	}
}
#pragma clang diagnostic pop

static void
populate_and_switch_refresh_rate(struct comp_window_macos *w, float desired_hz, bool initial)
{
	struct comp_compositor *c = w->base.base.c;
	if (w->is_windowed || w->display_id == kCGNullDirectDisplay) {
		w->refresh_rate_count = 1;
		w->refresh_rates_hz[0] = 60.0f;
		w->current_refresh_hz = 60.0f;
		sync_compositor_frame_interval(w, 60.0);
		return;
	}

	NSDictionary *opts = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes : @YES};
	CFArrayRef modes = CGDisplayCopyAllDisplayModes(w->display_id, (__bridge CFDictionaryRef)opts);
	if (modes == NULL) {
		w->refresh_rate_count = 1;
		w->refresh_rates_hz[0] = 72.0f;
		w->current_refresh_hz = 72.0f;
		return;
	}

	CGDisplayModeRef cur_mode = CGDisplayCopyDisplayMode(w->display_id);
	size_t cur_pw = cur_mode ? CGDisplayModeGetPixelWidth(cur_mode) : 0;
	size_t cur_ph = cur_mode ? CGDisplayModeGetPixelHeight(cur_mode) : 0;
	size_t cur_lw = cur_mode ? CGDisplayModeGetWidth(cur_mode) : 0;
	size_t cur_lh = cur_mode ? CGDisplayModeGetHeight(cur_mode) : 0;
	double cur_hz = cur_mode ? CGDisplayModeGetRefreshRate(cur_mode) : 0.0;
	if (cur_hz <= 1.0 && cur_mode != NULL) {
		cur_hz = 60.0;
	}

	CGDisplayModeRef best_mode = NULL;
	double best_diff = 1e9;

	if (initial) {
		w->refresh_rate_count = 0;
	}

	CFIndex count = CFArrayGetCount(modes);
	for (CFIndex i = 0; i < count; i++) {
		CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
		size_t pw = CGDisplayModeGetPixelWidth(m);
		size_t ph = CGDisplayModeGetPixelHeight(m);
		size_t lw = CGDisplayModeGetWidth(m);
		size_t lh = CGDisplayModeGetHeight(m);
		if (pw != w->target_w || ph != w->target_h) {
			continue;
		}
		double hz = CGDisplayModeGetRefreshRate(m);
		if (hz <= 1.0) {
			hz = 72.0;
		}

		if (initial) {
			bool exists = false;
			for (uint32_t k = 0; k < w->refresh_rate_count; k++) {
				if (fabsf(w->refresh_rates_hz[k] - (float)hz) < 0.5f) {
					exists = true;
					break;
				}
			}
			if (!exists && w->refresh_rate_count < XRT_MAX_SUPPORTED_REFRESH_RATES) {
				w->refresh_rates_hz[w->refresh_rate_count++] = (float)round(hz);
			}
		}

		double diff = fabs(hz - (double)desired_hz);
		/* Prefer 1:1 unscaled logical resolution over HiDPI scaled modes when tied */
		if (lw != w->target_w || lh != w->target_h) {
			diff += 0.05;
		}
		if (diff < best_diff) {
			best_diff = diff;
			best_mode = m;
		}
	}

	/* Sort refresh_rates_hz ascending */
	if (initial && w->refresh_rate_count > 1) {
		for (uint32_t i = 0; i < w->refresh_rate_count; i++) {
			for (uint32_t j = i + 1; j < w->refresh_rate_count; j++) {
				if (w->refresh_rates_hz[j] < w->refresh_rates_hz[i]) {
					float tmp = w->refresh_rates_hz[i];
					w->refresh_rates_hz[i] = w->refresh_rates_hz[j];
					w->refresh_rates_hz[j] = tmp;
				}
			}
		}
	}

	if (best_mode != NULL) {
		double target_hz = CGDisplayModeGetRefreshRate(best_mode);
		size_t best_lw = CGDisplayModeGetWidth(best_mode);
		size_t best_lh = CGDisplayModeGetHeight(best_mode);
		if (target_hz <= 1.0) {
			target_hz = desired_hz;
		}
		if (cur_pw == w->target_w && cur_ph == w->target_h && cur_lw == best_lw && cur_lh == best_lh &&
		    fabs(cur_hz - target_hz) < 0.5) {
			/* Current mode already scans out native 1:1 pixels at target_hz — avoid mode-switch blink! */
			w->current_refresh_hz = (float)round(cur_hz);
			sync_compositor_frame_interval(w, cur_hz);
			COMP_INFO(c,
			          "HMD display 0x%x already at native %zux%zu (logical %zux%zu) @ %.2f Hz "
			          "(interval=%.3f ms)",
			          w->display_id, cur_pw, cur_ph, cur_lw, cur_lh, cur_hz,
			          (double)c->frame_interval_ns / 1e6);
		} else {
			CGDisplayConfigRef cfg = NULL;
			if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess) {
				CGError err = CGConfigureDisplayWithDisplayMode(cfg, w->display_id, best_mode, NULL);
				if (err == kCGErrorSuccess) {
					err = CGCompleteDisplayConfiguration(cfg, kCGConfigureForAppOnly);
				} else {
					CGCancelDisplayConfiguration(cfg);
				}
				if (err == kCGErrorSuccess) {
					w->current_refresh_hz = (float)round(target_hz);
					sync_compositor_frame_interval(w, target_hz);
					COMP_INFO(c,
					          "Switched HMD display 0x%x to %ux%u @ %.2f Hz (interval=%.3f ms)",
					          w->display_id, w->target_w, w->target_h, target_hz,
					          (double)c->frame_interval_ns / 1e6);
					/* Pump AppKit screen-change notifications so [NSScreen screens] updates frame */
					run_on_main_thread_sync(^{
						@autoreleasepool {
							NSEvent *ev = nil;
							while ((ev = [NSApp
							            nextEventMatchingMask:NSEventMaskAny
							                        untilDate:[NSDate dateWithTimeIntervalSinceNow:0.15]
							                           inMode:NSDefaultRunLoopMode
							                          dequeue:YES]) != nil) {
								[NSApp sendEvent:ev];
							}
						}
					});
				} else {
					COMP_WARN(c, "CGConfigureDisplayWithDisplayMode(%.1f Hz) failed: %d", target_hz,
					          err);
				}
			}
		}
	}

	if (cur_mode != NULL) {
		CGDisplayModeRelease(cur_mode);
	}

	if (w->refresh_rate_count == 0) {
		w->refresh_rates_hz[0] = 72.0f;
		w->refresh_rate_count = 1;
	}
	if (w->current_refresh_hz <= 1.0f) {
		CGDisplayModeRef cur = CGDisplayCopyDisplayMode(w->display_id);
		double hz = cur ? CGDisplayModeGetRefreshRate(cur) : 72.0;
		if (cur) {
			CGDisplayModeRelease(cur);
		}
		w->current_refresh_hz = (hz > 1.0) ? (float)round(hz) : 72.0f;
	}

	CFRelease(modes);
}

static bool
comp_window_macos_init(struct comp_target *ct)
{
	struct comp_window_macos *w = (struct comp_window_macos *)ct;
	struct comp_compositor *c = ct->c;

	w->target_w = (c->xdev != NULL && c->xdev->hmd != NULL && c->xdev->hmd->screens[0].w_pixels > 0)
	                  ? (uint32_t)c->xdev->hmd->screens[0].w_pixels
	                  : DEFAULT_HMD_WIDTH;
	w->target_h = (c->xdev != NULL && c->xdev->hmd != NULL && c->xdev->hmd->screens[0].h_pixels > 0)
	                  ? (uint32_t)c->xdev->hmd->screens[0].h_pixels
	                  : DEFAULT_HMD_HEIGHT;

	bool is_simulated = (c->xdev != NULL && strcasestr(c->xdev->str, "Simulated") != NULL);
	w->is_windowed = debug_get_bool_option_force_windowed() || debug_get_bool_option_aura_windowed() || is_simulated;
	if (!w->is_windowed) {
		/* Ensure NSApp exists and pump display-reconfiguration events (e.g. right after Gaid knock) */
		run_on_main_thread_sync(^{
			@autoreleasepool {
				NSApplication *app = [NSApplication sharedApplication];
				if ([app activationPolicy] == NSApplicationActivationPolicyProhibited) {
					[app setActivationPolicy:NSApplicationActivationPolicyAccessory];
				}
				if (![app isRunning]) {
					[app finishLaunching];
				}
			}
		});

		bool found_disp = false;
		for (int attempt = 0; attempt < 45; attempt++) {
			if (find_hmd_display(c, w->target_w, w->target_h, &w->display_id)) {
				found_disp = true;
				break;
			}
			if (attempt == 0) {
				COMP_INFO(c, "Waiting up to 4.5s for %ux%u HMD DisplayPort link training...",
				          w->target_w, w->target_h);
			}
			run_on_main_thread_sync(^{
				@autoreleasepool {
					NSEvent *ev = nil;
					while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
					                                untilDate:[NSDate dateWithTimeIntervalSinceNow:0.10]
					                                   inMode:NSDefaultRunLoopMode
					                                  dequeue:YES]) != nil) {
						[NSApp sendEvent:ev];
					}
				}
			});
		}

		if (!found_disp) {
			if (debug_get_bool_option_aura_allow_windowed_fallback()) {
				COMP_WARN(c, "External %ux%u HMD display not found; falling back to desktop window",
				          w->target_w, w->target_h);
				w->is_windowed = true;
			} else {
				COMP_ERROR(c,
				           "External %ux%u HMD display not found! Ensure HMD is attached "
				           "(or set AURA_WINDOWED=1 for desktop window testing).",
				           w->target_w, w->target_h);
				return false;
			}
		}
	}

	if (!w->is_windowed) {
		if (CGDisplayIsInMirrorSet(w->display_id) != 0 &&
		    CGDisplayMirrorsDisplay(w->display_id) != kCGNullDirectDisplay) {
			CGDisplayConfigRef mirror_cfg = NULL;
			if (CGBeginDisplayConfiguration(&mirror_cfg) == kCGErrorSuccess) {
				if (CGConfigureDisplayMirrorOfDisplay(mirror_cfg, w->display_id, kCGNullDirectDisplay) ==
				    kCGErrorSuccess) {
					CGCompleteDisplayConfiguration(mirror_cfg, kCGConfigureForSession);
					COMP_INFO(c, "Un-mirrored HMD display 0x%x from primary screen", w->display_id);
				} else {
					CGCancelDisplayConfiguration(mirror_cfg);
				}
			}
		}
		w->original_mode = CGDisplayCopyDisplayMode(w->display_id);
		float desired_hz = (float)debug_get_num_option_aura_refresh_hz();
		if (desired_hz < 30.0f || desired_hz > 120.0f) {
			desired_hz = 72.0f;
		}
		populate_and_switch_refresh_rate(w, desired_hz, true);

		if (debug_get_bool_option_aura_capture_display()) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
			CGError cap_err = CGDisplayCaptureWithOptions(w->display_id, kCGCaptureNoFill);
#pragma clang diagnostic pop
			if (cap_err == kCGErrorSuccess) {
				w->display_captured = true;
				COMP_INFO(c, "Captured HMD display 0x%x exclusively", w->display_id);
			} else {
				COMP_WARN(c, "CGDisplayCaptureWithOptions failed: %d (continuing borderless)", cap_err);
			}
		}

		ct->width = w->target_w;
		ct->height = w->target_h;
		comp_target_swapchain_override_extents(&w->base, (VkExtent2D){w->target_w, w->target_h});
	} else {
		populate_and_switch_refresh_rate(w, 60.0f, true);
		ct->width = is_simulated ? w->target_w : (w->target_w / 2);
		ct->height = is_simulated ? w->target_h : (w->target_h / 2);
		comp_target_swapchain_override_extents(&w->base, (VkExtent2D){ct->width, ct->height});
	}

	__block bool ok = false;
	run_on_main_thread_sync(^{
		@autoreleasepool {
			NSApplication *app = [NSApplication sharedApplication];
			if ([app activationPolicy] != NSApplicationActivationPolicyRegular) {
				[app setActivationPolicy:NSApplicationActivationPolicyRegular];
			}
			if (![app isRunning]) {
				[app finishLaunching];
			}

			NSRect win_rect;
			NSWindowStyleMask style;
			NSScreen *target_screen = nil;
			if (!w->is_windowed) {
				/* Pump pending screen-change notifications so [NSScreen screens] is current */
				NSEvent *pending_ev = nil;
				while ((pending_ev = [NSApp nextEventMatchingMask:NSEventMaskAny
				                                        untilDate:nil
				                                           inMode:NSDefaultRunLoopMode
				                                          dequeue:YES]) != nil) {
					[NSApp sendEvent:pending_ev];
				}
				target_screen = find_nsscreen_for_display(w->display_id);
				if (target_screen != nil) {
					win_rect = [target_screen frame];
				} else {
					/* Compute AppKit bottom-left screen coordinates directly from CGDisplayBounds */
					CGRect cg_rect = CGDisplayBounds(w->display_id);
					CGRect main_rect = CGDisplayBounds(CGMainDisplayID());
					CGFloat cocoa_y = main_rect.size.height - cg_rect.origin.y - cg_rect.size.height;
					win_rect = NSMakeRect(cg_rect.origin.x, cocoa_y, cg_rect.size.width,
					                      cg_rect.size.height);
					COMP_WARN(c,
					          "NSScreen cache pending for display 0x%x; using CGDisplayBounds "
					          "(%.0f,%.0f %.0fx%.0f)",
					          w->display_id, win_rect.origin.x, win_rect.origin.y,
					          win_rect.size.width, win_rect.size.height);
				}
				style = NSWindowStyleMaskBorderless;

				/*
				 * Synchronously resize any active AuraShieldWindow (CGShieldingWindowLevel())
				 * to the exact 1:1 3840x1200 target rect before Vulkan swapchain setup begins,
				 * ensuring zero uncovered desktop/menu-bar pixels prior to the first present.
				 */
				Class shield_cls = NSClassFromString(@"AuraShieldWindow");
				if (shield_cls != Nil) {
					for (NSWindow *sw in [app windows]) {
						if ([sw isKindOfClass:shield_cls]) {
							[sw setFrame:win_rect display:YES];
							[[sw contentView] setNeedsDisplay:YES];
							[sw displayIfNeeded];
							[sw orderFrontRegardless];
						}
					}
					[CATransaction flush];
				}
			} else {
				target_screen = [NSScreen mainScreen];
				win_rect = NSMakeRect(100, 100, ct->width, ct->height);
				style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable;
			}

			w->window = [[MonadoDirectWindow alloc] initWithContentRect:win_rect
			                                                  styleMask:style
			                                                    backing:NSBackingStoreBuffered
			                                                      defer:NO];
			if (w->window == nil) {
				COMP_ERROR(c, "Failed to create NSWindow");
				return;
			}

			[w->window setReleasedWhenClosed:NO];
			[w->window setOpaque:YES];
			[w->window setHasShadow:NO];
			[w->window setBackgroundColor:[NSColor blackColor]];

			if (!w->is_windowed) {
				/*
				 * Always place at CGShieldingWindowLevel() + 1 strictly above WindowServer's
				 * CGDisplayCapture black shield and any macOS menu bar / notifications so row y=0
				 * (the 1280x1 X1 LSR pose metadata bar) is never occluded and WindowServer can promote
				 * the borderless 3840x1200 CAMetalLayer directly to Apple Silicon DCP scanout.
				 */
				NSWindowLevel shield_level = CGShieldingWindowLevel() + 1;
				[w->window setLevel:shield_level];
				[w->window setCollectionBehavior:(NSWindowCollectionBehaviorCanJoinAllSpaces |
				                                  NSWindowCollectionBehaviorFullScreenAuxiliary |
				                                  NSWindowCollectionBehaviorStationary |
				                                  NSWindowCollectionBehaviorIgnoresCycle)];
				[w->window setFrame:win_rect display:YES];
			}

			/* Attach layer-backed MonadoMetalView FIRST, then configure its true backing CAMetalLayer! */
			NSRect view_bounds = NSMakeRect(0, 0, win_rect.size.width, win_rect.size.height);
			w->view = [[MonadoMetalView alloc] initWithFrame:view_bounds];
			w->view.lockedDrawableSize = CGSizeMake(ct->width, ct->height);
			[w->view setAutoresizingMask:(NSViewWidthSizable | NSViewHeightSizable)];
			[w->view setWantsLayer:YES];
			[w->window setContentView:w->view];

			CALayer *backing = [w->view layer];
			if (backing == nil || ![backing isKindOfClass:[CAMetalLayer class]]) {
				COMP_ERROR(c, "MonadoMetalView backing layer (%p) is not a CAMetalLayer!",
				           (void *)backing);
				return;
			}
			CAMetalLayer *layer = (CAMetalLayer *)backing;
			CGFloat scale = (target_screen != nil) ? [target_screen backingScaleFactor] : 1.0;
			layer.contentsScale = scale;
			layer.drawableSize = CGSizeMake(ct->width, ct->height);
			layer.opaque = YES;
			layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
			/* Allow VK_IMAGE_USAGE_TRANSFER_DST_BIT for stamping X1's 1280x1 LSR pixel row at y=0 */
			layer.framebufferOnly = NO;
			layer.magnificationFilter = kCAFilterNearest;
			layer.minificationFilter = kCAFilterNearest;
			layer.presentsWithTransaction = NO;
			if (!w->is_windowed && w->display_id != kCGNullDirectDisplay) {
				/*
				 * Match CAMetalLayer.colorspace directly to the XREAL Aura display's CGColorSpace
				 * and request VK_COLOR_SPACE_PASS_THROUGH_EXT so MoltenVK preserves it — bypassing
				 * macOS ColorSync transformations and enabling 1:1 bit-exact DCP scanout!
				 */
				CGColorSpaceRef disp_cs = CGDisplayCopyColorSpace(w->display_id);
				if (disp_cs != NULL) {
					layer.colorspace = disp_cs;
					c->settings.color_space = VK_COLOR_SPACE_PASS_THROUGH_EXT;
					w->base.preferred.color_space = VK_COLOR_SPACE_PASS_THROUGH_EXT;
					CGColorSpaceRelease(disp_cs);
				}
			}
			if ([layer respondsToSelector:@selector(setMaximumDrawableCount:)]) {
				layer.maximumDrawableCount = 3;
			}
			if ([layer respondsToSelector:@selector(setDisplaySyncEnabled:)]) {
				layer.displaySyncEnabled = YES;
			}
			w->metal_layer = [layer retain];

			if (!w->is_windowed) {
				[w->window setFrame:win_rect display:YES];
			}
			[app activateIgnoringOtherApps:YES];
			[w->window makeKeyAndOrderFront:nil];
			[w->window orderFrontRegardless];
			[CATransaction flush];

			/* Pump pending window-creation events on main thread so WindowServer maps the surface */
			NSEvent *ev = nil;
			while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
			                                untilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]
			                                   inMode:NSDefaultRunLoopMode
			                                  dequeue:YES]) != nil) {
				[NSApp sendEvent:ev];
			}

			if (w->app_nap_activity == nil) {
				/*
				 * Prevent macOS App Nap (which kicks in ~10s after launch when no
				 * trackpad/keyboard input arrives while wearing the HMD and throttles
				 * CAMetalLayer nextDrawable + coalesces timers by 100-170 ms) and prevent
				 * idle display sleep while the OpenXR session is active.
				 */
				NSActivityOptions opts = (NSActivityUserInitiated | NSActivityLatencyCritical |
				                          NSActivityIdleDisplaySleepDisabled);
				w->app_nap_activity =
				    [[[NSProcessInfo processInfo] beginActivityWithOptions:opts
				                                                    reason:@"Monado OpenXR HMD Direct Scanout"] retain];
			}

			COMP_INFO(c,
			          "Created macOS Metal target (%s): frame=(%.0f,%.0f %.0fx%.0f scale=%.1f) "
			          "drawable=%ux%u @ %.0f Hz (App Nap disabled, latency-critical QoS)",
			          w->is_windowed ? "windowed" : "direct HMD", win_rect.origin.x,
			          win_rect.origin.y, win_rect.size.width, win_rect.size.height, scale, ct->width,
			          ct->height, w->current_refresh_hz);
			ok = true;
		}
	});

	if (ok) {
		start_macos_display_link(w);
	}

	return ok;
}

static bool
comp_window_macos_init_swapchain(struct comp_target *ct, uint32_t width, uint32_t height)
{
	(void)width;
	(void)height;
	struct comp_window_macos *w = (struct comp_window_macos *)ct;
	struct vk_bundle *vk = get_vk(w);

	if (w->metal_layer == nil) {
		COMP_ERROR(ct->c, "CAMetalLayer is nil!");
		return false;
	}

	VkMetalSurfaceCreateInfoEXT surface_info = {
	    .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
	    .pNext = NULL,
	    .flags = 0,
	    .pLayer = w->metal_layer,
	};

	VkResult ret = vk->vkCreateMetalSurfaceEXT(vk->instance, &surface_info, NULL, &w->base.surface.handle);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "vkCreateMetalSurfaceEXT failed: %s", vk_str_result(ret));
		return false;
	}

	VK_NAME_SURFACE(vk, w->base.surface.handle, "comp_window_macos CAMetalLayer surface");
	return true;
}

void
comp_window_macos_pump_events(void)
{
	if (![NSThread isMainThread]) {
		return;
	}
	@autoreleasepool {
		CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, false);
		if (NSApp != nil) {
			NSEvent *ev = nil;
			while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
			                                untilDate:nil
			                                   inMode:NSDefaultRunLoopMode
			                                  dequeue:YES]) != nil) {
				[NSApp sendEvent:ev];
			}
		}
	}
}

__attribute__((visibility("default"))) void
comp_window_macos_emergency_teardown(void)
{
	NSWindow *stolen_win = nil;
	CGDirectDisplayID captured_did = kCGNullDirectDisplay;

	pthread_mutex_lock(&s_active_macos_win_mu);
	struct comp_window_macos *w = s_active_macos_win;
	if (w != NULL) {
		stop_macos_display_link(w);
		stolen_win = w->window;
		w->window = nil;
		if (w->display_captured && w->display_id != kCGNullDirectDisplay) {
			captured_did = w->display_id;
			w->display_captured = false;
		}
	}
	pthread_mutex_unlock(&s_active_macos_win_mu);

	if (captured_did != kCGNullDirectDisplay) {
		(void)CGDisplayRelease(captured_did);
	}
	(void)CGReleaseAllDisplays();

	void (^teardown_ui)(void) = ^{
		@autoreleasepool {
			if (stolen_win != nil) {
				[stolen_win orderOut:nil];
				[stolen_win close];
				[stolen_win release];
			}
			if (NSApp != nil) {
				NSArray<NSWindow *> *wins = [[NSApp windows] copy];
				for (NSWindow *win in wins) {
					[win orderOut:nil];
				}
				[wins release];
				[NSApp setPresentationOptions:NSApplicationPresentationDefault];
			}
			[CATransaction flush];
		}
	};

	if ([NSThread isMainThread]) {
		teardown_ui();
	} else {
		dispatch_semaphore_t sem = dispatch_semaphore_create(0);
		dispatch_async(dispatch_get_main_queue(), ^{
			teardown_ui();
			dispatch_semaphore_signal(sem);
		});
		(void)dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 400 * NSEC_PER_MSEC));
		dispatch_release(sem);
	}
}

static void
comp_window_macos_flush(struct comp_target *ct)
{
	struct comp_window_macos *w = (struct comp_window_macos *)ct;
	if ([NSThread isMainThread]) {
		comp_window_macos_pump_events();
	} else if (!atomic_exchange_explicit(&w->pump_pending, true, memory_order_acq_rel)) {
		_Atomic(bool) *pending_ptr = &w->pump_pending;
		dispatch_async(dispatch_get_main_queue(), ^{
			atomic_store_explicit(pending_ptr, false, memory_order_release);
			comp_window_macos_pump_events();
		});
	}
}

static void
comp_window_macos_update_window_title(struct comp_target *ct, const char *title)
{
	struct comp_window_macos *w = (struct comp_window_macos *)ct;
	if (!w->is_windowed || w->window == nil || title == NULL) {
		return;
	}
	NSString *ns_title = [NSString stringWithUTF8String:title];
	if ([NSThread isMainThread]) {
		[w->window setTitle:ns_title];
	} else {
		NSWindow *win = [w->window retain];
		dispatch_async(dispatch_get_main_queue(), ^{
			[win setTitle:ns_title];
			[win release];
		});
	}
}

static xrt_result_t
comp_window_macos_get_refresh_rates(struct comp_target *ct,
                                    uint32_t *out_count,
                                    float *out_display_refresh_rates_hz)
{
	struct comp_window_macos *w = (struct comp_window_macos *)ct;
	*out_count = w->refresh_rate_count;
	for (uint32_t i = 0; i < w->refresh_rate_count; i++) {
		out_display_refresh_rates_hz[i] = w->refresh_rates_hz[i];
	}
	return XRT_SUCCESS;
}

static xrt_result_t
comp_window_macos_get_current_refresh_rate(struct comp_target *ct, float *out_display_refresh_rate_hz)
{
	struct comp_window_macos *w = (struct comp_window_macos *)ct;
	*out_display_refresh_rate_hz = w->current_refresh_hz;
	return XRT_SUCCESS;
}

static xrt_result_t
comp_window_macos_request_refresh_rate(struct comp_target *ct, float display_refresh_rate_hz)
{
	struct comp_window_macos *w = (struct comp_window_macos *)ct;
	if (display_refresh_rate_hz == 0.0f) {
		display_refresh_rate_hz = 72.0f;
	}
	populate_and_switch_refresh_rate(w, display_refresh_rate_hz, false);
	if (!w->is_windowed && w->window != nil && [NSThread isMainThread]) {
		NSScreen *target_screen = find_nsscreen_for_display(w->display_id);
		if (target_screen != nil) {
			[w->window setFrame:[target_screen frame] display:YES];
		}
	}
	return XRT_SUCCESS;
}

static VkResult
comp_window_macos_update_timings(struct comp_target *ct)
{
	struct comp_window_macos *w = (struct comp_window_macos *)ct;
	if (!w->qos_elevated && ![NSThread isMainThread]) {
		(void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
		w->qos_elevated = true;
	}
	int64_t vb = atomic_load_explicit(&w->last_hw_vblank_ns, memory_order_acquire);
	if (vb != 0 && vb != w->consumed_vblank_ns && w->base.upc != NULL) {
		w->consumed_vblank_ns = vb;
		u_pc_update_vblank_from_display_control(w->base.upc, vb);
	}
	if (w->orig_update_timings != NULL) {
		return w->orig_update_timings(ct);
	}
	return VK_SUCCESS;
}

static void
comp_window_macos_destroy(struct comp_target *ct)
{
	struct comp_window_macos *w = (struct comp_window_macos *)ct;

	pthread_mutex_lock(&s_active_macos_win_mu);
	if (s_active_macos_win == w) {
		s_active_macos_win = NULL;
	}
	pthread_mutex_unlock(&s_active_macos_win_mu);

	stop_macos_display_link(w);

	comp_target_swapchain_cleanup(&w->base);

	pthread_mutex_lock(&s_active_macos_win_mu);
	NSWindow *win = w->window;
	w->window = nil;
	pthread_mutex_unlock(&s_active_macos_win_mu);
	MonadoMetalView *view = w->view;
	CAMetalLayer *layer = w->metal_layer;
	id<NSObject> activity = w->app_nap_activity;
	w->view = nil;
	w->metal_layer = nil;
	w->app_nap_activity = nil;

	if (win != nil || view != nil || layer != nil || activity != nil) {
		void (^cleanup_block)(void) = ^{
			@autoreleasepool {
				if (activity != nil) {
					[[NSProcessInfo processInfo] endActivity:activity];
					[activity release];
				}
				if (win != nil) {
					[win orderOut:nil];
					[win close];
					[win release];
				}
				if (view != nil) {
					[view release];
				}
				if (layer != nil) {
					[layer release];
				}
			}
		};
		if ([NSThread isMainThread]) {
			cleanup_block();
		} else {
			dispatch_async(dispatch_get_main_queue(), cleanup_block);
		}
	}

	if (w->display_captured && w->display_id != kCGNullDirectDisplay) {
		CGDisplayRelease(w->display_id);
		w->display_captured = false;
	}

	if (w->original_mode != NULL) {
		size_t orig_lw = CGDisplayModeGetWidth(w->original_mode);
		size_t orig_lh = CGDisplayModeGetHeight(w->original_mode);
		if (w->display_id != kCGNullDirectDisplay && orig_lw == w->target_w && orig_lh == w->target_h) {
			CGDisplayConfigRef cfg = NULL;
			if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess) {
				if (CGConfigureDisplayWithDisplayMode(cfg, w->display_id, w->original_mode, NULL) ==
				    kCGErrorSuccess) {
					CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
				} else {
					CGCancelDisplayConfiguration(cfg);
				}
			}
		}
		CGDisplayModeRelease(w->original_mode);
		w->original_mode = NULL;
	}

	free(w);
}

struct comp_target *
comp_window_macos_create(struct comp_compositor *c)
{
	struct comp_window_macos *w = U_TYPED_CALLOC(struct comp_window_macos);
	w->display_id = kCGNullDirectDisplay;

	enum comp_target_display_timing_usage timing = debug_get_bool_option_aura_use_display_timing()
	                                                   ? COMP_TARGET_USE_DISPLAY_IF_AVAILABLE
	                                                   : COMP_TARGET_FORCE_FAKE_DISPLAY_TIMING;
	comp_target_swapchain_init_and_set_fnptrs(&w->base, timing);
	w->orig_update_timings = w->base.base.update_timings;
	w->base.base.update_timings = comp_window_macos_update_timings;

	w->base.base.name = "macOS Direct CAMetalLayer";
	w->base.display = VK_NULL_HANDLE;
	w->base.base.destroy = comp_window_macos_destroy;
	w->base.base.flush = comp_window_macos_flush;
	w->base.base.init_pre_vulkan = comp_window_macos_init;
	w->base.base.init_post_vulkan = comp_window_macos_init_swapchain;
	w->base.base.set_title = comp_window_macos_update_window_title;
	w->base.base.get_refresh_rates = comp_window_macos_get_refresh_rates;
	w->base.base.get_current_refresh_rate = comp_window_macos_get_current_refresh_rate;
	w->base.base.request_refresh_rate = comp_window_macos_request_refresh_rate;
	w->base.base.c = c;

	pthread_mutex_lock(&s_active_macos_win_mu);
	s_active_macos_win = w;
	pthread_mutex_unlock(&s_active_macos_win_mu);

	return &w->base.base;
}

static const char *instance_extensions[] = {
    VK_EXT_METAL_SURFACE_EXTENSION_NAME,
};

static bool
detect(const struct comp_target_factory *ctf, struct comp_compositor *c)
{
	(void)ctf;
	(void)c;
	return true;
}

static bool
create_target(const struct comp_target_factory *ctf, struct comp_compositor *c, struct comp_target **out_ct)
{
	(void)ctf;
	struct comp_target *ct = comp_window_macos_create(c);
	if (ct == NULL) {
		return false;
	}
	*out_ct = ct;
	return true;
}

const struct comp_target_factory comp_target_factory_macos = {
    .name = "macOS Direct CAMetalLayer",
    .identifier = "macos",
    .requires_vulkan_for_create = false,
    .is_deferred = false,
    .required_instance_version = VK_MAKE_VERSION(1, 1, 0),
    .required_instance_extensions = instance_extensions,
    .required_instance_extension_count = ARRAY_SIZE(instance_extensions),
    .optional_device_extensions = NULL,
    .optional_device_extension_count = 0,
    .detect = detect,
    .create_target = create_target,
};

#endif // VK_USE_PLATFORM_METAL_EXT
