// Copyright 2026, XREAL Aura macOS OpenXR Port Contributors
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  macOS non-seized `IOHIDManager` listener for XREAL Aura (`3318:043a`)
 *         Consumer Control (`UsagePage = 0x0C`, `interface 12`) temple buttons.
 * @ingroup drv_xreal_aura
 */

#include "aura_interface.h"
#include "aura_internal.h"

#include "util/u_logging.h"
#include "util/u_misc.h"

#import <Cocoa/Cocoa.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/CATransaction.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hid/IOHIDManager.h>

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

struct aura_hid_buttons
{
	struct aura_shared_state *st;
	pthread_t thread;
	bool thread_started;
	CFRunLoopRef run_loop;
	pthread_mutex_t rl_mu;
	pthread_cond_t rl_cv;
	bool rl_ready;
	bool stop_requested;

	//! Currently pressed button tracked via HID Report ID 0x02 (array usage; 0 = all released).
	int active_hid_btn;
};

static int
map_consumer_usage_to_aura_button(uint32_t usage)
{
	switch (usage) {
	case 0x00E9: // Volume Increment
		return AURA_BTN_VOL_UP;
	case 0x00EA: // Volume Decrement
		return AURA_BTN_VOL_DOWN;
	case 0x006F: // Brightness Increment
	case 0x0070: // Brightness Decrement
	case 0x0072: // Backlight Toggle
	case 0x0073:
	case 0x0074:
	case 0x0075:
		return AURA_BTN_BRIGHTNESS;
	case 0x0223: // AC Home
	case 0x0040: // Menu
	case 0x0030: // Power
	case 0x0224: // AC Back
		return AURA_BTN_HOME;
	default:
		return -1;
	}
}

static void
hid_input_value_callback(void *context, IOReturn result, void *sender, IOHIDValueRef value)
{
	(void)result;
	(void)sender;
	struct aura_hid_buttons *hid = (struct aura_hid_buttons *)context;
	if (hid == NULL || value == NULL) {
		return;
	}

	IOHIDElementRef elem = IOHIDValueGetElement(value);
	if (elem == NULL) {
		return;
	}
	uint32_t page = IOHIDElementGetUsagePage(elem);
	uint32_t usage = IOHIDElementGetUsage(elem);
	CFIndex int_val = IOHIDValueGetIntegerValue(value);

	if (page != 0x0C) {
		return;
	}

	// Array element (Usage == 0xFFFFFFFF or report value holds active Consumer Usage ID 1..0x28C):
	if (usage == 0xFFFFFFFFu || usage == 0) {
		if (int_val <= 0) {
			if (hid->active_hid_btn >= 0) {
				aura_shared_set_button(hid->st, (enum aura_button_id)hid->active_hid_btn, false,
				                       "IOHID");
				hid->active_hid_btn = -1;
			}
		} else {
			int btn = map_consumer_usage_to_aura_button((uint32_t)int_val);
			if (btn >= 0) {
				if (hid->active_hid_btn >= 0 && hid->active_hid_btn != btn) {
					aura_shared_set_button(hid->st, (enum aura_button_id)hid->active_hid_btn, false,
					                       "IOHID");
				}
				hid->active_hid_btn = btn;
				aura_shared_set_button(hid->st, (enum aura_button_id)btn, true, "IOHID");
			} else {
				U_LOG_IFL_I(hid->st->log_level, "XREAL Aura IOHID Consumer array usage=0x%04lx",
				            (long)int_val);
			}
		}
		return;
	}

	// Individual decoded usage element (int_val == 1 on press, 0 on release):
	int btn = map_consumer_usage_to_aura_button(usage);
	if (btn >= 0) {
		bool pressed = (int_val != 0);
		if (pressed) {
			hid->active_hid_btn = btn;
		} else if (hid->active_hid_btn == btn) {
			hid->active_hid_btn = -1;
		}
		aura_shared_set_button(hid->st, (enum aura_button_id)btn, pressed, "IOHID");
	} else if (int_val != 0 && usage > 1) {
		U_LOG_IFL_I(hid->st->log_level, "XREAL Aura IOHID Consumer usage=0x%04x val=%ld", usage,
		            (long)int_val);
	}
}

