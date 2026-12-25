// The pictures of flags. Windows' emoji font has none, so they come from the bundled Noto font, whose glyphs are
// PNG files: a sequence of code points becomes a glyph through `cmap` and the ligatures of `GSUB`, and `CBLC`
// says where in `CBDT` its PNG is. The font is ours and never changes, so its tables are taken as they are; the
// bounds checks only keep a bad copy from reading outside of it.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static const uint8_t k_font[] = {
#embed "../assets/fonts/NotoColorEmoji.ttf"
};

static uint32_t u16(size_t at) { return at + 2 <= sizeof k_font ? (uint32_t)k_font[at] << 8 | k_font[at + 1] : 0; }
static uint32_t u32(size_t at) { return u16(at) << 16 | u16(at + 2); }

static size_t table(const char *tag) {
    uint32_t n = u16(4);
    for (uint32_t i = 0; i < n; i++) {
        size_t row = 12 + 16u * (size_t)i;
        if (row + 16 <= sizeof k_font && memcmp(k_font + row, tag, 4) == 0) return u32(row + 8);
    }
    return 0;
}

static uint32_t glyph_of(uint32_t code) {
    size_t cmap = table("cmap");
    uint32_t n = u16(cmap + 2);
    for (uint32_t i = 0; i < n; i++) {
        size_t sub = cmap + u32(cmap + 4 + 8u * i + 4);
        if (u16(sub) != 12) continue;
        uint32_t groups = u32(sub + 12);
        for (uint32_t g = 0; g < groups; g++) {
            size_t row = sub + 16 + 12u * (size_t)g;
            if (row + 12 > sizeof k_font) break;
            if (code >= u32(row) && code <= u32(row + 4)) return u32(row + 8) + code - u32(row);
        }
    }
    return 0;
}

// Where `glyph` stands in a coverage table, or -1.
static int32_t covered(size_t cov, uint32_t glyph) {
    uint32_t n = u16(cov + 2);
    for (uint32_t i = 0; i < n; i++) {
        if (u16(cov) == 1) {
            if (u16(cov + 4 + 2u * i) == glyph) return (int32_t)i;
        } else {
            size_t row = cov + 4 + 6u * i;
            if (glyph >= u16(row) && glyph <= u16(row + 2)) return (int32_t)(u16(row + 4) + glyph - u16(row));
        }
    }
    return -1;
}

// The one glyph `n` glyphs join into, by the ligature lookups of the font.
static uint32_t ligature(const uint32_t *glyphs, size_t n) {
    size_t list = table("GSUB");
    list += u16(list + 8);
    for (uint32_t l = 0; l < u16(list); l++) {
        size_t look = list + u16(list + 2 + 2u * l);
        if (u16(look) != 4) continue;
        for (uint32_t s = 0; s < u16(look + 4); s++) {
            size_t sub = look + u16(look + 6 + 2u * s);
            int32_t at = covered(sub + u16(sub + 2), glyphs[0]);
            if (at < 0) continue;
            size_t set = sub + u16(sub + 6 + 2u * (uint32_t)at);
            for (uint32_t k = 0; k < u16(set); k++) {
                size_t lig = set + u16(set + 2 + 2u * k);
                if (u16(lig + 2) != n) continue;
                size_t same = 1;
                while (same < n && u16(lig + 4 + 2u * (same - 1)) == glyphs[same]) same++;
                if (same == n) return u16(lig);
            }
        }
    }
    return 0;
}

// The length of the PNG of the emoji `codes`, or 0 when the font has none. Copies it to `out` when it fits.
uint64_t rt_ui_kit_noto(const uint32_t *codes, size_t n, uint8_t *out, size_t out_cap) {
    uint32_t glyphs[16];
    if (n == 0 || n > 16) return 0;
    for (size_t i = 0; i < n; i++) {
        glyphs[i] = glyph_of(codes[i]);
        if (glyphs[i] == 0) return 0;
    }
    uint32_t glyph = n == 1 ? glyphs[0] : ligature(glyphs, n);
    if (glyph == 0) return 0;
    // One strike; its index tables have an offset per glyph (format 1) and PNGs with small metrics (format 17).
    size_t cblc = table("CBLC"), cbdt = table("CBDT");
    size_t tables = cblc + u32(cblc + 8);
    for (uint32_t i = 0; i < u32(cblc + 16); i++) {
        size_t row = tables + 8u * i;
        if (glyph < u16(row) || glyph > u16(row + 2)) continue;
        size_t head = tables + u32(row + 4);
        if (u16(head) != 1 || u16(head + 2) != 17) continue;
        size_t at = cbdt + u32(head + 4) + u32(head + 8 + 4u * (size_t)(glyph - u16(row)));
        size_t len = u32(at + 5);
        if (len == 0 || at + 9 + len > sizeof k_font) return 0;
        if (out && out_cap >= len) memcpy(out, k_font + at + 9, len);
        return len;
    }
    return 0;
}
