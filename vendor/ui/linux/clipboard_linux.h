// The clipboard in any format, for the app's own C code (bloody-teams patch, see vendor/PATCH.md). On Wayland only the
// connection of a window may set or read it, so these find a window of this program and answer 0 without one.
#pragma once
#include <stdint.h>

typedef struct BloodClipItem { const char *mime; const uint8_t *data; uint64_t len; } BloodClipItem;

// Replaces the clipboard with these formats, which are copied. 1 when done. Several items may share data under different
// MIME names. With n == 0 it empties the clipboard.
uint64_t blood_linux_clip_set(const BloodClipItem *items, uint32_t n);

// The length of the clipboard's data in `mime`, copied when it fits `cap`; 0 when absent. Waits about a second at most
// for a program that does not answer, and takes no more than 256 MB.
uint64_t blood_linux_clip_get(const char *mime, uint8_t *out, uint64_t cap);