static void *
aura_hid_runloop_thread(void *arg)
{
	struct aura_hid_buttons *hid = (struct aura_hid_buttons *)arg;

	IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
	if (mgr != NULL) {
		int vid = XREAL_AURA_VID;
		int pid = XREAL_AURA_PID;
		int upage = 0x0C; // kHIDPage_Consumer

		CFNumberRef vid_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &vid);
		CFNumberRef pid_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pid);
		CFNumberRef page_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &upage);

		CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
		    kCFAllocatorDefault, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		if (dict && vid_num && pid_num && page_num) {
			CFDictionarySetValue(dict, CFSTR(kIOHIDVendorIDKey), vid_num);
			CFDictionarySetValue(dict, CFSTR(kIOHIDProductIDKey), pid_num);
			CFDictionarySetValue(dict, CFSTR(kIOHIDPrimaryUsagePageKey), page_num);
			IOHIDManagerSetDeviceMatching(mgr, dict);
		}
		if (dict) {
			CFRelease(dict);
		}
		if (vid_num) {
			CFRelease(vid_num);
		}
		if (pid_num) {
			CFRelease(pid_num);
		}
		if (page_num) {
			CFRelease(page_num);
		}

		IOHIDManagerRegisterInputValueCallback(mgr, hid_input_value_callback, hid);
		IOHIDManagerScheduleWithRunLoop(mgr, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
		IOReturn open_rc = IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone);
		if (open_rc != kIOReturnSuccess) {
			U_LOG_IFL_D(hid->st->log_level,
			            "XREAL Aura: IOHIDManagerOpen returned 0x%x (gRPC Input.OpenStream remains active)",
			            open_rc);
		}
	}

	pthread_mutex_lock(&hid->rl_mu);
	hid->run_loop = CFRunLoopGetCurrent();
	CFRetain(hid->run_loop);
	hid->rl_ready = true;
	bool should_stop = hid->stop_requested;
	pthread_cond_broadcast(&hid->rl_cv);
	pthread_mutex_unlock(&hid->rl_mu);

	if (!should_stop) {
		CFRunLoopRun();
	}

	if (mgr != NULL) {
		IOHIDManagerUnscheduleFromRunLoop(mgr, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
		IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
		CFRelease(mgr);
	}
	return NULL;
}

struct aura_hid_buttons *
aura_hid_buttons_start_macos(struct aura_shared_state *st)
{
	struct aura_hid_buttons *hid = U_TYPED_CALLOC(struct aura_hid_buttons);
	hid->st = st;
	hid->active_hid_btn = -1;
	pthread_mutex_init(&hid->rl_mu, NULL);
	pthread_cond_init(&hid->rl_cv, NULL);

	if (pthread_create(&hid->thread, NULL, aura_hid_runloop_thread, hid) != 0) {
		pthread_cond_destroy(&hid->rl_cv);
		pthread_mutex_destroy(&hid->rl_mu);
		free(hid);
		return NULL;
	}
	hid->thread_started = true;

	pthread_mutex_lock(&hid->rl_mu);
	while (!hid->rl_ready) {
		pthread_cond_wait(&hid->rl_cv, &hid->rl_mu);
	}
	pthread_mutex_unlock(&hid->rl_mu);

	return hid;
}

void
aura_hid_buttons_stop_macos(struct aura_hid_buttons *hid)
{
	if (hid == NULL) {
		return;
	}
	pthread_mutex_lock(&hid->rl_mu);
	hid->stop_requested = true;
	CFRunLoopRef rl = hid->run_loop;
	pthread_mutex_unlock(&hid->rl_mu);

	if (rl != NULL) {
		CFRunLoopStop(rl);
	}
	if (hid->thread_started) {
		pthread_join(hid->thread, NULL);
	}
	if (hid->run_loop != NULL) {
		CFRelease(hid->run_loop);
		hid->run_loop = NULL;
	}
	pthread_cond_destroy(&hid->rl_cv);
	pthread_mutex_destroy(&hid->rl_mu);
	free(hid);
}

