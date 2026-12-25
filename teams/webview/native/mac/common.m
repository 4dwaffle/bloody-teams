#include "common.h"

struct Event {
    Event *next;
    uint32_t kind;
    uint64_t target, number;
    void *a, *b; // NSData
};

static void *bytes_of(NSString *text) {
    return (__bridge_retained void *)([text ?: @"" dataUsingEncoding:NSUTF8StringEncoding allowLossyConversion:YES] ?: [NSData data]);
}

void push_event(EventQueue *queue, uint32_t kind, uint64_t target, uint64_t number, NSString *a, NSString *b) {
    Event *e = calloc(1, sizeof(*e));
    if (e == NULL) return;
    e->kind = kind;
    e->target = target;
    e->number = number;
    e->a = bytes_of(a);
    e->b = bytes_of(b);
    pthread_mutex_lock(&queue->lock);
    if (queue->last != NULL) queue->last->next = e; else queue->first = e;
    queue->last = e;
    pthread_mutex_unlock(&queue->lock);
}

int32_t pop_event(EventQueue *queue, uint64_t *info, size_t len) {
    pthread_mutex_lock(&queue->lock);
    Event *e = queue->first;
    if (e != NULL) {
        queue->first = e->next;
        if (queue->first == NULL) queue->last = NULL;
    }
    pthread_mutex_unlock(&queue->lock);
    if (e == NULL) return 0;
    uint64_t all[6] = { e->kind, e->target, e->number, ((__bridge NSData *)e->a).length, ((__bridge NSData *)e->b).length, (uint64_t)(uintptr_t)e };
    for (size_t i = 0; i < len && i < 6; i++) info[i] = all[i];
    return 1;
}

// Copies the texts of an event and frees it.
void rt_webview_take(uint64_t token, uint8_t *a, size_t a_len, uint8_t *b, size_t b_len) {
    Event *e = (Event *)(uintptr_t)token;
    if (e == NULL) return;
    @autoreleasepool {
        NSData *first = (__bridge_transfer NSData *)e->a, *second = (__bridge_transfer NSData *)e->b;
        if (a_len > 0 && a_len <= first.length) memcpy(a, first.bytes, a_len);
        if (b_len > 0 && b_len <= second.length) memcpy(b, second.bytes, b_len);
    }
    free(e);
}

void turn_main_loop(double seconds) {
    if (![NSThread isMainThread]) return;
    @autoreleasepool { CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, true); }
}

static void switch_off(id object, NSString *setter) {
    SEL name = NSSelectorFromString(setter);
    if ([object respondsToSelector:name]) ((void (*)(id, SEL, BOOL))[object methodForSelector:name])(object, name, NO);
}

// ---- The store of a profile ----
//
// WebKit keeps the cookies and storage of a store in a folder of its own and names it by a UUID. The app signs out by
// removing the profile folder, so what belongs to a profile must not outlive it: the UUID is made by chance and stands in a
// file in the profile. A store whose UUID stands in no profile any more is removed at the next start, before a page loads.
// The settings of the program list which folder a store was made for, because accounts can have folders anywhere.

static NSString *key_of(NSUUID *id) { return [@"WebViewStore." stringByAppendingString:id.UUIDString]; }

static NSString *id_file(NSString *folder) { return [folder stringByAppendingPathComponent:@"webkit-store"]; }

static NSUUID *id_in(NSString *folder) {
    NSString *text = folder.length > 0 ? [NSString stringWithContentsOfFile:id_file(folder) encoding:NSUTF8StringEncoding error:NULL] : nil;
    return text != nil ? [[NSUUID alloc] initWithUUIDString:[text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]] : nil;
}

// Each store has a setting of its own: two copies of the program that change one list at once would lose an entry, and with
// it a session.
static void list_store(NSUUID *id, NSString *folder) {
    if (folder != nil) [NSUserDefaults.standardUserDefaults setObject:folder forKey:key_of(id)];
    else [NSUserDefaults.standardUserDefaults removeObjectForKey:key_of(id)];
    [NSUserDefaults.standardUserDefaults synchronize];
}

void write_cookies(WKWebsiteDataStore *store, void (^done)(void)) {
    SEL flush = NSSelectorFromString(@"_flushCookiesToDiskWithCompletionHandler:");
    WKHTTPCookieStore *cookies = store.httpCookieStore;
    if (store.isPersistent && [cookies respondsToSelector:flush]) ((void (*)(id, SEL, void (^)(void)))[cookies methodForSelector:flush])(cookies, flush, done);
    else done();
}

// Gives the folder a new UUID. nil when it cannot be written down: nothing would ever remove such a store.
static NSUUID *make_id(NSString *folder) {
    NSUUID *id = NSUUID.UUID;
    // Listed first, so another copy of the program does not take the store for a leftover.
    list_store(id, folder);
    [NSFileManager.defaultManager createDirectoryAtPath:folder withIntermediateDirectories:YES attributes:@{ NSFilePosixPermissions: @0700 } error:NULL];
    if ([id.UUIDString writeToFile:id_file(folder) atomically:YES encoding:NSUTF8StringEncoding error:NULL]) return id;
    list_store(id, nil);
    return nil;
}

