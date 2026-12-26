// Notifications with buttons and a reply box through UserNotifications.
//
// The app describes a notification in the form Windows takes (`toast_xml`); this reads it. macOS shows notifications only
// for a program in a bundle: without one every function answers as when the platform is missing, and the app shows its own
// cards. Clicks and closes arrive on a thread of the system, go into a queue and wake the notification center.
#include "rt.h"
#import <UserNotifications/UserNotifications.h>
#include <stdatomic.h>

#define EVENT_ACTIVATED 0
#define EVENT_DISMISSED 1
#define EVENT_FAILED 2
// The reasons of Windows: the user closed it.
#define DISMISSED_BY_USER 0
#define UNAVAILABLE (-1)

static rt_queue_t g_events = RT_QUEUE_INIT;
static _Atomic uint64_t g_event_waker;
static atomic_bool g_started;

static bool has_bundle(void) { return NSBundle.mainBundle.bundleIdentifier.length > 0; }

static void push_event(uint32_t id, uint32_t kind, uint32_t value, NSString *arguments, NSString *reply) {
    // The payload is the arguments, a NUL and the reply.
    NSMutableData *payload = [NSMutableData data];
    [payload appendData:[arguments ?: @"" dataUsingEncoding:NSUTF8StringEncoding]];
    [payload appendBytes:"" length:1];
    [payload appendData:[reply ?: @"" dataUsingEncoding:NSUTF8StringEncoding]];
    uint32_t meta[3] = { id, kind, value };
    rt_queue_push(&g_events, meta, payload.bytes, payload.length);
    rt_desktop_wake_signal(atomic_load(&g_event_waker));
}

@interface RtToastDelegate : NSObject <UNUserNotificationCenterDelegate>
@end
@implementation RtToastDelegate
- (void)userNotificationCenter:(UNUserNotificationCenter *)center willPresentNotification:(UNNotification *)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))done {
    (void)center;
    (void)notification;
    // The app decides what is shown, also while it is in front.
    done(UNNotificationPresentationOptionBanner | UNNotificationPresentationOptionList);
}
- (void)userNotificationCenter:(UNUserNotificationCenter *)center didReceiveNotificationResponse:(UNNotificationResponse *)response
         withCompletionHandler:(void (^)(void))done {
    (void)center;
    uint32_t id = [response.notification.request.content.userInfo[@"id"] unsignedIntValue];
    NSString *action = response.actionIdentifier;
    if ([action isEqualToString:UNNotificationDismissActionIdentifier]) {
        push_event(id, EVENT_DISMISSED, DISMISSED_BY_USER, nil, nil);
    } else {
        NSString *reply = [response isKindOfClass:[UNTextInputNotificationResponse class]] ? ((UNTextInputNotificationResponse *)response).userText : nil;
        push_event(id, EVENT_ACTIVATED, 0, [action isEqualToString:UNNotificationDefaultActionIdentifier] ? @"default" : action, reply);
    }
    done();
}
@end

static RtToastDelegate *g_delegate;

// ---- The description of a toast ----

@interface RtToast : NSObject <NSXMLParserDelegate>
@property NSMutableArray<NSString *> *texts;
@property NSMutableArray<UNNotificationAction *> *actions;
@property NSURL *image;
@property NSString *replyHint;
@property NSMutableString *open;
@end
@implementation RtToast
- (void)parser:(NSXMLParser *)parser didStartElement:(NSString *)name namespaceURI:(NSString *)uri qualifiedName:(NSString *)qualified
    attributes:(NSDictionary<NSString *, NSString *> *)with {
    (void)parser;
    (void)uri;
    (void)qualified;
    if ([name isEqualToString:@"text"]) self.open = [NSMutableString string];
    if ([name isEqualToString:@"image"] && with[@"src"] != nil) self.image = [NSURL URLWithString:with[@"src"]];
    if ([name isEqualToString:@"input"]) self.replyHint = with[@"placeHolderContent"] ?: @"";
    if (![name isEqualToString:@"action"]) return;
    NSString *id = with[@"arguments"] ?: @"", *label = with[@"content"] ?: @"";
    if (with[@"hint-inputId"] != nil) {
        [self.actions addObject:[UNTextInputNotificationAction actionWithIdentifier:id title:label options:UNNotificationActionOptionNone
                                                               textInputButtonTitle:label textInputPlaceholder:self.replyHint ?: @""]];
    } else {
        UNNotificationActionOptions options = [with[@"hint-buttonStyle"] isEqualToString:@"Critical"] ? UNNotificationActionOptionDestructive : UNNotificationActionOptionNone;
        [self.actions addObject:[UNNotificationAction actionWithIdentifier:id title:label options:options]];
    }
}
- (void)parser:(NSXMLParser *)parser foundCharacters:(NSString *)text {
    (void)parser;
    [self.open appendString:text];
}
- (void)parser:(NSXMLParser *)parser didEndElement:(NSString *)name namespaceURI:(NSString *)uri qualifiedName:(NSString *)qualified {
    (void)parser;
    (void)uri;
    (void)qualified;
    if (![name isEqualToString:@"text"] || self.open == nil) return;
    [self.texts addObject:self.open];
    self.open = nil;
}
@end

static RtToast *parse(const uint8_t *xml, size_t len) {
    RtToast *toast = [[RtToast alloc] init];
    toast.texts = [NSMutableArray array];
    toast.actions = [NSMutableArray array];
    NSXMLParser *parser = [[NSXMLParser alloc] initWithData:[NSData dataWithBytes:xml length:len]];
    parser.delegate = toast;
    return [parser parse] ? toast : nil;
}