/* ------------------------------------------------------------------------- *
 * macOS CoreGraphics Black Display Shield (`CGDisplayCapture`)
 *
 * When X1 boots into Halo mode (`3318:0001`), its `Flinger` defaults to
 * `LSR_LOCATION_FRAMES` and parses pixel row `(0..1279, y=0)` as a 160-byte
 * `RemoteLsrPoseData` struct. If macOS WindowServer scans out the bright
 * 24-pixel macOS Menu Bar on the extended Aura display before our Vulkan
 * window covers it, row `y=0` decodes as `160` bytes of `0xFF` (`IEEE-754
 * -NaN`), permanently poisoning `NRPerception`'s 3DoF tracking filter!
 *
 * `aura_display_shield` tight-polls `CGGetActiveDisplayList` every 8 ms and
 * calls `CGDisplayCapture(did)` (solid black WindowServer shield at
 * `CGShieldingWindowLevel()`) the instant the XREAL display comes online,
 * while `comp_window_macos` places Monado's `CAMetalLayer` window at
 * `CGShieldingWindowLevel() + 1` strictly above the black shield.
 * ------------------------------------------------------------------------- */

#define AURA_EDID_VENDOR_MRG 0x3647u /* "MRG" (Matrixed Reality / XREAL 1 Ultra EDID PNP ID) */
#define AURA_EDID_VENDOR_XRL 0x624cu

@interface AuraShieldWindow : NSWindow
@end

@implementation AuraShieldWindow
- (NSRect)constrainFrameRect:(NSRect)frameRect toScreen:(NSScreen *)screen
{
	(void)screen;
	return frameRect;
}
@end

@interface AuraBlackShieldView : NSView
@end

@implementation AuraBlackShieldView
- (BOOL)isOpaque
{
	return YES;
}
- (void)drawRect:(NSRect)dirtyRect
{
	[[NSColor blackColor] setFill];
	NSRectFill(dirtyRect);
}
@end

struct aura_display_shield
{
	struct aura_shared_state *st;
	pthread_t thread;
	bool thread_started;
	pthread_mutex_t mu;
	bool stop_requested;
	bool menu_bar_hidden;
	bool shield_pump_pending;
	CGDirectDisplayID captured_id;
	NSWindow *black_window;
	NSRect last_win_rect;
};

static NSScreen *
find_shield_nsscreen(CGDirectDisplayID target_id)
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
is_xreal_external_display(CGDirectDisplayID did)
{
	if (did == kCGNullDirectDisplay || CGDisplayIsBuiltin(did) != 0) {
		return false;
	}
	uint32_t vendor = CGDisplayVendorNumber(did);
	if (vendor == AURA_EDID_VENDOR_MRG || vendor == AURA_EDID_VENDOR_XRL || vendor == XREAL_AURA_VID) {
		return true;
	}
	size_t w = CGDisplayPixelsWide(did);
	size_t h = CGDisplayPixelsHigh(did);
	if ((w == AURA_COMBINED_WIDTH && h == AURA_COMBINED_HEIGHT) ||
	    (w == (AURA_COMBINED_WIDTH / 2) && h == (AURA_COMBINED_HEIGHT / 2))) {
		return true;
	}
	return false;
}

static CGDirectDisplayID
find_active_xreal_display_id(void)
{
	CGDirectDisplayID displays[32];
	uint32_t count = 0;
	if (CGGetActiveDisplayList(32, displays, &count) == kCGErrorSuccess) {
		for (uint32_t i = 0; i < count; i++) {
			if (is_xreal_external_display(displays[i])) {
				return displays[i];
			}
		}
	}
	return kCGNullDirectDisplay;
}

