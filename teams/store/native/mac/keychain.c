// The credentials of teams.store in the login keychain, as generic passwords of the service `target`.
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <stdlib.h>
#include <string.h>

#include "../posix/credentials.h"

// The item `target`, with room for more keys.
static CFMutableDictionaryRef item(const char *target) {
    CFMutableDictionaryRef query = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFStringRef service = CFStringCreateWithCString(NULL, target, kCFStringEncodingUTF8);
    if (query && service) {
        CFDictionarySetValue(query, kSecClass, kSecClassGenericPassword);
        CFDictionarySetValue(query, kSecAttrService, service);
    } else if (query) {
        CFRelease(query);
        query = NULL;
    }
    if (service) CFRelease(service);
    return query;
}

int32_t rt_store_system_cred_set(const char *target, const char *user, const uint8_t *secret, size_t len) {
    CFMutableDictionaryRef query = item(target);
    CFMutableDictionaryRef values = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDataRef data = CFDataCreate(NULL, secret, (CFIndex)len);
    CFStringRef account = CFStringCreateWithCString(NULL, user, kCFStringEncodingUTF8);
    OSStatus status = errSecParam;
    if (query && values && data && account) {
        CFDictionarySetValue(values, kSecValueData, data);
        CFDictionarySetValue(values, kSecAttrAccount, account);
        status = SecItemUpdate(query, values);
        if (status == errSecItemNotFound) {
            CFDictionarySetValue(query, kSecValueData, data);
            CFDictionarySetValue(query, kSecAttrAccount, account);
            status = SecItemAdd(query, NULL);
        }
    }
    if (account) CFRelease(account);
    if (data) CFRelease(data);
    if (values) CFRelease(values);
    if (query) CFRelease(query);
    return status == errSecSuccess ? RT_CRED_OK : RT_CRED_FAILED;
}

int32_t rt_store_system_cred_get(const char *target, uint8_t **secret, size_t *len) {
    *secret = NULL;
    *len = 0;
    CFMutableDictionaryRef query = item(target);
    if (!query) return RT_CRED_FAILED;
    CFDictionarySetValue(query, kSecReturnData, kCFBooleanTrue);
    CFDictionarySetValue(query, kSecMatchLimit, kSecMatchLimitOne);
    CFTypeRef found = NULL;
    OSStatus status = SecItemCopyMatching(query, &found);
    CFRelease(query);
    if (status == errSecItemNotFound) return RT_CRED_NONE;
    int32_t rc = RT_CRED_FAILED;
    if (status == errSecSuccess && found && CFGetTypeID(found) == CFDataGetTypeID()) {
        size_t size = (size_t)CFDataGetLength(found);
        *secret = malloc(size + 1);
        if (*secret) {
            memcpy(*secret, CFDataGetBytePtr(found), size);
            *len = size;
            rc = RT_CRED_OK;
        }
    }
    if (found) CFRelease(found);
    return rc;
}

int32_t rt_store_system_cred_delete(const char *target) {
    CFMutableDictionaryRef query = item(target);
    if (!query) return RT_CRED_FAILED;
    OSStatus status = SecItemDelete(query);
    CFRelease(query);
    return status == errSecSuccess ? RT_CRED_OK : status == errSecItemNotFound ? RT_CRED_NONE : RT_CRED_FAILED;
}
