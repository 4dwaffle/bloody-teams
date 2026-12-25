// What each system does for the credentials of teams.store. `target` is `<user>.<service>`, as on Windows.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define RT_CRED_OK 0
#define RT_CRED_NONE 1
#define RT_CRED_FAILED 2

int32_t rt_store_system_cred_set(const char *target, const char *user, const uint8_t *secret, size_t len);
// The caller frees `*secret`.
int32_t rt_store_system_cred_get(const char *target, uint8_t **secret, size_t *len);
int32_t rt_store_system_cred_delete(const char *target);

// The folder of a program that `blood test` built, else empty.
const char *rt_store_test_folder(void);