static void
unmirror_xreal_display_if_needed(CGDirectDisplayID did, enum u_logging_level log_level)
{
	if (did == kCGNullDirectDisplay || CGDisplayIsBuiltin(did) != 0) {
		return;
	}
	if (CGDisplayIsInMirrorSet(did) != 0 && CGDisplayMirrorsDisplay(did) != kCGNullDirectDisplay) {
		CGDisplayConfigRef cfg = NULL;
		if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess) {
			if (CGConfigureDisplayMirrorOfDisplay(cfg, did, kCGNullDirectDisplay) == kCGErrorSuccess) {
				if (CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession) == kCGErrorSuccess) {
					U_LOG_IFL_I(log_level,
					            "XREAL Aura: un-mirrored display 0x%x so shield never covers primary screen",
					            did);
				}
			} else {
				CGCancelDisplayConfiguration(cfg);
			}
		}
	}
}

static bool
display_overlaps_primary_screen(CGDirectDisplayID did)
{
	if (did == kCGNullDirectDisplay) {
		return false;
	}
	CGDirectDisplayID main_id = CGMainDisplayID();
	if (did == main_id || CGDisplayIsMain(did) != 0 || CGDisplayIsBuiltin(did) != 0) {
		return true;
	}
	if (CGDisplayMirrorsDisplay(did) != kCGNullDirectDisplay) {
		return true;
	}
	CGRect main_bounds = CGRectInset(CGDisplayBounds(main_id), 4.0, 4.0);
	CGRect target_bounds = CGDisplayBounds(did);
	if (!CGRectIsEmpty(main_bounds) && CGRectIntersectsRect(main_bounds, target_bounds)) {
		return true;
	}
	return false;
}

static bool
ensure_native_1to1_display_mode(CGDirectDisplayID did, enum u_logging_level log_level)
{
	CGDisplayModeRef cur = CGDisplayCopyDisplayMode(did);
	size_t cur_pw = cur ? CGDisplayModeGetPixelWidth(cur) : 0;
	size_t cur_ph = cur ? CGDisplayModeGetPixelHeight(cur) : 0;
	size_t cur_lw = cur ? CGDisplayModeGetWidth(cur) : 0;
	size_t cur_lh = cur ? CGDisplayModeGetHeight(cur) : 0;
	if (cur != NULL) {
		CGDisplayModeRelease(cur);
	}
	if (cur_pw == AURA_COMBINED_WIDTH && cur_ph == AURA_COMBINED_HEIGHT &&
	    cur_lw == AURA_COMBINED_WIDTH && cur_lh == AURA_COMBINED_HEIGHT) {
		return false;
	}

	NSDictionary *opts = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes : @YES};
	CFArrayRef modes = CGDisplayCopyAllDisplayModes(did, (__bridge CFDictionaryRef)opts);
	if (modes == NULL) {
		return false;
	}

	CGDisplayModeRef best = NULL;
	CFIndex count = CFArrayGetCount(modes);
	for (CFIndex i = 0; i < count; i++) {
		CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
		if (CGDisplayModeGetPixelWidth(m) == AURA_COMBINED_WIDTH &&
		    CGDisplayModeGetPixelHeight(m) == AURA_COMBINED_HEIGHT &&
		    CGDisplayModeGetWidth(m) == AURA_COMBINED_WIDTH &&
		    CGDisplayModeGetHeight(m) == AURA_COMBINED_HEIGHT) {
			best = m;
			break;
		}
	}

	bool switched = false;
	if (best != NULL) {
		CGDisplayConfigRef cfg = NULL;
		if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess) {
			CGError err = CGConfigureDisplayWithDisplayMode(cfg, did, best, NULL);
			if (err == kCGErrorSuccess) {
				err = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
			} else {
				CGCancelDisplayConfiguration(cfg);
			}
			if (err == kCGErrorSuccess) {
				switched = true;
				U_LOG_IFL_I(log_level,
				            "XREAL Aura: pre-switched hotplugged display 0x%x from %zux%zu HiDPI "
				            "to 1:1 native %ux%u before X1 Flinger boot",
				            did, cur_lw, cur_lh, AURA_COMBINED_WIDTH, AURA_COMBINED_HEIGHT);
			}
		}
	}
	CFRelease(modes);
	return switched;
}

