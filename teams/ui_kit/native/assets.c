// The app's assets, embedded from teams/ui_kit/assets so the program needs no files beside it.
// Compressible assets (TSVs, TTFs, SVG symbols) are packed by tools/pack-ui-assets.py.
// The app icon is served from teams/base to avoid embedding it twice.
// The table is sorted by name for the binary search. assets_tests.blood checks it against the folder.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern uint64_t rt_base_file_len(uint32_t i);
extern void rt_base_file_copy(uint32_t i, uint8_t *out, size_t cap);

typedef struct Asset { const char *name; const uint8_t *data; size_t len; } Asset;

static const uint8_t k_symbols_pack[] = {
#embed "packed/symbols.bin.gz"
};
static const uint8_t a_emoji_en[] = {
#embed "packed/emoji-en.tsv.gz"
};
static const uint8_t a_emoji[] = {
#embed "packed/emoji.tsv.gz"
};
static const uint8_t a_emoticons[] = {
#embed "packed/emoticons.tsv.gz"
};
static const uint8_t a_stickers[] = {
#embed "packed/stickers.tsv.gz"
};
static const uint8_t a_font_bold[] = {
#embed "packed/GoogleSansFlex-Bold.ttf.gz"
};
static const uint8_t a_font_italic[] = {
#embed "packed/GoogleSansFlex-Italic.ttf.gz"
};
static const uint8_t a_font_regular[] = {
#embed "packed/GoogleSansFlex-Regular.ttf.gz"
};
static const uint8_t a_font_semibold[] = {
#embed "packed/GoogleSansFlex-SemiBold.ttf.gz"
};
static const uint8_t a_fe_0[] = {
#embed "../assets/fluent-emoji/1f38c.png"
};
static const uint8_t a_fe_1[] = {
#embed "../assets/fluent-emoji/1f3c1.png"
};
static const uint8_t a_fe_2[] = {
#embed "../assets/fluent-emoji/1f3c3-200d-2640-200d-27a1.png"
};
static const uint8_t a_fe_3[] = {
#embed "../assets/fluent-emoji/1f3c3-200d-2642-200d-27a1.png"
};
static const uint8_t a_fe_4[] = {
#embed "../assets/fluent-emoji/1f3e9.png"
};
static const uint8_t a_fe_5[] = {
#embed "../assets/fluent-emoji/1f3f3-200d-1f308.png"
};
static const uint8_t a_fe_6[] = {
#embed "../assets/fluent-emoji/1f3f3-200d-26a7.png"
};
static const uint8_t a_fe_7[] = {
#embed "../assets/fluent-emoji/1f3f3.png"
};
static const uint8_t a_fe_8[] = {
#embed "../assets/fluent-emoji/1f3f4-200d-2620.png"
};
static const uint8_t a_fe_9[] = {
#embed "../assets/fluent-emoji/1f3f4.png"
};
static const uint8_t a_fe_10[] = {
#embed "../assets/fluent-emoji/1f431.png"
};
static const uint8_t a_fe_11[] = {
#embed "../assets/fluent-emoji/1f468-200d-1f9af-200d-27a1.png"
};
static const uint8_t a_fe_12[] = {
#embed "../assets/fluent-emoji/1f468-200d-1f9bc-200d-27a1.png"
};
static const uint8_t a_fe_13[] = {
#embed "../assets/fluent-emoji/1f468-200d-1f9bd-200d-27a1.png"
};
static const uint8_t a_fe_14[] = {
#embed "../assets/fluent-emoji/1f469-200d-1f37c.png"
};
static const uint8_t a_fe_15[] = {
#embed "../assets/fluent-emoji/1f469-200d-1f9af-200d-27a1.png"
};
static const uint8_t a_fe_16[] = {
#embed "../assets/fluent-emoji/1f469-200d-1f9bc-200d-27a1.png"
};
static const uint8_t a_fe_17[] = {
#embed "../assets/fluent-emoji/1f469-200d-1f9bd-200d-27a1.png"
};
static const uint8_t a_fe_18[] = {
#embed "../assets/fluent-emoji/1f46f-200d-2640.png"
};
static const uint8_t a_fe_19[] = {
#embed "../assets/fluent-emoji/1f46f-200d-2642.png"
};
static const uint8_t a_fe_20[] = {
#embed "../assets/fluent-emoji/1f46f.png"
};
static const uint8_t a_fe_21[] = {
#embed "../assets/fluent-emoji/1f595.png"
};
static const uint8_t a_fe_22[] = {
#embed "../assets/fluent-emoji/1f600.png"
};
static const uint8_t a_fe_23[] = {
#embed "../assets/fluent-emoji/1f61f.png"
};
static const uint8_t a_fe_24[] = {
#embed "../assets/fluent-emoji/1f623.png"
};
static const uint8_t a_fe_25[] = {
#embed "../assets/fluent-emoji/1f633.png"
};
static const uint8_t a_fe_26[] = {
#embed "../assets/fluent-emoji/1f638.png"
};
static const uint8_t a_fe_27[] = {
#embed "../assets/fluent-emoji/1f6a9.png"
};
static const uint8_t a_fe_28[] = {
#embed "../assets/fluent-emoji/1f6b5.png"
};
static const uint8_t a_fe_29[] = {
#embed "../assets/fluent-emoji/1f6b6-200d-2640-200d-27a1.png"
};
static const uint8_t a_fe_30[] = {
#embed "../assets/fluent-emoji/1f6b6-200d-2642-200d-27a1.png"
};
static const uint8_t a_fe_31[] = {
#embed "../assets/fluent-emoji/1f6b6.png"
};
static const uint8_t a_fe_32[] = {
#embed "../assets/fluent-emoji/1f93c-200d-2640.png"
};
static const uint8_t a_fe_33[] = {
#embed "../assets/fluent-emoji/1f93c-200d-2642.png"
};
static const uint8_t a_fe_34[] = {
#embed "../assets/fluent-emoji/1f93c.png"
};
static const uint8_t a_fe_35[] = {
#embed "../assets/fluent-emoji/1f93d.png"
};
static const uint8_t a_fe_36[] = {
#embed "../assets/fluent-emoji/1f93e.png"
};
static const uint8_t a_fe_37[] = {
#embed "../assets/fluent-emoji/1f974.png"
};
static const uint8_t a_fe_38[] = {
#embed "../assets/fluent-emoji/1f9ce-200d-2640-200d-27a1.png"
};
static const uint8_t a_fe_39[] = {
#embed "../assets/fluent-emoji/1f9ce-200d-2642-200d-27a1.png"
};
static const uint8_t a_fe_40[] = {
#embed "../assets/fluent-emoji/1f9ce.png"
};
static const uint8_t a_fe_41[] = {
#embed "../assets/fluent-emoji/1f9d1-200d-1f9af-200d-27a1.png"
};
static const uint8_t a_fe_42[] = {
#embed "../assets/fluent-emoji/1f9d1-200d-1f9bc.png"
};
static const uint8_t a_fe_43[] = {
#embed "../assets/fluent-emoji/1f9d1-200d-1f9bd.png"
};
static const uint8_t a_fe_44[] = {
#embed "../assets/fluent-emoji/1f9d9.png"
};
static const uint8_t a_fe_45[] = {
#embed "../assets/fluent-emoji/1f9f7.png"
};
static const uint8_t a_fe_46[] = {
#embed "../assets/fluent-emoji/23f3.png"
};
static const Asset k_assets[] = {
    { "emoji/emoji-en.tsv", a_emoji_en, sizeof(a_emoji_en) },
    { "emoji/emoji.tsv", a_emoji, sizeof(a_emoji) },
    { "emoticons.tsv", a_emoticons, sizeof(a_emoticons) },
    { "fluent-emoji/1f38c.png", a_fe_0, sizeof(a_fe_0) },
    { "fluent-emoji/1f3c1.png", a_fe_1, sizeof(a_fe_1) },
    { "fluent-emoji/1f3c3-200d-2640-200d-27a1.png", a_fe_2, sizeof(a_fe_2) },
    { "fluent-emoji/1f3c3-200d-2642-200d-27a1.png", a_fe_3, sizeof(a_fe_3) },
    { "fluent-emoji/1f3e9.png", a_fe_4, sizeof(a_fe_4) },
    { "fluent-emoji/1f3f3-200d-1f308.png", a_fe_5, sizeof(a_fe_5) },
    { "fluent-emoji/1f3f3-200d-26a7.png", a_fe_6, sizeof(a_fe_6) },
    { "fluent-emoji/1f3f3.png", a_fe_7, sizeof(a_fe_7) },
    { "fluent-emoji/1f3f4-200d-2620.png", a_fe_8, sizeof(a_fe_8) },
    { "fluent-emoji/1f3f4.png", a_fe_9, sizeof(a_fe_9) },
    { "fluent-emoji/1f431.png", a_fe_10, sizeof(a_fe_10) },
    { "fluent-emoji/1f468-200d-1f9af-200d-27a1.png", a_fe_11, sizeof(a_fe_11) },
    { "fluent-emoji/1f468-200d-1f9bc-200d-27a1.png", a_fe_12, sizeof(a_fe_12) },
    { "fluent-emoji/1f468-200d-1f9bd-200d-27a1.png", a_fe_13, sizeof(a_fe_13) },
    { "fluent-emoji/1f469-200d-1f37c.png", a_fe_14, sizeof(a_fe_14) },
    { "fluent-emoji/1f469-200d-1f9af-200d-27a1.png", a_fe_15, sizeof(a_fe_15) },
    { "fluent-emoji/1f469-200d-1f9bc-200d-27a1.png", a_fe_16, sizeof(a_fe_16) },
    { "fluent-emoji/1f469-200d-1f9bd-200d-27a1.png", a_fe_17, sizeof(a_fe_17) },
    { "fluent-emoji/1f46f-200d-2640.png", a_fe_18, sizeof(a_fe_18) },
    { "fluent-emoji/1f46f-200d-2642.png", a_fe_19, sizeof(a_fe_19) },
    { "fluent-emoji/1f46f.png", a_fe_20, sizeof(a_fe_20) },
    { "fluent-emoji/1f595.png", a_fe_21, sizeof(a_fe_21) },
    { "fluent-emoji/1f600.png", a_fe_22, sizeof(a_fe_22) },
    { "fluent-emoji/1f61f.png", a_fe_23, sizeof(a_fe_23) },
    { "fluent-emoji/1f623.png", a_fe_24, sizeof(a_fe_24) },
    { "fluent-emoji/1f633.png", a_fe_25, sizeof(a_fe_25) },
    { "fluent-emoji/1f638.png", a_fe_26, sizeof(a_fe_26) },
    { "fluent-emoji/1f6a9.png", a_fe_27, sizeof(a_fe_27) },
    { "fluent-emoji/1f6b5.png", a_fe_28, sizeof(a_fe_28) },
    { "fluent-emoji/1f6b6-200d-2640-200d-27a1.png", a_fe_29, sizeof(a_fe_29) },
    { "fluent-emoji/1f6b6-200d-2642-200d-27a1.png", a_fe_30, sizeof(a_fe_30) },
    { "fluent-emoji/1f6b6.png", a_fe_31, sizeof(a_fe_31) },
    { "fluent-emoji/1f93c-200d-2640.png", a_fe_32, sizeof(a_fe_32) },
    { "fluent-emoji/1f93c-200d-2642.png", a_fe_33, sizeof(a_fe_33) },
    { "fluent-emoji/1f93c.png", a_fe_34, sizeof(a_fe_34) },
    { "fluent-emoji/1f93d.png", a_fe_35, sizeof(a_fe_35) },
    { "fluent-emoji/1f93e.png", a_fe_36, sizeof(a_fe_36) },
    { "fluent-emoji/1f974.png", a_fe_37, sizeof(a_fe_37) },
    { "fluent-emoji/1f9ce-200d-2640-200d-27a1.png", a_fe_38, sizeof(a_fe_38) },
    { "fluent-emoji/1f9ce-200d-2642-200d-27a1.png", a_fe_39, sizeof(a_fe_39) },
    { "fluent-emoji/1f9ce.png", a_fe_40, sizeof(a_fe_40) },
    { "fluent-emoji/1f9d1-200d-1f9af-200d-27a1.png", a_fe_41, sizeof(a_fe_41) },
    { "fluent-emoji/1f9d1-200d-1f9bc.png", a_fe_42, sizeof(a_fe_42) },
    { "fluent-emoji/1f9d1-200d-1f9bd.png", a_fe_43, sizeof(a_fe_43) },
    { "fluent-emoji/1f9d9.png", a_fe_44, sizeof(a_fe_44) },
    { "fluent-emoji/1f9f7.png", a_fe_45, sizeof(a_fe_45) },
    { "fluent-emoji/23f3.png", a_fe_46, sizeof(a_fe_46) },
    { "fonts/GoogleSansFlex-Bold.ttf", a_font_bold, sizeof(a_font_bold) },
    { "fonts/GoogleSansFlex-Italic.ttf", a_font_italic, sizeof(a_font_italic) },
    { "fonts/GoogleSansFlex-Regular.ttf", a_font_regular, sizeof(a_font_regular) },
    { "fonts/GoogleSansFlex-SemiBold.ttf", a_font_semibold, sizeof(a_font_semibold) },
    { "icon/bloody-teams-256.png", NULL, 0 },
    { "stickers.tsv", a_stickers, sizeof(a_stickers) },
};
#define ASSET_N (sizeof(k_assets) / sizeof(k_assets[0]))