// Reads the toast text without showing anything. 0 when it is well formed.
int32_t rt_desktop_toast_check(const uint8_t *xml, size_t len) {
    @autoreleasepool { return parse(xml, len) != nil ? 0 : -1; }
}

// ---- Showing ----

int32_t rt_desktop_toast_start(const uint8_t *app_id, size_t len, uint64_t waker) {
    (void)app_id;
    (void)len;
    if (!has_bundle()) return UNAVAILABLE;
    @autoreleasepool {
        UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
        static dispatch_once_t once;
        dispatch_once(&once, ^{ g_delegate = [[RtToastDelegate alloc] init]; });
        center.delegate = g_delegate;
        [center requestAuthorizationWithOptions:UNAuthorizationOptionAlert | UNAuthorizationOptionBadge completionHandler:^(BOOL granted, NSError *error) {
            (void)granted;
            (void)error;
        }];
    }
    atomic_store(&g_event_waker, waker);
    atomic_store(&g_started, true);
    return 0;
}

void rt_desktop_toast_stop(void) {
    atomic_store(&g_event_waker, 0);
    atomic_store(&g_started, false);
}

// macOS keeps the events of a notification coming by itself.
void rt_desktop_toast_release(uint32_t id) { (void)id; }

// The picture beside the text. The system moves the file it is given away, so it gets a copy.
static UNNotificationAttachment *picture(NSURL *from) {
    if (from == nil || !from.isFileURL) return nil;
    NSString *name = [NSUUID.UUID.UUIDString stringByAppendingPathExtension:from.pathExtension.length > 0 ? from.pathExtension : @"png"];
    NSURL *copy = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:name]];
    if (![NSFileManager.defaultManager copyItemAtURL:from toURL:copy error:NULL]) return nil;
    UNNotificationAttachment *made = [UNNotificationAttachment attachmentWithIdentifier:@"" URL:copy options:nil error:NULL];
    if (made == nil) [NSFileManager.defaultManager removeItemAtURL:copy error:NULL];
    return made;
}

// Shows a toast. One with the same tag replaces the older one.
int32_t rt_desktop_toast_show(uint32_t id, const uint8_t *tag, size_t tag_len, const uint8_t *xml, size_t xml_len) {
    if (!atomic_load(&g_started)) return UNAVAILABLE;
    @autoreleasepool {
        RtToast *toast = parse(xml, xml_len);
        NSString *name = rt_text(tag, tag_len);
        if (toast == nil || name.length == 0) return UNAVAILABLE;
        UNMutableNotificationContent *content = [[UNMutableNotificationContent alloc] init];
        content.title = toast.texts.count > 0 ? toast.texts[0] : @"";
        content.body = toast.texts.count > 1 ? toast.texts[1] : @"";
        content.userInfo = @{ @"id": @(id) };
        content.threadIdentifier = name;
        UNNotificationAttachment *image = picture(toast.image);
        if (image != nil) content.attachments = @[image];
        // The buttons belong to a category, and there is one for each notification: their texts can differ.
        content.categoryIdentifier = name;
        UNNotificationCategory *category = [UNNotificationCategory categoryWithIdentifier:name actions:toast.actions intentIdentifiers:@[]
                                                                                  options:UNNotificationCategoryOptionCustomDismissAction];
        UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
        static NSMutableDictionary<NSString *, UNNotificationCategory *> *categories;
        static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&lock);
        if (categories == nil) categories = [NSMutableDictionary dictionary];
        categories[name] = category;
        [center setNotificationCategories:[NSSet setWithArray:categories.allValues]];
        pthread_mutex_unlock(&lock);
        [center addNotificationRequest:[UNNotificationRequest requestWithIdentifier:name content:content trigger:nil] withCompletionHandler:^(NSError *error) {
            if (error != nil) push_event(id, EVENT_FAILED, 0, nil, nil);
        }];
    }
    return 0;
}

// Takes a toast off the screen and out of the notification list.
int32_t rt_desktop_toast_remove(uint32_t id, const uint8_t *tag, size_t tag_len) {
    (void)id;
    if (!atomic_load(&g_started)) return UNAVAILABLE;
    @autoreleasepool {
        NSString *name = rt_text(tag, tag_len);
        if (name.length == 0) return UNAVAILABLE;
        UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
        [center removePendingNotificationRequestsWithIdentifiers:@[name]];
        [center removeDeliveredNotificationsWithIdentifiers:@[name]];
    }
    return 0;
}

// Reads the next event into `meta` (toast, kind, value) and `buf`.
int64_t rt_desktop_toast_next(uint32_t *meta, size_t meta_len, uint8_t *buf, size_t cap) {
    if (meta_len < 3) return -1;
    return rt_queue_take(&g_events, meta, buf, cap);
}

// The bundle makes the app known: there is nothing to register, and nothing to take back.
int32_t rt_desktop_app_id_register(const uint8_t *app_id, size_t len, const uint8_t *name, size_t name_len, const uint8_t *icon, size_t icon_len) {
    (void)app_id; (void)len; (void)name; (void)name_len; (void)icon; (void)icon_len;
    return has_bundle() ? 1 : 0;
}

int32_t rt_desktop_app_id_unregister(const uint8_t *app_id, size_t len) {
    (void)app_id; (void)len;
    return 0;
}