static void
pump_black_shield_window_on_main(struct aura_display_shield *sh)
{
	if (sh == NULL || ![NSThread isMainThread]) {
		return;
	}
	pthread_mutex_lock(&sh->mu);
	bool stopping = sh->stop_requested;
	pthread_mutex_unlock(&sh->mu);
	if (stopping) {
		return;
	}

	@autoreleasepool {
		NSApplication *app = [NSApplication sharedApplication];
		if ([app activationPolicy] != NSApplicationActivationPolicyRegular) {
			[app setActivationPolicy:NSApplicationActivationPolicyRegular];
		}
		if (![app isRunning]) {
			[app finishLaunching];
		}

		// Pump pending screen reconfiguration events so [NSScreen screens] reflects hotplugs/mode changes.
		NSEvent *ev = nil;
		while ((ev = [app nextEventMatchingMask:NSEventMaskAny
		                              untilDate:nil
		                                 inMode:NSDefaultRunLoopMode
		                                dequeue:YES]) != nil) {
			[app sendEvent:ev];
		}

		CGDirectDisplayID target = find_active_xreal_display_id();
		if (target != kCGNullDirectDisplay) {
			unmirror_xreal_display_if_needed(target, sh->st->log_level);
		}
		if (target == kCGNullDirectDisplay || display_overlaps_primary_screen(target)) {
			if (sh->black_window != nil) {
				[sh->black_window orderOut:nil];
			}
			sh->last_win_rect = NSZeroRect;
			if (sh->menu_bar_hidden) {
				[app setPresentationOptions:NSApplicationPresentationDefault];
				sh->menu_bar_hidden = false;
			}
			return;
		}

		// Switch 1920x600 HiDPI -> 3840x1200 1:1 immediately on hotplug so no later mode-switch gap occurs.
		// Only wait 20 ms for NSScreen update when a mode switch actually occurred (never block active XR render!).
		if (ensure_native_1to1_display_mode(target, sh->st->log_level)) {
			while ((ev = [app nextEventMatchingMask:NSEventMaskAny
			                              untilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]
			                                 inMode:NSDefaultRunLoopMode
			                                dequeue:YES]) != nil) {
				[app sendEvent:ev];
			}
		}

		NSRect win_rect;
		NSScreen *ns = find_shield_nsscreen(target);
		if (ns != nil) {
			win_rect = [ns frame];
		} else {
			CGRect cg_rect = CGDisplayBounds(target);
			CGRect main_rect = CGDisplayBounds(CGMainDisplayID());
			CGFloat cocoa_y = main_rect.size.height - cg_rect.origin.y - cg_rect.size.height;
			win_rect = NSMakeRect(cg_rect.origin.x, cocoa_y, cg_rect.size.width, cg_rect.size.height);
		}

		bool created = false;
		if (sh->black_window == nil) {
			sh->black_window = [[AuraShieldWindow alloc] initWithContentRect:win_rect
			                                                       styleMask:NSWindowStyleMaskBorderless
			                                                         backing:NSBackingStoreBuffered
			                                                           defer:NO];
			[sh->black_window setReleasedWhenClosed:NO];
			[sh->black_window setOpaque:YES];
			[sh->black_window setHasShadow:NO];
			[sh->black_window setIgnoresMouseEvents:YES];
			[sh->black_window setBackgroundColor:[NSColor blackColor]];
			AuraBlackShieldView *bv =
			    [[AuraBlackShieldView alloc] initWithFrame:NSMakeRect(0, 0, win_rect.size.width, win_rect.size.height)];
			[bv setAutoresizingMask:(NSViewWidthSizable | NSViewHeightSizable)];
			[bv setWantsLayer:YES];
			bv.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
			bv.layer.opaque = YES;
			[sh->black_window setContentView:bv];
			[bv release];
			[sh->black_window setLevel:CGShieldingWindowLevel()];
			[sh->black_window setCollectionBehavior:(NSWindowCollectionBehaviorCanJoinAllSpaces |
			                                         NSWindowCollectionBehaviorFullScreenAuxiliary |
			                                         NSWindowCollectionBehaviorStationary |
			                                         NSWindowCollectionBehaviorIgnoresCycle)];
			created = true;
		}

		if (created || !NSEqualRects(sh->last_win_rect, win_rect) || ![sh->black_window isVisible]) {
			sh->last_win_rect = win_rect;
			[sh->black_window setFrame:win_rect display:YES];
			[[sh->black_window contentView] setNeedsDisplay:YES];
			[sh->black_window displayIfNeeded];
			[app activateIgnoringOtherApps:YES];
			[app setPresentationOptions:(NSApplicationPresentationHideMenuBar |
			                             NSApplicationPresentationHideDock)];
			sh->menu_bar_hidden = true;
			[sh->black_window orderFrontRegardless];
			[CATransaction flush];
			CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
			NSRect actual = [sh->black_window frame];
			U_LOG_IFL_I(sh->st->log_level,
			            "XREAL Aura: active black NSWindow shield covering display 0x%x "
			            "frame=(%.0f,%.0f %.0fx%.0f) level=%ld",
			            target, actual.origin.x, actual.origin.y, actual.size.width,
			            actual.size.height, (long)CGShieldingWindowLevel());
		}
	}
}

