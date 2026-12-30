// The pictures of flags and keycaps, which Windows' emoji font lacks. tools/pack-noto-flags.py takes them out of the Noto font beside the pack:
// "NTF1", their number, for each the offset and length of its code points and of its PNG, sorted by the number of code points and then by them.
// All numbers are 32 bits, little-endian. The pack is ours, so its table is taken as it is.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

_Alignas(4) static const uint8_t k_pack[] = {
#embed "../assets/fonts/noto-flags.bin"
};

static uint32_t number(size_t at) {
    uint32_t v;
    memcpy(&v, k_pack + at, 4);
    return v;
}

// The length of the PNG of the emoji `codes`, or 0 when the pack has none. Copies it to `out` when it fits.
uint64_t rt_ui_kit_noto(const uint32_t *codes, size_t n, uint8_t *out, size_t out_cap) {
    size_t low = 0, high = number(4);
    while (low < high) {
        size_t middle = low + (high - low) / 2, row = 8 + 16 * middle;
        size_t have = number(row + 4);
        int order = n < have ? -1 : n > have ? 1 : 0;
        for (size_t i = 0; order == 0 && i < n; i++) {
            uint32_t code = number(number(row) + 4 * i);
            order = codes[i] < code ? -1 : codes[i] > code ? 1 : 0;
        }
        if (order == 0) {
            size_t len = number(row + 12);
            if (out && out_cap >= len) memcpy(out, k_pack + number(row + 8), len);
            return len;
        }
        if (order < 0) high = middle; else low = middle + 1;
    }
    return 0;
}

uint64_t rt_ui_kit_noto_count(void) { return number(4); }

// Copies the code points of entry `ix` into `out` and returns their count, or 0 past the end.
uint64_t rt_ui_kit_noto_codes(uint64_t ix, uint32_t *out, size_t out_cap) {
    if (ix >= number(4)) return 0;
    size_t row = 8 + 16 * (size_t)ix;
    size_t n = number(row + 4);
    size_t off = number(row);
    for (size_t i = 0; i < n && i < out_cap; i++) out[i] = number(off + 4 * i);
    return n;
}
