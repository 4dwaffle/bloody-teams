// Asking for the microphone or the camera.
#pragma once
#import <AVFoundation/AVFoundation.h>
#include "platform.h"

// 1 when the user allows it. Asks the first time, and waits for the answer until `*stop` is set or `limit_ms` is over.
static int allowed(AVMediaType media, NSString *purpose_key, const int32_t *stop, uint32_t limit_ms) {
    const AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:media];
    if (status != AVAuthorizationStatusNotDetermined) return status == AVAuthorizationStatusAuthorized;
    // macOS ends a program that asks without saying why. The app says it in its bundle; one that runs without a bundle
    // has the permissions of the terminal.
    if (![NSBundle.mainBundle objectForInfoDictionaryKey:purpose_key]) return 0;
    __block int32_t answer = -1;
    [AVCaptureDevice requestAccessForMediaType:media completionHandler:^(BOOL granted) { pf_set(&answer, granted ? 1 : 0); }];
    for (uint32_t waited = 0; pf_get(&answer) < 0 && waited < limit_ms && !(stop && pf_get(stop)); waited += 50) pf_sleep_ms(50);
    return pf_get(&answer) == 1;
}