void
aura_display_shield_pump_macos(struct aura_display_shield *shield)
{
	if (shield == NULL) {
		return;
	}
	if ([NSThread isMainThread]) {
		pump_black_shield_window_on_main(shield);
	} else {
		dispatch_async(dispatch_get_main_queue(), ^{
			pump_black_shield_window_on_main(shield);
		});
	}
}

bool
aura_display_shield_is_covering_macos(struct aura_display_shield *shield)
{
	if (shield == NULL) {
		return true;
	}
	if ([NSThread isMainThread]) {
		pump_black_shield_window_on_main(shield);
		return (shield->black_window != nil && [shield->black_window isVisible]);
	}
	pthread_mutex_lock(&shield->mu);
	bool cap = (shield->captured_id != kCGNullDirectDisplay);
	pthread_mutex_unlock(&shield->mu);
	return cap;
}

static void *
aura_emergency_exit_killer_thread(void *arg)
{
	(void)arg;
	// Ask the host application (e.g. vphone-vm or OpenXR test harness) to shut down cleanly via SIGINT
	// now that all shielding / direct-HMD windows have already been ordered out and displays released.
	(void)kill(getpid(), SIGINT);

	// Hard safety backstop: if the host process has not terminated within 4 seconds (e.g. wedged main thread),
	// release all CoreGraphics displays again and exit unconditionally.
	usleep(4000000);
	(void)CGReleaseAllDisplays();
	_exit(1);
	return NULL;
}

