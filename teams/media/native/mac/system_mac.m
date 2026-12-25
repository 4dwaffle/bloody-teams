// Keeps the Mac and its display awake during a call, and lets the capture of a screen run.
#import <Foundation/Foundation.h>
#import <IOKit/pwr_mgt/IOPMLib.h>

// 0 when macOS does not give an assertion.
uint64_t rt_media_awake_acquire(const uint8_t *reason, uint64_t reason_len) {
    @autoreleasepool {
        NSString *text = [[NSString alloc] initWithBytes:reason length:(NSUInteger)reason_len encoding:NSUTF8StringEncoding];
        IOPMAssertionID assertion = kIOPMNullAssertionID;
        // An awake display keeps the computer awake too.
        const IOReturn made = IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep, kIOPMAssertionLevelOn, (__bridge CFStringRef)(text ?: @"Call"), &assertion);
        return made == kIOReturnSuccess ? assertion : 0;
    }
}
void rt_media_awake_release(uint64_t handle) {
    if (handle) IOPMAssertionRelease((IOPMAssertionID)handle);
}

int32_t rt_media_shareable_window(uint64_t id) {
    (void)id;
    return 1;
}

// The dialog of the system also gives the permission; a list of our own would ask for all of the screen.
int32_t rt_media_screen_picks(void) { return 1; }

void rt_media_screen_turn(void) {
    @autoreleasepool {
        while (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true) == kCFRunLoopRunHandledSource) {}
    }
}