WKWebsiteDataStore *store_of(NSString *folder) {
    NSUUID *id = id_in(folder);
    if (id == nil) return [WKWebsiteDataStore nonPersistentDataStore];
    // Kept while the views are closed: WebKit writes cookies when it likes, and forgets the newest ones with the store.
    static NSMutableDictionary<NSUUID *, WKWebsiteDataStore *> *open;
    if (open == nil) open = [NSMutableDictionary dictionary];
    if (open[id] != nil) return open[id];
    WKWebsiteDataStore *store = open[id] = [WKWebsiteDataStore dataStoreForIdentifier:id];
    // Teams renews its tokens in a hidden frame of login.microsoftonline.com. The tracking protection of WebKit takes the
    // cookies of that frame away, and the user would have to sign in every day.
    switch_off(store, @"_setResourceLoadStatisticsEnabled:");
    return store;
}

// Removes the stores of this program that belong to no profile any more.
static void remove_leftovers(void (^done)(void)) {
    // Asked before anything else, WebKit is not set up yet and crashes.
    (void)[WKWebsiteDataStore nonPersistentDataStore];
    [WKWebsiteDataStore fetchAllDataStoreIdentifiers:^(NSArray<NSUUID *> *all) {
        // Read after the stores were counted: whoever made one has listed it before.
        [NSUserDefaults.standardUserDefaults synchronize];
        dispatch_group_t going = dispatch_group_create();
        for (NSUUID *id in all) {
            NSString *folder = [NSUserDefaults.standardUserDefaults stringForKey:key_of(id)];
            if (folder != nil && [id_in(folder) isEqual:id]) continue;
            dispatch_group_enter(going);
            [WKWebsiteDataStore removeDataStoreForIdentifier:id completionHandler:^(NSError *error) {
                if (error == nil) {
                    list_store(id, nil);
                    dispatch_group_leave(going);
                    return;
                }
                // Something still holds the store. It is emptied, and stays listed for the next start.
                [[WKWebsiteDataStore dataStoreForIdentifier:id] removeDataOfTypes:[WKWebsiteDataStore allWebsiteDataTypes] modifiedSince:NSDate.distantPast
                                                                completionHandler:^{ dispatch_group_leave(going); }];
            }];
        }
        dispatch_group_notify(going, dispatch_get_main_queue(), done);
    }];
}

void open_store(NSString *folder, void (^done)(WKWebsiteDataStore *store)) {
    remove_leftovers(^{
        if (folder.length > 0 && id_in(folder) == nil) (void)make_id(folder);
        done(store_of(folder));
    });
}

// Teams on the web serves known browsers only, so the view says which one its engine belongs to.
static NSString *safari_name(void) {
    NSString *version = [NSBundle bundleWithPath:@"/Applications/Safari.app"].infoDictionary[@"CFBundleShortVersionString"];
    return [NSString stringWithFormat:@"Version/%@ Safari/605.1.15", version.length > 0 ? version : @"18.4"];
}

WKWebViewConfiguration *configuration_for(WKWebsiteDataStore *store) {
    WKWebViewConfiguration *made = [[WKWebViewConfiguration alloc] init];
    made.websiteDataStore = store;
    made.applicationNameForUserAgent = safari_name();
    made.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;
    made.preferences.javaScriptCanOpenWindowsAutomatically = YES;
    // The views are hidden most of the time. Their connections live from timers that must not slow down.
    made.preferences.inactiveSchedulingPolicy = WKInactiveSchedulingPolicyNone;
    switch_off(made.preferences, @"_setHiddenPageDOMTimerThrottlingEnabled:");
    switch_off(made.preferences, @"_setPageVisibilityBasedProcessSuppressionEnabled:");
    return made;
}

NSColor *color_of(uint32_t rgb) {
    return [NSColor colorWithSRGBRed:((rgb >> 16) & 255) / 255.0 green:((rgb >> 8) & 255) / 255.0 blue:(rgb & 255) / 255.0 alpha:1.0];
}

void set_page_background(WKWebView *view, uint32_t rgb) {
    view.underPageBackgroundColor = color_of(rgb);
    // Without this the view is white until the page has drawn itself.
    @try { [view setValue:@NO forKey:@"drawsBackground"]; } @catch (NSException *e) { (void)e; }
}

bool is_web_address(NSURL *url) {
    static NSSet *schemes;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ schemes = [NSSet setWithObjects:@"https", @"http", @"about", @"data", @"blob", nil]; });
    return [schemes containsObject:url.scheme.lowercaseString ?: @""];
}