void
aura_emergency_teardown_and_exit_macos(struct aura_shared_state *st, const char *source_tag)
{
	static _Atomic(bool) s_emergency_triggered = false;
	if (atomic_exchange_explicit(&s_emergency_triggered, true, memory_order_acq_rel)) {
		return;
	}

	U_LOG_E("XREAL Aura: Home held >= 10s (%s) -> tearing down Monado windows and terminating host app!",
	        source_tag != NULL ? source_tag : "emergency");

	struct aura_display_shield *sh = (st != NULL) ? st->display_shield : NULL;
	if (sh != NULL) {
		pthread_mutex_lock(&sh->mu);
		sh->stop_requested = true;
		CGDirectDisplayID cap = sh->captured_id;
		sh->captured_id = kCGNullDirectDisplay;
		pthread_mutex_unlock(&sh->mu);
		if (cap != kCGNullDirectDisplay) {
			(void)CGDisplayRelease(cap);
		}
	}

	(void)CGReleaseAllDisplays();

	typedef void (*pfn_comp_emergency_teardown_t)(void);
	pfn_comp_emergency_teardown_t comp_teardown =
	    (pfn_comp_emergency_teardown_t)dlsym(RTLD_DEFAULT, "comp_window_macos_emergency_teardown");
	if (comp_teardown != NULL) {
		comp_teardown();
	}

	void (^shield_cleanup)(void) = ^{
		@autoreleasepool {
			if (sh != NULL && sh->black_window != nil) {
				[sh->black_window orderOut:nil];
				[sh->black_window close];
				[sh->black_window release];
				sh->black_window = nil;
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
		shield_cleanup();
	} else {
		dispatch_semaphore_t sem = dispatch_semaphore_create(0);
		dispatch_async(dispatch_get_main_queue(), ^{
			shield_cleanup();
			dispatch_semaphore_signal(sem);
		});
		(void)dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 400 * NSEC_PER_MSEC));
		dispatch_release(sem);
	}

	pthread_t killer_tid;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&killer_tid, &attr, aura_emergency_exit_killer_thread, NULL) != 0) {
		pthread_attr_destroy(&attr);
		(void)CGReleaseAllDisplays();
		_exit(1);
	}
	pthread_attr_destroy(&attr);
}

static void *
aura_display_shield_thread(void *arg)
{
	struct aura_display_shield *sh = (struct aura_display_shield *)arg;

	while (true) {
		if (sh->st != NULL) {
			bool trigger_exit = false;
			uint64_t now_ns = os_monotonic_get_ns();
			os_mutex_lock(&sh->st->mutex);
			if (sh->st->buttons[AURA_BTN_HOME] && !sh->st->home_emergency_exit_latch &&
			    sh->st->home_press_start_ns > 0 &&
			    now_ns >= sh->st->home_press_start_ns + AURA_HOME_EMERGENCY_EXIT_HOLD_NS) {
				sh->st->home_emergency_exit_latch = true;
				trigger_exit = true;
			}
			os_mutex_unlock(&sh->st->mutex);
			if (trigger_exit) {
				aura_emergency_teardown_and_exit_macos(sh->st, "shield-watchdog");
				break;
			}
		}

		pthread_mutex_lock(&sh->mu);
		bool stopping = sh->stop_requested;
		CGDirectDisplayID cur_cap = sh->captured_id;
		pthread_mutex_unlock(&sh->mu);
		if (stopping) {
			break;
		}

		CGDirectDisplayID target = find_active_xreal_display_id();
		if (target != kCGNullDirectDisplay) {
			unmirror_xreal_display_if_needed(target, sh->st != NULL ? sh->st->log_level : U_LOGGING_INFO);
			if (display_overlaps_primary_screen(target)) {
				target = kCGNullDirectDisplay;
			}
		}

		if (cur_cap != kCGNullDirectDisplay && target != cur_cap) {
			(void)CGDisplayRelease(cur_cap);
			pthread_mutex_lock(&sh->mu);
			if (sh->captured_id == cur_cap) {
				sh->captured_id = kCGNullDirectDisplay;
			}
			cur_cap = sh->captured_id;
			pthread_mutex_unlock(&sh->mu);
		}

		if (target != kCGNullDirectDisplay && cur_cap == kCGNullDirectDisplay) {
			if (CGDisplayCapture(target) == kCGErrorSuccess) {
				pthread_mutex_lock(&sh->mu);
				sh->captured_id = target;
				cur_cap = target;
				pthread_mutex_unlock(&sh->mu);
			}
			dispatch_async(dispatch_get_main_queue(), ^{
				pump_black_shield_window_on_main(sh);
			});
		} else if (target != kCGNullDirectDisplay &&
		           (CGDisplayPixelsWide(target) != AURA_COMBINED_WIDTH ||
		            CGDisplayPixelsHigh(target) != AURA_COMBINED_HEIGHT)) {
			// Only schedule a main-thread shield sync if the display reverted to 1920x600 HiDPI during hotplug.
			bool should_dispatch = false;
			pthread_mutex_lock(&sh->mu);
			if (!sh->shield_pump_pending) {
				sh->shield_pump_pending = true;
				should_dispatch = true;
			}
			pthread_mutex_unlock(&sh->mu);
			if (should_dispatch) {
				dispatch_async(dispatch_get_main_queue(), ^{
					pthread_mutex_lock(&sh->mu);
					sh->shield_pump_pending = false;
					pthread_mutex_unlock(&sh->mu);
					pump_black_shield_window_on_main(sh);
				});
			}
		}

		usleep((cur_cap != kCGNullDirectDisplay) ? 100000 : 2000);
	}

	pthread_mutex_lock(&sh->mu);
	CGDirectDisplayID rel = sh->captured_id;
	sh->captured_id = kCGNullDirectDisplay;
	pthread_mutex_unlock(&sh->mu);
	if (rel != kCGNullDirectDisplay) {
		(void)CGDisplayRelease(rel);
	}
	return NULL;
}

