// What the parts of the shim of teams.base share.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// SHA-256 or SHA-512 of three parts, by the system.
bool rt_base_hash(bool sha512, const uint8_t *const parts[3], const size_t lens[3], uint8_t *out, size_t out_len);

bool rt_base_stall_observe(int64_t threshold, int64_t age, bool *reported);
