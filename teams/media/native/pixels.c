#include <stddef.h>
#include <stdint.h>

void rt_media_swap_red_blue(uint8_t *pixels, size_t len) {
  for (size_t at = 0; at + 4 <= len; at += 4) {
    const uint8_t blue = pixels[at];
    pixels[at] = pixels[at + 2];
    pixels[at + 2] = blue;
  }
}
