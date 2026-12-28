// Window placement, the icon in the Dock and system state. See `rt.h` for what names a window and what a place counts in.
#include "rt.h"
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

#define POINTS_DPI 96
#define TOPMOST (-1)
#define NOT_TOPMOST (-2)

static NSWindow *window_of(int64_t handle) {
    return handle > 0 && NSApp != nil ? [NSApp windowWithWindowNumber:(NSInteger)handle] : nil;
}

static CGFloat first_screen_height(void) { return CGDisplayBounds(CGMainDisplayID()).size.height; }

// Turns a frame of AppKit, which counts from the bottom left, around, and back.
static NSRect turned(NSRect frame) {
    frame.origin.y = first_screen_height() - frame.origin.y - frame.size.height;
    return frame;
}

static int32_t copy_rect(CGRect rect, int32_t *out) {
    out[0] = (int32_t)lround(CGRectGetMinX(rect));
    out[1] = (int32_t)lround(CGRectGetMinY(rect));
    out[2] = (int32_t)lround(CGRectGetMaxX(rect));
    out[3] = (int32_t)lround(CGRectGetMaxY(rect));
    return 1;
}

// What the window server knows about a window of any program. Works on every thread.
static NSDictionary *info_of(int64_t handle) {
    if (handle <= 0 || handle > UINT32_MAX) return nil;
    const void *ids[1] = { (const void *)(uintptr_t)handle };
    CFArrayRef wanted = CFArrayCreate(NULL, ids, 1, NULL);
    NSArray *found = CFBridgingRelease(CGWindowListCreateDescriptionFromArray(wanted));
    CFRelease(wanted);
    return found.firstObject;
}

static bool bounds_of(NSDictionary *info, CGRect *out) {
    NSDictionary *bounds = info[(__bridge NSString *)kCGWindowBounds];
    return bounds != nil && CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)bounds, out);
}

void rt_desktop_window_prepare_toast(int64_t handle) {
    rt_on_main(^{
        NSWindow *window = window_of(handle);
        window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary |
                                    NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle;
        window.animationBehavior = NSWindowAnimationBehaviorNone;
        window.hidesOnDeactivate = NO;
        window.canHide = NO;
        window.excludedFromWindowsMenu = YES;
    });
}

@interface NSWindow (RtKeys)
- (void)setAllowsKey:(BOOL)allows;
@end

void rt_desktop_window_set_activatable(int64_t handle, int32_t activatable) {
    rt_on_main(^{
        // The panel of `ui` says itself whether it takes the keyboard; it does so without bringing the app to the front.
        NSWindow *window = window_of(handle);
        if ([window respondsToSelector:@selector(setAllowsKey:)]) [window setAllowsKey:activatable != 0];
        if (activatable) [window makeKeyAndOrderFront:nil];
        else if (window.isKeyWindow) [window resignKeyWindow];
    });
}

// Fills left, top, right, bottom and the dpi.
static int32_t work_area(NSScreen *screen, int32_t *out) {
    if (screen == nil) return 0;
    out[4] = POINTS_DPI;
    return copy_rect(turned(screen.visibleFrame), out);
}

// The screen that shows most of a frame, else the nearest one. The frame counts from the top left.
static NSScreen *screen_around(CGRect rect) {
    NSScreen *best = nil;
    CGFloat most = 0, nearest = CGFLOAT_MAX;
    for (NSScreen *screen in NSScreen.screens) {
        CGRect frame = turned(screen.frame);
        CGRect common = CGRectIntersection(frame, rect);
        CGFloat area = CGRectIsNull(common) ? 0 : common.size.width * common.size.height;
        CGFloat dx = fmax(fmax(CGRectGetMinX(frame) - CGRectGetMidX(rect), CGRectGetMidX(rect) - CGRectGetMaxX(frame)), 0);
        CGFloat dy = fmax(fmax(CGRectGetMinY(frame) - CGRectGetMidY(rect), CGRectGetMidY(rect) - CGRectGetMaxY(frame)), 0);
        CGFloat away = dx * dx + dy * dy;
        if (area > most || (most == 0 && away < nearest)) {
            best = screen;
            most = area;
            nearest = away;
        }
    }
    return best;
}

int32_t rt_desktop_window_work_area(int64_t handle, int32_t *out, size_t len) {
    if (len < 5) return 0;
    @autoreleasepool {
        CGRect bounds;
        return bounds_of(info_of(handle), &bounds) ? work_area(screen_around(bounds), out) : 0;
    }
}