struct aura_display_shield *
aura_display_shield_start_macos(struct aura_shared_state *st)
{
	struct aura_display_shield *sh = U_TYPED_CALLOC(struct aura_display_shield);
	sh->st = st;
	sh->captured_id = kCGNullDirectDisplay;
	pthread_mutex_init(&sh->mu, NULL);

	// Perform an immediate synchronous capture & black NSWindow shield check before returning
	// so any already-online external Aura display is covered in solid black before USB/gRPC threads start!
	CGDirectDisplayID initial_target = find_active_xreal_display_id();
	if (initial_target != kCGNullDirectDisplay) {
		unmirror_xreal_display_if_needed(initial_target, st != NULL ? st->log_level : U_LOGGING_INFO);
		if (display_overlaps_primary_screen(initial_target)) {
			initial_target = kCGNullDirectDisplay;
		}
	}
	if (initial_target != kCGNullDirectDisplay) {
		if ([NSThread isMainThread]) {
			@autoreleasepool {
				NSApplication *app = [NSApplication sharedApplication];
				if ([app activationPolicy] != NSApplicationActivationPolicyRegular) {
					[app setActivationPolicy:NSApplicationActivationPolicyRegular];
				}
				if (![app isRunning]) {
					[app finishLaunching];
				}
				[app activateIgnoringOtherApps:YES];
				[app setPresentationOptions:(NSApplicationPresentationHideMenuBar |
				                             NSApplicationPresentationHideDock)];
				sh->menu_bar_hidden = true;
			}
		}
		if (CGDisplayCapture(initial_target) == kCGErrorSuccess) {
			sh->captured_id = initial_target;
		}
	}
	pump_black_shield_window_on_main(sh);

	if (pthread_create(&sh->thread, NULL, aura_display_shield_thread, sh) != 0) {
		if (sh->captured_id != kCGNullDirectDisplay) {
			(void)CGDisplayRelease(sh->captured_id);
		}
		pthread_mutex_destroy(&sh->mu);
		free(sh);
		return NULL;
	}
	sh->thread_started = true;
	return sh;
}

void
aura_display_shield_stop_macos(struct aura_display_shield *shield)
{
	if (shield == NULL) {
		return;
	}
	pthread_mutex_lock(&shield->mu);
	shield->stop_requested = true;
	pthread_mutex_unlock(&shield->mu);
	if (shield->thread_started) {
		pthread_join(shield->thread, NULL);
	}
	void (^cleanup_block)(void) = ^{
		@autoreleasepool {
			if (shield->black_window != nil) {
				[shield->black_window orderOut:nil];
				[shield->black_window close];
				[shield->black_window release];
				shield->black_window = nil;
			}
			if (shield->menu_bar_hidden && NSApp != nil) {
				[NSApp setPresentationOptions:NSApplicationPresentationDefault];
			}
		}
	};
	if ([NSThread isMainThread]) {
		cleanup_block();
	} else {
		dispatch_sync(dispatch_get_main_queue(), cleanup_block);
	}
	pthread_mutex_destroy(&shield->mu);
	free(shield);
}
