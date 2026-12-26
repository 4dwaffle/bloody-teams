// What only macOS has for teams.base: the formats of the user, the idle time, the start at sign-in and the clipboard.
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <errno.h>

#include "../posix/posix.h"

const char *rt_store_test_folder(void);

static NSString *text_of(const uint8_t *text, size_t len) { return [[NSString alloc] initWithBytes:text length:len encoding:NSUTF8StringEncoding]; }

// The format of the user as `cs-CZ`.
uint64_t rt_base_locale_name(uint8_t *out, size_t cap) {
    @autoreleasepool {
        NSLocale *user = NSLocale.autoupdatingCurrentLocale;
        NSString *language = user.languageCode, *country = user.countryCode;
        if (!language.length) return 0;
        NSString *name = country.length ? [NSString stringWithFormat:@"%@-%@", language, country] : language;
        return rt_base_give(name.UTF8String, out, cap);
    }
}

// A value of the regional format `name`, or of the user's own when `name` is empty.
// `kind`: 0 the first day of the week from Monday as 0, 1 the clock (0 is 12 hours).
uint64_t rt_base_locale_info(const uint8_t *name, size_t name_len, int32_t kind, uint8_t *out, size_t cap) {
    @autoreleasepool {
        NSString *wanted = name_len ? text_of(name, name_len) : nil;
        if (name_len && !wanted) return 0;
        NSLocale *locale = wanted ? [NSLocale localeWithLocaleIdentifier:wanted] : NSLocale.autoupdatingCurrentLocale;
        // Any text makes a locale; one that is no name of a region has none.
        if (wanted && !locale.countryCode.length) return 0;
        if (kind == 0) {
            NSCalendar *calendar = NSCalendar.autoupdatingCurrentCalendar;
            if (wanted) {
                calendar = [NSCalendar calendarWithIdentifier:NSCalendarIdentifierGregorian];
                calendar.locale = locale;
            }
            char day[2] = {(char)('0' + (calendar.firstWeekday + 5) % 7), 0};  // 1 is Sunday
            return rt_base_give(day, out, cap);
        }
        if (kind != 1) return 0;
        NSString *hours = [NSDateFormatter dateFormatFromTemplate:@"j" options:0 locale:locale];
        return rt_base_give([hours containsString:@"a"] ? "0" : "1", out, cap);
    }
}

uint64_t rt_base_ui_language(uint8_t *out, size_t cap) {
    @autoreleasepool {
        NSString *first = NSLocale.preferredLanguages.firstObject;
        return first ? rt_base_give(first.UTF8String, out, cap) : 0;
    }
}

int64_t rt_base_idle_ms(void) {
    double seconds = CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState, kCGAnyInputEventType);
    return seconds >= 0 && seconds < 1e9 ? (int64_t)(seconds * 1000) : -1;
}

// ---- Start at sign-in ----

// A launch agent of the user, which macOS lists under the login items.
static NSString *agent_path(const uint8_t *name, size_t len) {
    NSString *text = text_of(name, len);
    if (!text.length || [text containsString:@"/"]) return nil;
    NSString *folder = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/LaunchAgents"];
    return [folder stringByAppendingPathComponent:[text stringByAppendingString:@".plist"]];
}

bool rt_base_autostart_get(const uint8_t *name, size_t len) {
    @autoreleasepool {
        NSString *path = agent_path(name, len);
        return path && [NSFileManager.defaultManager fileExistsAtPath:path];
    }
}

// An empty command deletes the entry. 0 when it worked, else `errno`. A test program may not touch what starts at a sign-in.
int32_t rt_base_autostart_set(const uint8_t *name, size_t len, const uint8_t *command, size_t command_len) {
    if (*rt_store_test_folder()) return EACCES;
    @autoreleasepool {
        NSString *path = agent_path(name, len);
        if (!path) return EINVAL;
        NSFileManager *files = NSFileManager.defaultManager;
        NSError *error = nil;
        if (command_len == 0) {
            if (![files fileExistsAtPath:path] || [files removeItemAtPath:path error:&error]) return 0;
        } else {
            NSString *line = text_of(command, command_len);
            NSMutableData *parts = [NSMutableData dataWithLength:command_len + 2];
            char *arguments[64];
            int count = line ? rt_base_split_command(line.UTF8String, parts.mutableBytes, arguments, 64) : -1;
            if (count <= 0) return EINVAL;
            NSMutableArray *program = [NSMutableArray array];
            for (int i = 0; i < count; i++) [program addObject:@(arguments[i])];
            NSDictionary *agent = @{
                @"Label" : path.lastPathComponent.stringByDeletingPathExtension,
                @"ProgramArguments" : program,
                @"RunAtLoad" : @YES,
                @"ProcessType" : @"Interactive",
            };
            NSData *data = [NSPropertyListSerialization dataWithPropertyList:agent format:NSPropertyListXMLFormat_v1_0 options:0 error:&error];
            if (data && [files createDirectoryAtPath:path.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:&error] &&
                [data writeToFile:path options:NSDataWritingAtomic error:&error])
                return 0;
        }
        NSError *cause = error.userInfo[NSUnderlyingErrorKey] ?: error;
        return [cause.domain isEqualToString:NSPOSIXErrorDomain] ? (int32_t)cause.code : EIO;
    }
}

// ---- Clipboard ----

bool rt_base_clipboard_image(const uint8_t *png, size_t png_len, const uint8_t *dib, size_t dib_len) {
    (void)dib, (void)dib_len;  // only Windows programs ask for that form
    if (*rt_store_test_folder()) return false;
    @autoreleasepool {
        NSPasteboard *board = NSPasteboard.generalPasteboard;
        [board clearContents];
        return [board setData:[NSData dataWithBytes:png length:png_len] forType:NSPasteboardTypePNG];
    }
}