// The length of asset `name`, or 0. Copies it to `out` when it fits.
uint64_t rt_ui_kit_asset(const uint8_t *name, size_t name_len, uint8_t *out, size_t out_cap) {
    size_t lo = 0, hi = ASSET_N;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const Asset *a = &k_assets[mid];
        size_t len = strlen(a->name);
        int c = memcmp(name, a->name, name_len < len ? name_len : len);
        if (c == 0) c = (name_len > len) - (name_len < len);
        if (c == 0) {
            if (!a->data) {
                uint64_t blen = rt_base_file_len(0);
                if (out && out_cap >= blen) rt_base_file_copy(0, out, out_cap);
                return blen;
            }
            if (out && out_cap >= a->len) memcpy(out, a->data, a->len);
            return a->len;
        }
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return 0;
}

uint64_t rt_ui_kit_asset_count(void) { return ASSET_N; }

// Copies the name of asset `ix` and returns its length, or 0 past the end.
uint64_t rt_ui_kit_asset_name(uint64_t ix, uint8_t *out, size_t out_cap) {
    if (ix >= ASSET_N) return 0;
    size_t len = strlen(k_assets[ix].name);
    if (out && out_cap >= len) memcpy(out, k_assets[ix].name, len);
    return len;
}

uint64_t rt_ui_kit_symbols_pack(uint8_t *out, size_t out_cap) {
    if (out && out_cap >= sizeof(k_symbols_pack)) memcpy(out, k_symbols_pack, sizeof(k_symbols_pack));
    return sizeof(k_symbols_pack);
}
