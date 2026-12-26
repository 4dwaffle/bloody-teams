// The item in the menu bar with its menu.
//
// The menu arrives as one entry per line: `depth TAB kind TAB flags TAB id TAB label`.
// Kinds: i item, c check item, m submenu, s separator. Flags: 1 enabled, 2 checked.
#include "rt.h"
#import <AppKit/AppKit.h>
#include <stdatomic.h>

#define MAX_DEPTH 8
// As high as the pictures of other items.
#define ICON_POINTS 18

static rt_queue_t g_clicks = RT_QUEUE_INIT;
static _Atomic uint64_t g_waker;

@interface RtTrayTarget : NSObject
@end
@implementation RtTrayTarget
- (void)chosen:(NSMenuItem *)item {
    const char *id = [item.representedObject UTF8String];
    if (id == NULL) return;
    rt_queue_push(&g_clicks, NULL, id, strlen(id));
    rt_desktop_wake_signal(atomic_load(&g_waker));
}
@end

// Only the main thread touches the item. An item holds its target weakly, so it is kept here.
static NSStatusItem *g_item;
static RtTrayTarget *g_target;

static NSMenu *build_menu(NSString *text, RtTrayTarget *target) {
    NSMenu *levels[MAX_DEPTH] = { [[NSMenu alloc] initWithTitle:@""] };
    levels[0].autoenablesItems = NO;
    for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *fields = [line componentsSeparatedByString:@"\t"];
        if (fields.count < 5) continue;
        NSInteger depth = fields[0].integerValue, flags = fields[2].integerValue;
        if (depth < 0 || depth >= MAX_DEPTH || levels[depth] == nil) continue;
        if ([fields[1] isEqualToString:@"s"]) {
            [levels[depth] addItem:[NSMenuItem separatorItem]];
            continue;
        }
        // Windows takes a single `&` for a shortcut mark.
        NSString *label = [fields[4] stringByReplacingOccurrencesOfString:@"&&" withString:@"&"];
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:label action:NULL keyEquivalent:@""];
        item.enabled = (flags & 1) != 0;
        item.state = (flags & 2) != 0 ? NSControlStateValueOn : NSControlStateValueOff;
        if ([fields[1] isEqualToString:@"m"]) {
            if (depth + 1 >= MAX_DEPTH) continue;
            NSMenu *below = [[NSMenu alloc] initWithTitle:label];
            below.autoenablesItems = NO;
            item.submenu = below;
            levels[depth + 1] = below;
        } else {
            item.representedObject = fields[3];
            item.target = target;
            item.action = @selector(chosen:);
        }
        [levels[depth] addItem:item];
    }
    return levels[0];
}

static NSImage *picture_of(const uint8_t *bgra, uint32_t size) {
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:size pixelsHigh:size bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES
                                                                      isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bitmapFormat:NSBitmapFormatAlphaNonpremultiplied
                                                                   bytesPerRow:(NSInteger)size * 4 bitsPerPixel:32];
    if (rep == nil) return nil;
    uint8_t *to = rep.bitmapData;
    for (size_t at = 0; at < (size_t)size * size * 4; at += 4) {
        to[at] = bgra[at + 2];
        to[at + 1] = bgra[at + 1];
        to[at + 2] = bgra[at];
        to[at + 3] = bgra[at + 3];
    }
    NSImage *image = [[NSImage alloc] initWithSize:NSMakeSize(ICON_POINTS, ICON_POINTS)];
    rep.size = image.size;
    [image addRepresentation:rep];
    return image;
}

static void show(NSImage *picture, NSString *tooltip, NSString *menu) {
    if (picture != nil) g_item.button.image = picture;
    g_item.button.toolTip = tooltip;
    // A click on the item opens the menu, as with the other ones of the menu bar. Its first entry opens the window.
    g_item.menu = build_menu(menu, g_target);
}

int32_t rt_desktop_tray_open(uint64_t waker, const uint8_t *bgra, size_t len, uint32_t size, const uint8_t *tooltip, size_t tooltip_len, const uint8_t *menu, size_t menu_len) {
    if (NSApp == nil || ![NSThread isMainThread] || size == 0 || len != (size_t)size * size * 4) return 0;
    @autoreleasepool {
        NSImage *picture = picture_of(bgra, size);
        if (picture == nil) return 0;
        if (g_item != nil) [NSStatusBar.systemStatusBar removeStatusItem:g_item];
        g_item = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
        if (g_item.button == nil) return 0;
        g_target = [[RtTrayTarget alloc] init];
        atomic_store(&g_waker, waker);
        show(picture, rt_text(tooltip, tooltip_len), rt_text(menu, menu_len));
        return 1;
    }
}

// Size 0 keeps the icon.
int32_t rt_desktop_tray_update(const uint8_t *bgra, size_t len, uint32_t size, const uint8_t *tooltip, size_t tooltip_len, const uint8_t *menu, size_t menu_len) {
    if (g_item == nil || (size > 0 && len != (size_t)size * size * 4)) return 0;
    NSImage *picture = size > 0 ? picture_of(bgra, size) : nil;
    NSString *tip = rt_text(tooltip, tooltip_len), *entries = rt_text(menu, menu_len);
    rt_on_main(^{ if (g_item != nil) show(picture, tip, entries); });
    return 1;
}

void rt_desktop_tray_close(void) {
    atomic_store(&g_waker, 0);
    rt_on_main(^{
        if (g_item != nil) [NSStatusBar.systemStatusBar removeStatusItem:g_item];
        g_item = nil;
        g_target = nil;
    });
}

// The id of the next chosen menu item.
int64_t rt_desktop_tray_next(uint8_t *buf, size_t cap) { return rt_queue_take(&g_clicks, NULL, buf, cap); }

// The menu a description builds, one line per entry again, so tests can read it without an icon.
static void describe(NSMenu *menu, int depth, NSMutableString *out) {
    for (NSMenuItem *item in menu.itemArray) {
        if (item.isSeparatorItem) {
            [out appendFormat:@"%d -off  \n", depth];
            continue;
        }
        [out appendFormat:@"%d %s%s%s %@ %@\n", depth, item.submenu != nil ? ">" : "*", item.isEnabled ? "on" : "off",
                          item.state == NSControlStateValueOn ? "+" : "", item.representedObject ?: @"", item.title];
        if (item.submenu != nil) describe(item.submenu, depth + 1, out);
    }
}

int64_t rt_desktop_tray_describe(const uint8_t *menu, size_t len, uint8_t *buf, size_t cap) {
    @autoreleasepool {
        NSMutableString *out = [NSMutableString string];
        describe(build_menu(rt_text(menu, len), nil), 0, out);
        return rt_give(out, buf, cap);
    }
}
