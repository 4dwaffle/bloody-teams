// The clipboard, the watch on theme folders and the look of the system, on macOS. Kinds of the clipboard: 1 UTF-8 text, 2 HTML,
// 3 file paths split by newlines, 4 a picture as PNG.
#import <AppKit/AppKit.h>
#import <CoreServices/CoreServices.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

// ---- Clipboard ----

static NSData *files_on(NSPasteboard *board) {
    NSArray<NSURL *> *urls = [board readObjectsForClasses:@[ NSURL.class ] options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
    NSMutableArray<NSString *> *paths = [NSMutableArray array];
    for (NSURL *url in urls) if (url.path && ![url.path containsString:@"\n"]) [paths addObject:url.path];
    return [[paths componentsJoinedByString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
}

static NSData *picture_on(NSPasteboard *board) {
    NSData *png = [board dataForType:NSPasteboardTypePNG];
    if (png) return png;
    // Many programs put a TIFF there.
    NSData *tiff = [board dataForType:NSPasteboardTypeTIFF];
    NSBitmapImageRep *picture = tiff ? [NSBitmapImageRep imageRepWithData:tiff] : nil;
    return [picture representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
}

// The length of `kind` on the clipboard, 0 when it is not there; copied when it fits `cap`.
uint64_t rt_ui_kit_clip_get(uint64_t kind, uint8_t *out, uint64_t cap) {
    @autoreleasepool {
        NSPasteboard *board = NSPasteboard.generalPasteboard;
        NSData *found = nil;
        switch (kind) {
        case 1: found = [[board stringForType:NSPasteboardTypeString] dataUsingEncoding:NSUTF8StringEncoding]; break;
        case 2: found = [[board stringForType:NSPasteboardTypeHTML] dataUsingEncoding:NSUTF8StringEncoding]; break;
        case 3: found = files_on(board); break;
        case 4: found = picture_on(board); break;
        }
        if (found.length && found.length <= cap) memcpy(out, found.bytes, found.length);
        return found.length;
    }
}

static NSString *text_of(const uint8_t *text, uint64_t len) { return [[NSString alloc] initWithBytes:text length:len encoding:NSUTF8StringEncoding]; }

// Replaces the clipboard with what is not empty: text, HTML, files and a PNG.
uint64_t rt_ui_kit_clip_set(const uint8_t *text, uint64_t text_len, const uint8_t *html, uint64_t html_len, const uint8_t *files, uint64_t files_len,
                            const uint8_t *png, uint64_t png_len) {
    @autoreleasepool {
        NSPasteboard *board = NSPasteboard.generalPasteboard;
        NSMutableArray<id<NSPasteboardWriting>> *items = [NSMutableArray array];
        NSPasteboardItem *item = [[NSPasteboardItem alloc] init];
        NSString *plain = text_len ? text_of(text, text_len) : nil, *page = html_len ? text_of(html, html_len) : nil;
        if (plain) [item setString:plain forType:NSPasteboardTypeString];
        if (page) [item setString:page forType:NSPasteboardTypeHTML];
        if (png_len) [item setData:[NSData dataWithBytes:png length:png_len] forType:NSPasteboardTypePNG];
        if (item.types.count) [items addObject:item];
        for (NSString *path in files_len ? [text_of(files, files_len) componentsSeparatedByString:@"\n"] : @[]) {
            if (path.length) [items addObject:[NSURL fileURLWithPath:path]];
        }
        [board clearContents];
        return !items.count || [board writeObjects:items] ? 1 : 0;
    }
}

// ---- Watch ----
// Says when something in a set of folders changed. Folders are watched, not files, because editors and desktops
// replace a file (or the folder holding it) instead of writing into it.

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t told;
    bool changed, stopped;
    FSEventStreamRef stream;
    CFArrayRef folders;
} Watch;

static void on_change(ConstFSEventStreamRef stream, void *context, size_t count, void *paths, const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
    (void)stream, (void)ids;
    Watch *w = context;
    bool ours = false;
    @autoreleasepool {
        // The stream tells about everything below a folder too.
        NSArray<NSString *> *folders = (__bridge NSArray *)w->folders, *changed = (__bridge NSArray *)paths;
        const FSEventStreamEventFlags gone = kFSEventStreamEventFlagItemRemoved | kFSEventStreamEventFlagItemRenamed;
        for (size_t i = 0; i < count; i++) {
            // That a folder was made may come late, after the watch over it began.
            if ([folders containsObject:changed[i]]) ours |= (flags[i] & kFSEventStreamEventFlagItemCreated) == 0 || (flags[i] & gone) != 0;
            else ours |= [folders containsObject:changed[i].stringByDeletingLastPathComponent];
        }
    }
    if (!ours) return;
    pthread_mutex_lock(&w->lock);
    w->changed = true;
    pthread_cond_broadcast(&w->told);
    pthread_mutex_unlock(&w->lock);
}

// `dirs` are paths split by newlines. One that is not there is left out.
uint64_t rt_ui_kit_watch_open(const uint8_t *dirs, uint64_t len) {
    @autoreleasepool {
        Watch *w = calloc(1, sizeof *w);
        if (!w) return 0;
        pthread_mutex_init(&w->lock, NULL);
        pthread_cond_init(&w->told, NULL);
        NSMutableArray<NSString *> *folders = [NSMutableArray array];
        for (NSString *path in [text_of(dirs, len) componentsSeparatedByString:@"\n"]) {
            char real[PATH_MAX];
            if (path.length && realpath(path.fileSystemRepresentation, real)) [folders addObject:@(real)];
        }
        w->folders = CFBridgingRetain(folders);
        if (folders.count) {
            FSEventStreamContext context = {.info = w};
            w->stream = FSEventStreamCreate(NULL, on_change, &context, w->folders, kFSEventStreamEventIdSinceNow, 0.05,
                                            kFSEventStreamCreateFlagUseCFTypes | kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer);
        }
        if (w->stream) {
            FSEventStreamSetDispatchQueue(w->stream, dispatch_queue_create("bloody-teams.watch", DISPATCH_QUEUE_SERIAL));
            FSEventStreamStart(w->stream);
        }
        return (uint64_t)(uintptr_t)w;
    }
}

// 1 when something changed, 0 when `ms` passed, 2 after `stop`.
uint64_t rt_ui_kit_watch_wait(uint64_t watch, uint64_t ms) {
    Watch *w = (Watch *)(uintptr_t)watch;
    if (!w) return 2;
    if (ms > UINT32_MAX) ms = UINT32_MAX;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += (time_t)(ms / 1000);
    until.tv_nsec += (long)(ms % 1000) * 1000000;
    if (until.tv_nsec >= 1000000000) until.tv_sec++, until.tv_nsec -= 1000000000;
    pthread_mutex_lock(&w->lock);
    while (!w->changed && !w->stopped && pthread_cond_timedwait(&w->told, &w->lock, &until) == 0) {}
    uint64_t answer = w->stopped ? 2 : w->changed;
    w->changed = false;
    pthread_mutex_unlock(&w->lock);
    return answer;
}

// Ends a `wait` on another thread.
void rt_ui_kit_watch_stop(uint64_t watch) {
    Watch *w = (Watch *)(uintptr_t)watch;
    if (!w) return;
    pthread_mutex_lock(&w->lock);
    w->stopped = true;
    pthread_cond_broadcast(&w->told);
    pthread_mutex_unlock(&w->lock);
}

// Only after the last `wait` has returned.
void rt_ui_kit_watch_close(uint64_t watch) {
    Watch *w = (Watch *)(uintptr_t)watch;
    if (!w) return;
    if (w->stream) {
        FSEventStreamStop(w->stream);
        FSEventStreamInvalidate(w->stream);
        FSEventStreamRelease(w->stream);
    }
    CFRelease(w->folders);
    pthread_cond_destroy(&w->told);
    pthread_mutex_destroy(&w->lock);
    free(w);
}

// 1 when the user wants high contrast, 2 when apps should be dark, 4 when animations are off.
uint64_t rt_ui_kit_system_look(void) {
    @autoreleasepool {
        uint64_t out = 0;
        NSWorkspace *space = NSWorkspace.sharedWorkspace;
        if (space.accessibilityDisplayShouldIncreaseContrast) out |= 1;
        CFPreferencesAppSynchronize(kCFPreferencesAnyApplication);
        NSString *style = CFBridgingRelease(CFPreferencesCopyValue(CFSTR("AppleInterfaceStyle"), kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost));
        if ([style isKindOfClass:NSString.class] && [style isEqualToString:@"Dark"]) out |= 2;
        if (space.accessibilityDisplayShouldReduceMotion) out |= 4;
        return out;
    }
}