int32_t rt_desktop_work_area_at(int32_t x, int32_t y, int32_t *out, size_t len) {
    if (len < 5) return 0;
    @autoreleasepool { return work_area(screen_around(CGRectMake(x, y, 1, 1)), out); }
}

int32_t rt_desktop_work_area_around(int32_t left, int32_t top, int32_t right, int32_t bottom, int32_t *out, size_t len) {
    if (len < 5) return 0;
    @autoreleasepool { return work_area(screen_around(CGRectMake(left, top, right - left, bottom - top)), out); }
}

void rt_desktop_window_place(int64_t handle, int32_t x, int32_t y, int32_t width, int32_t height, int32_t topmost) {
    rt_on_main(^{
        NSWindow *window = window_of(handle);
        [window setFrame:turned(NSMakeRect(x, y, width, height)) display:NO];
        if (topmost) {
            window.level = NSStatusWindowLevel;
            [window orderFrontRegardless];
        }
    });
}

int32_t rt_desktop_window_is_topmost(int64_t handle) {
    @autoreleasepool { return [info_of(handle)[(__bridge NSString *)kCGWindowLayer] intValue] > 0 ? 1 : 0; }
}

int64_t rt_desktop_window_above(int64_t handle) {
    if (handle <= 0 || handle > UINT32_MAX) return 0;
    @autoreleasepool {
        // From front to back, so the last one is the nearest.
        NSArray *above = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenAboveWindow, (CGWindowID)handle));
        return [above.lastObject[(__bridge NSString *)kCGWindowNumber] longLongValue];
    }
}

void rt_desktop_window_insert_after(int64_t handle, int64_t after) {
    rt_on_main(^{
        NSWindow *window = window_of(handle);
        if (after == TOPMOST || after == NOT_TOPMOST) {
            window.level = after == TOPMOST ? NSStatusWindowLevel : NSNormalWindowLevel;
            [window orderFrontRegardless];
            return;
        }
        window.level = [info_of(after)[(__bridge NSString *)kCGWindowLayer] integerValue];
        [window orderWindow:NSWindowBelow relativeTo:(NSInteger)after];
    });
}

void rt_desktop_window_show_inactive(int64_t handle) { rt_on_main(^{ [window_of(handle) orderFrontRegardless]; }); }

void rt_desktop_window_hide(int64_t handle) { rt_on_main(^{ [window_of(handle) orderOut:nil]; }); }

void rt_desktop_window_restore_and_raise(int64_t handle) {
    rt_on_main(^{
        NSWindow *window = window_of(handle);
        if (window == nil) return;
        [NSApp unhideWithoutActivation];
        if (window.isMiniaturized) [window deminiaturize:nil];
        [window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    });
}

void rt_desktop_window_exclude_from_capture(int64_t handle) { rt_on_main(^{ window_of(handle).sharingType = NSWindowSharingNone; }); }

void rt_desktop_window_click_through(int64_t handle) { rt_on_main(^{ window_of(handle).ignoresMouseEvents = YES; }); }

int32_t rt_desktop_window_pointer_over(int64_t handle) {
    @autoreleasepool { return handle > 0 && [NSWindow windowNumberAtPoint:NSEvent.mouseLocation belowWindowWithWindowNumber:0] == (NSInteger)handle ? 1 : 0; }
}

// The visible windows of this process, one per line: `handle TAB top TAB title`. Only the main thread knows them.
int64_t rt_desktop_own_windows(uint8_t *buf, size_t cap) {
    if (NSApp == nil || ![NSThread isMainThread]) return -1;
    @autoreleasepool {
        NSMutableString *list = [NSMutableString string];
        for (NSWindow *window in NSApp.windows) {
            if (window.windowNumber <= 0 || !(window.isVisible || window.isMiniaturized)) continue;
            NSString *title = [[window.title stringByReplacingOccurrencesOfString:@"\n" withString:@" "] stringByReplacingOccurrencesOfString:@"\t" withString:@" "];
            [list appendFormat:@"%ld\t%ld\t%@\n", (long)window.windowNumber, lround(turned(window.frame).origin.y), title];
        }
        return rt_give(list, buf, cap);
    }
}

int32_t rt_desktop_window_minimized(int64_t handle) {
    if (![NSThread isMainThread]) return 0;
    @autoreleasepool { return window_of(handle).isMiniaturized ? 1 : 0; }
}

int32_t rt_desktop_window_rect(int64_t handle, int32_t *out, size_t len) {
    if (len < 4) return 0;
    @autoreleasepool {
        CGRect bounds;
        return bounds_of(info_of(handle), &bounds) ? copy_rect(bounds, out) : 0;
    }
}

// Nothing for a window that is minimized, hidden or on another space.
int32_t rt_desktop_window_visible_frame(int64_t handle, int32_t *out, size_t len) {
    if (len < 4) return 0;
    @autoreleasepool {
        NSDictionary *info = info_of(handle);
        CGRect bounds;
        if (![info[(__bridge NSString *)kCGWindowIsOnscreen] boolValue] || !bounds_of(info, &bounds)) return 0;
        return copy_rect(bounds, out);
    }
}

// A screen by the number the system gives it (CGDirectDisplayID), or by its place in the list.
int32_t rt_desktop_screen_frame(uint32_t index, int32_t *out, size_t len) {
    CGDirectDisplayID screens[32];
    uint32_t count = 0;
    if (len < 4 || CGGetActiveDisplayList(32, screens, &count) != kCGErrorSuccess) return 0;
    for (uint32_t i = 0; i < count; i++) if (screens[i] == index) return copy_rect(CGDisplayBounds(index), out);
    return index < count ? copy_rect(CGDisplayBounds(screens[index]), out) : 0;
}

// macOS tells a program without a permission nothing about Focus; its own notifications respect it anyway.
int32_t rt_desktop_system_quiet(void) { return 0; }

void rt_desktop_window_flash(int64_t handle, int32_t on) {
    if (handle <= 0) return;
    rt_on_main(^{
        static NSInteger asked = 0;
        // The icon in the Dock jumps once, and not while the app is in front.
        if (asked != 0) [NSApp cancelUserAttentionRequest:asked];
        asked = on ? [NSApp requestUserAttention:NSInformationalRequest] : 0;
    });
}

uint32_t rt_desktop_window_small_icon_size(int64_t handle) {
    (void)handle;
    return 16;
}

uint32_t rt_desktop_window_dpi(int64_t handle) {
    (void)handle;
    return POINTS_DPI;
}

// The badge on the icon in the Dock, which macOS draws from the text in `description`. Size 0 removes it.
int32_t rt_desktop_window_set_overlay(int64_t handle, const uint8_t *bgra, size_t len, uint32_t size, const uint8_t *description, size_t description_len) {
    (void)bgra;
    (void)len;
    if (handle <= 0) return 0;
    NSString *label = size > 0 ? rt_text(description, description_len) : nil;
    rt_on_main(^{ NSApp.dockTile.badgeLabel = label; });
    return 1;
}

static NSImage *image_of(const uint8_t *bgra, uint32_t size, CGFloat margin) {
    NSData *pixels = [NSData dataWithBytes:bgra length:(size_t)size * size * 4];
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)pixels);
    CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGImageRef picture = CGImageCreate(size, size, 8, 32, (size_t)size * 4, colors, (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaFirst,
                                       provider, NULL, true, kCGRenderingIntentDefault);
    CGColorSpaceRelease(colors);
    CGDataProviderRelease(provider);
    if (picture == NULL) return nil;
    NSImage *plain = [[NSImage alloc] initWithCGImage:picture size:NSMakeSize(size, size)];
    CGImageRelease(picture);
    return [NSImage imageWithSize:plain.size flipped:NO drawingHandler:^BOOL(NSRect rect) {
        NSGraphicsContext.currentContext.imageInterpolation = NSImageInterpolationHigh;
        [plain drawInRect:NSInsetRect(rect, rect.size.width * margin, rect.size.height * margin)];
        return YES;
    }];
}

// The icon in the Dock. A window has none of its own, so the small one is taken as done.
int32_t rt_desktop_window_set_icon(int64_t handle, const uint8_t *bgra, size_t len, uint32_t size, int32_t big) {
    if (handle <= 0 || size == 0 || len != (size_t)size * size * 4) return 0;
    if (!big) return 1;
    // Icons of macOS leave a tenth of their square free on each side.
    NSImage *image = image_of(bgra, size, 0.1);
    if (image == nil) return 0;
    rt_on_main(^{ NSApp.applicationIconImage = image; });
    return 1;
}

// Does what waits for the main thread, for `ms` or until something was done. 0 on any other thread.
int32_t rt_desktop_main_turn(uint32_t ms) {
    if (![NSThread isMainThread]) return 0;
    @autoreleasepool {
        // Without anything to wait for the loop ends at once.
        if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, ms / 1000.0, true) == kCFRunLoopRunFinished) [NSThread sleepForTimeInterval:ms / 1000.0];
    }
    return 1;
}

int32_t rt_desktop_animations_enabled(void) {
    @autoreleasepool { return NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion ? 0 : 1; }
}
