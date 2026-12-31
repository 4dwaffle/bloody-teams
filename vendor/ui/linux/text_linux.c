// HarfBuzz + FreeType + Fontconfig + FriBidi text for ui on Linux (pkg/ui/linux/text_linux.c): TextRuns
// shaped into 32-byte GlyphInst against one R8 2048x2048 atlas in 4 subpixel bins, and color glyphs
// (emoji), drawn by Cairo, against an RGBA one. The layout rules are those of the other hosts: single
// lines centred on their rect with an ellipsis when they overflow it, and runs taller than 2.2 lines
// wrapped at 1.0 times the face's line height with no paragraph spacing.
#define _POSIX_C_SOURCE 200809L
#include "ui_linux.h"
#include "../ui_ime.h"
#include "../ui_clips.h"
UI_LINUX_DEP_LIB("harfbuzz");
UI_LINUX_DEP_LIB("fontconfig");
UI_LINUX_DEP_LIB("freetype");
UI_LINUX_DEP_LIB("fribidi");
UI_LINUX_DEP_LIB("cairo");
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_OUTLINE_H
#include FT_TRUETYPE_TABLES_H
#include <cairo-ft.h>
#include <fribidi.h>
#include <hb.h>
#include <hb-ot.h>
#include "text_faces.h"

#define GLYPH_BITS   14u
#define GLYPH_CAP    (1u << GLYPH_BITS)
#define FALLBACK_BITS 12u
#define FAMILY_CAP   16u
#define SHAPE_SETS   1024u
#define SHAPE_WAYS   4u
#define SHAPE_CAP    (SHAPE_SETS * SHAPE_WAYS)
#define SHAPE_MAX_BYTES  1024u
#define SHAPE_MAX_GLYPHS 512u
#define MAX_LINES    64u
#define COLOR_DIM    UI_COLOR_ATLAS_DIM
// Largest glyph that fits an empty atlas with its 1 px border, so an oversized glyph is cached empty
// instead of starting the atlas over every frame.
#define GLYPH_MAX_PX        (UI_ATLAS_DIM - 3u)
#define COLOR_MAX_PX        (COLOR_DIM - 3u)
// Above 128 px, keep one raster per glyph instead of four subpixel bins (matches metal_mac.m).
#define GLYPH_SINGLE_BIN_PX 128u
// The number SVG icons have in the glyph map: no face has it.
#define ICON_FACE    0x3FFu
_Static_assert(FACE_CAP <= ICON_FACE, "faces and icons share the glyph key");

typedef struct {
    uint64_t key;
    uint16_t x, y, w, h;
    int16_t  bx, by;
    bool     color;
    bool     used;
} GlyphEntry;

// One shaped glyph: its id in its face, its advance and offsets in pixels, the byte it starts at and its bidi level.
typedef struct {
    uint32_t gid;
    uint32_t cluster;
    float    adv, dx, dy;
    uint16_t face;
    uint8_t  level;
} Shaped;

// `buf` holds a single allocation: `glyph_count` `Shaped` records followed by `byte_len` UTF-8 bytes.
typedef struct {
    uint64_t hash;
    uint64_t last_use;
    uint32_t font_key;
    uint32_t byte_len;
    uint32_t glyph_count;
    float    width_px;
    void    *buf;
    bool     used;
} ShapeEntry;

// A stretch of characters [from, to) of one face, script and direction, and its glyphs [g0, g1).
typedef struct {
    uint32_t from, to, g0, g1;
    hb_script_t script;
    uint16_t face;
    uint8_t  level;
} Run;

typedef struct {
    uint32_t key;
    uint16_t face;
    bool     used;
} FallbackEntry;

typedef struct {
    char     name[128];
    uint32_t weight;
    uint16_t face;
} FamilyEntry;

struct UiText {
    FT_Library   ft;
    float        scale;
    bool         fc_inited;
    bool         sys_tried[7];
    Face        *faces;
    uint32_t     face_n;
    uint16_t     slots[UI_FACE_SLOTS];
    FallbackEntry fallbacks[1u << FALLBACK_BITS];
    FamilyEntry  families[FAMILY_CAP];
    uint32_t     family_n;
    uint64_t     clock;
    GlyphEntry   glyphs[GLYPH_CAP];
    uint8_t     *atlas;
    uint8_t     *color; // COLOR_DIM * COLOR_DIM premultiplied sRGB, made with the first color glyph
    uint32_t     shelf_x, shelf_y, shelf_h;
    uint32_t     color_x, color_y, color_h;
    uint32_t     dirty_y0, dirty_y1;
    uint32_t     color_y0, color_y1;
    // Set when a glyph did not fit: ui_text_begin_frame starts the atlas over.
    bool         atlas_full;
    hb_buffer_t *buf;
    Shaped      *shaped, *visual;
    uint32_t     shaped_cap;
    ShapeEntry   shapes[SHAPE_CAP];
    // Scratch for the text being shaped: one entry for each character.
    uint32_t    *cps, *offs;
    uint8_t     *levels;
    FriBidiCharType *types;
    FriBidiBracketType *brackets;
    Run         *runs;
    uint32_t     cp_cap;
};

static float srgb_to_lin(uint8_t c) {
    float s = (float)c / 255.0f;
    return s <= 0.04045f ? s / 12.92f : powf((s + 0.055f) / 1.055f, 2.4f);
}

static uint16_t open_face(UiText *t, const FaceFile *file) {
    if (!file->set) return NO_FACE;
    for (uint32_t i = 0u; i < t->face_n; i++) {
        const FaceFile *had = &t->faces[i].file;
        if (had->index == file->index && had->oblique == file->oblique && had->bold == file->bold
            && strcmp(had->path, file->path) == 0 && strcmp(had->axes, file->axes) == 0) return (uint16_t)i;
    }
    if (t->face_n == FACE_CAP || !load_face(t->ft, file, &t->faces[t->face_n])) return NO_FACE;
    return (uint16_t)t->face_n++;
}

#include <pthread.h>
static pthread_once_t g_fc_once = PTHREAD_ONCE_INIT;
static bool g_fc_ok = false;

static void fc_init_once(void) {
    g_fc_ok = FcInit() != 0;
}

static bool ensure_fc(UiText *t) {
    if (!t->fc_inited) {
        pthread_once(&g_fc_once, fc_init_once);
        t->fc_inited = g_fc_ok;
    }
    return t->fc_inited;
}

static uint16_t ensure_sys_slot(UiText *t, uint32_t slot) {
    if (slot >= 7u) return NO_FACE;
    if (t->slots[slot] != NO_FACE || t->sys_tried[slot]) return t->slots[slot];
    t->sys_tried[slot] = true;
    if (!ensure_fc(t)) return NO_FACE;
    FaceFile file;
    bool ok = false;
    if (slot < 4u) {
        ok = fc_find(FC_FAMILY, "sans-serif", fc_weight(slot), false, false, &file);
    } else if (slot == UI_FACE_MONO || slot == UI_FACE_TABULAR_MONO) {
        ok = fc_find(FC_FAMILY, "monospace", FC_WEIGHT_REGULAR, false, false, &file);
        if (ok) {
            uint16_t f = open_face(t, &file);
            // The program may have given one of the two a face of its own.
            if (t->slots[UI_FACE_MONO] == NO_FACE) t->slots[UI_FACE_MONO] = f;
            if (t->slots[UI_FACE_TABULAR_MONO] == NO_FACE) t->slots[UI_FACE_TABULAR_MONO] = f;
            t->sys_tried[UI_FACE_MONO] = t->sys_tried[UI_FACE_TABULAR_MONO] = true;
            return f;
        }
        return NO_FACE;
    } else if (slot == UI_FACE_LIGHT) {
        ok = fc_find(FC_FAMILY, "sans-serif", FC_WEIGHT_LIGHT, false, false, &file);
    }
    if (ok) t->slots[slot] = open_face(t, &file);
    return t->slots[slot];
}

// The font that draws `cp` when the run's own does not, NO_FACE when none is installed.
static uint16_t fallback_face(UiText *t, uint32_t cp, bool emoji, bool bold, bool mono) {
    uint32_t key = (cp << 3) | (emoji ? 1u : 0u) | (bold ? 2u : 0u) | (mono ? 4u : 0u);
    FallbackEntry *e = &t->fallbacks[(key * 0x9E3779B1u) >> (32u - FALLBACK_BITS)];
    if (e->used && e->key == key) return e->face;
    FaceFile file;
    uint16_t face = ensure_fc(t) && fc_find_char(cp, emoji, bold, mono, &file) ? open_face(t, &file) : NO_FACE;
    if (face != NO_FACE && glyph_of(&t->faces[face], cp) == 0u) face = NO_FACE;
    *e = (FallbackEntry){ .key = key, .face = face, .used = true };
    return face;
}

#include "text_shape.h"

static void forget_glyphs(UiText *t) {
    memset(t->glyphs, 0, sizeof(t->glyphs));
    memset(t->atlas, 0, (size_t)UI_ATLAS_DIM * UI_ATLAS_DIM);
    t->shelf_x = 1; t->shelf_y = 1; t->shelf_h = 0;
    t->color_x = 1; t->color_y = 1; t->color_h = 0;
    t->dirty_y0 = 0; t->dirty_y1 = UI_ATLAS_DIM;
    if (t->color) {
        memset(t->color, 0, (size_t)COLOR_DIM * COLOR_DIM * 4u);
        t->color_y0 = 0; t->color_y1 = COLOR_DIM;
    }
    t->atlas_full = false;
}

UiText *ui_text_create(float scale) {
    UiText *t = calloc(1, sizeof(UiText));
    if (!t) return NULL;
    t->atlas = calloc((size_t)UI_ATLAS_DIM * UI_ATLAS_DIM, 1);
    t->faces = calloc(FACE_CAP, sizeof(Face));
    t->buf = hb_buffer_create();
    if (!t->atlas || !t->faces || !hb_buffer_allocation_successful(t->buf) || FT_Init_FreeType(&t->ft) != 0) {
        ui_text_destroy(t);
        return NULL;
    }
    t->scale = (isfinite(scale) && scale >= 0.25f) ? scale : 1.0f;
    for (uint32_t i = 0u; i < UI_FACE_SLOTS; i++) t->slots[i] = NO_FACE;
    forget_glyphs(t);
    return t;
}

void *ui_text_warm_up(void *unused) {
    (void)unused;
    pthread_once(&g_fc_once, fc_init_once);
    return NULL;
}

void ui_text_destroy(UiText *t) {
    if (!t) return;
    for (uint32_t i = 0; i < t->face_n; i++) drop_face(&t->faces[i]);
    if (t->buf) hb_buffer_destroy(t->buf);
    if (t->ft) FT_Done_FreeType(t->ft);
    for (uint32_t i = 0; i < SHAPE_CAP; i++) free(t->shapes[i].buf);
    free(t->faces);
    free(t->shaped);
    free(t->visual);
    free(t->cps);
    free(t->offs);
    free(t->levels);
    free(t->types);
    free(t->brackets);
    free(t->runs);
    free(t->atlas);
    free(t->color);
    free(t);
}

void ui_text_set_scale(UiText *t, float scale) {
    if (!t || !isfinite(scale) || scale < 0.25f || scale == t->scale) return;
    // Glyphs rasterized at the old scale would only take room.
    t->scale = scale;
    t->atlas_full = true;
}

bool ui_text_begin_frame(UiText *t) {
    if (!t || !t->atlas_full) return false;
    forget_glyphs(t);
    return true;
}

bool ui_text_register_face(UiText *t, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    if (!t || face < UI_FACE_USER || face >= UI_FACE_SLOTS || !spec || spec_len == 0 || spec_len >= PATH_CAP) return false;
    if (memchr(spec, 0, (size_t)spec_len) != NULL) return false;
    char name[PATH_CAP];
    memcpy(name, spec, (size_t)spec_len);
    name[spec_len] = 0;
    // `ui.FONT_OBLIQUE` on top of the weight.
    bool oblique = (weight & 8u) != 0u;
    weight &= 7u;
    if (weight > 3u) weight = 3u;
    FaceFile file = { .set = false };
    if (strncmp(name, "mem:", 4u) == 0 || strchr(name, '/')) {
        // A registered font, or with a slash a font file.
        memcpy(file.path, name, (size_t)spec_len + 1u);
        file.oblique = oblique;
        file.set = true;
        if (weight > 0u) snprintf(file.axes, sizeof(file.axes), "wght=%u", 400u + weight * 100u);
    } else if (ensure_fc(t)) {
        int w = fc_weight(weight);
        if (!fc_find(FC_FAMILY, name, w, oblique, true, &file)) (void)fc_find(FC_POSTSCRIPT_NAME, name, w, oblique, true, &file);
    }
    t->slots[face] = open_face(t, &file);
    return t->slots[face] != NO_FACE;
}

static uint16_t face_of_slot(UiText *t, uint32_t slot) {
    if (slot < UI_FACE_SLOTS && t->slots[slot] != NO_FACE) return t->slots[slot];
    if (slot < 7u) {
        uint16_t f = ensure_sys_slot(t, slot);
        if (f != NO_FACE) return f;
    }
    return ensure_sys_slot(t, 0u);
}

// Sizes are quarter pixels, and none is below 6 pt.
static uint32_t size_q4(float pt, float scale) {
    float q4 = roundf(fmaxf(pt, 6.0f) * scale * 4.0f);
    return q4 < 24.0f ? 24u : (q4 > 65535.0f ? 65535u : (uint32_t)q4);
}

// --- Rasterizing ------------------------------------------------------------------------------

static bool shelf_place(uint32_t dim, uint32_t *sx, uint32_t *sy, uint32_t *sh, uint32_t w, uint32_t h) {
    if (*sx + w + 1u >= dim) {
        *sx = 1u;
        *sy += *sh + 1u;
        *sh = 0u;
    }
    if (*sy + h + 1u >= dim) return false;
    if (h > *sh) *sh = h;
    return true;
}

// Copies w x h coverage bytes into the atlas as entry `e`. False marks the atlas full.
static bool atlas_put(UiText *t, GlyphEntry *e, uint64_t key, const uint8_t *px, ptrdiff_t stride, uint32_t w, uint32_t h, int32_t bx, int32_t by) {
    // Never wipe here: glyphs this frame already placed name these texels.
    if (!shelf_place(UI_ATLAS_DIM, &t->shelf_x, &t->shelf_y, &t->shelf_h, w, h)) { t->atlas_full = true; return false; }
    for (uint32_t r = 0; r < h; r++) memcpy(t->atlas + (size_t)(t->shelf_y + r) * UI_ATLAS_DIM + t->shelf_x, px + (ptrdiff_t)r * stride, w);
    if (t->shelf_y < t->dirty_y0) t->dirty_y0 = t->shelf_y;
    if (t->shelf_y + h > t->dirty_y1) t->dirty_y1 = t->shelf_y + h;
    *e = (GlyphEntry){ .key = key, .x = (uint16_t)t->shelf_x, .y = (uint16_t)t->shelf_y, .w = (uint16_t)w, .h = (uint16_t)h, .bx = (int16_t)bx, .by = (int16_t)by, .used = true };
    t->shelf_x += w + 1u;
    return true;
}

// The slot of `key`, or a free one with `used` false. NULL marks the atlas full.
static GlyphEntry *glyph_slot(UiText *t, uint64_t key) {
    uint32_t home = (uint32_t)((key * 0x9E3779B97F4A7C15uLL) >> (64u - GLYPH_BITS));
    for (uint32_t probe = 0u; probe < 64u; probe++) {
        GlyphEntry *e = &t->glyphs[(home + probe) & (GLYPH_CAP - 1u)];
        if (!e->used || e->key == key) return e;
    }
    t->atlas_full = true;
    return NULL;
}

// Copies Cairo's native-endian ARGB into the color atlas as entry `e`. False marks the atlas full.
static bool color_put(UiText *t, GlyphEntry *e, uint64_t key, const uint8_t *px, size_t stride, uint32_t w, uint32_t h, int32_t bx, int32_t by) {
    if (!shelf_place(COLOR_DIM, &t->color_x, &t->color_y, &t->color_h, w, h)) { t->atlas_full = true; return false; }
    for (uint32_t y = 0u; y < h; y++) {
        uint8_t *dst = t->color + ((size_t)(t->color_y + y) * COLOR_DIM + t->color_x) * 4u;
        for (uint32_t x = 0u; x < w; x++, dst += 4) {
            uint32_t c;
            memcpy(&c, px + (size_t)y * stride + (size_t)x * 4u, sizeof(c));
            dst[0] = (uint8_t)(c >> 16);
            dst[1] = (uint8_t)(c >> 8);
            dst[2] = (uint8_t)c;
            dst[3] = (uint8_t)(c >> 24);
        }
    }
    if (t->color_y < t->color_y0) t->color_y0 = t->color_y;
    if (t->color_y + h > t->color_y1) t->color_y1 = t->color_y + h;
    *e = (GlyphEntry){ .key = key, .x = (uint16_t)t->color_x, .y = (uint16_t)t->color_y, .w = (uint16_t)w, .h = (uint16_t)h, .bx = (int16_t)bx, .by = (int16_t)by, .color = true, .used = true };
    t->color_x += w + 1u;
    return true;
}

// A glyph with colors of its own. Cairo knows bitmap, layer, paint and SVG glyphs and scales the bitmaps.
static bool raster_color(UiText *t, Face *f, GlyphEntry *e, uint64_t key, uint32_t q4, uint32_t gid) {
    if (!t->color) {
        t->color = calloc((size_t)COLOR_DIM * COLOR_DIM, 4u);
        if (!t->color) return true;
        t->color_y0 = 0; t->color_y1 = COLOR_DIM;
    }
    cairo_matrix_t size, ctm;
    cairo_matrix_init_scale(&size, (double)q4 / 4.0, (double)q4 / 4.0);
    cairo_matrix_init_identity(&ctm);
    cairo_font_options_t *opt = cairo_font_options_create();
    cairo_font_options_set_hint_style(opt, CAIRO_HINT_STYLE_NONE);
    cairo_font_options_set_hint_metrics(opt, CAIRO_HINT_METRICS_OFF);
    cairo_scaled_font_t *sf = cairo_scaled_font_create(f->color, &size, &ctm, opt);
    cairo_font_options_destroy(opt);
    cairo_glyph_t g = { .index = gid, .x = 0.0, .y = 0.0 };
    cairo_text_extents_t ext = { 0 };
    cairo_scaled_font_glyph_extents(sf, &g, 1, &ext);
    double x0 = floor(ext.x_bearing), y0 = floor(ext.y_bearing);
    double w = ceil(ext.x_bearing + ext.width) - x0, h = ceil(ext.y_bearing + ext.height) - y0;
    bool ok = true;
    if (w >= 1.0 && h >= 1.0 && w <= (double)COLOR_MAX_PX && h <= (double)COLOR_MAX_PX) {
        cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)w, (int)h);
        cairo_t *cr = cairo_create(surf);
        cairo_set_scaled_font(cr, sf);
        g.x = -x0;
        g.y = -y0;
        cairo_show_glyphs(cr, &g, 1);
        cairo_surface_flush(surf);
        const uint8_t *px = cairo_image_surface_get_data(surf);
        if (px && cairo_status(cr) == CAIRO_STATUS_SUCCESS) {
            ok = color_put(t, e, key, px, (size_t)cairo_image_surface_get_stride(surf), (uint32_t)w, (uint32_t)h, (int32_t)x0, (int32_t)-y0);
        }
        cairo_destroy(cr);
        cairo_surface_destroy(surf);
    }
    cairo_scaled_font_destroy(sf);
    return ok;
}

static const GlyphEntry *raster(UiText *t, uint32_t face, uint32_t q4, uint32_t gid, uint32_t subbin) {
    Face *f = &t->faces[face];
    // face 10 bits | size 16 | glyph 24 | subpixel bin 2.
    uint64_t key = ((uint64_t)face << 42) | ((uint64_t)q4 << 26) | ((uint64_t)(gid & 0xFFFFFFu) << 2) | (uint64_t)(subbin & 3u);
    GlyphEntry *e = glyph_slot(t, key);
    if (!e || e->used) return e;
    if (f->color) {
        if (!raster_color(t, f, e, key, q4, gid)) return NULL;
        if (!e->used) *e = (GlyphEntry){ .key = key, .used = true };
        return e;
    }
    FT_Error err = 0;
    if (f->ft_q4 != q4) {
        err = FT_Set_Char_Size(f->ft, 0, (FT_F26Dot6)(q4 * 16u), 72, 72);
        f->ft_q4 = err ? 0u : q4;
    }
    // Browsers slant a family without an italic face by a quarter.
    FT_Matrix slant = { 0x10000, 0x4000, 0, 0x10000 };
    FT_Vector delta = { (FT_Pos)(subbin * 16u), 0 };
    FT_GlyphSlot slot = f->ft->glyph;
    if (!err) {
        FT_Set_Transform(f->ft, f->file.oblique ? &slant : NULL, &delta);
        err = FT_Load_Glyph(f->ft, gid, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT | FT_LOAD_NO_BITMAP);
        if (!err && f->file.bold && slot->format == FT_GLYPH_FORMAT_OUTLINE) (void)FT_Outline_Embolden(&slot->outline, (FT_Pos)(q4 * 16u / 24u));
        if (!err) err = FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL);
        FT_Set_Transform(f->ft, NULL, NULL);
    }
    const FT_Bitmap *bm = &slot->bitmap;
    uint32_t gw = err ? 0u : bm->width, gh = err ? 0u : bm->rows;
    if (gw == 0 || gh == 0 || gw > GLYPH_MAX_PX || gh > GLYPH_MAX_PX || !bm->buffer || bm->pixel_mode != FT_PIXEL_MODE_GRAY ||
        slot->bitmap_left < INT16_MIN || slot->bitmap_left > INT16_MAX || slot->bitmap_top < INT16_MIN || slot->bitmap_top > INT16_MAX) {
        // Nothing to draw (a space, or larger than the atlas): remember that, so it is not loaded again.
        *e = (GlyphEntry){ .key = key, .used = true };
        return e;
    }
    // A negative pitch is FreeType's bottom-up flow: the buffer holds the last row first.
    const uint8_t *top = bm->pitch >= 0 ? bm->buffer : bm->buffer + (size_t)(gh - 1u) * (size_t)-bm->pitch;
    return atlas_put(t, e, key, top, bm->pitch, gw, gh, slot->bitmap_left, slot->bitmap_top) ? e : NULL;
}

static const GlyphEntry *raster_icon(UiText *t, uint32_t icon, uint32_t px) {
    if (px > 1024u) px = 1024u;
    uint64_t key = ((uint64_t)ICON_FACE << 42) | ((uint64_t)px << 26) | ((uint64_t)icon << 2);
    GlyphEntry *e = glyph_slot(t, key);
    if (!e || e->used) return e;
    uint8_t *cov = malloc((size_t)px * px);
    bool ok = cov && ui_icon_raster(icon, px, cov) && atlas_put(t, e, key, cov, (ptrdiff_t)px, px, px, 0, 0);
    free(cov);
    return ok ? e : NULL;
}

// --- Runs to glyph instances ------------------------------------------------------------------

typedef struct {
    blood_f16x4 color;
    float       alpha;
    uint32_t    clip_ix;
    GlyphInst  *out;
    uint32_t    n;
    uint32_t    cap;
    // The run's TextRun.shift in pixels and its TextRun.loose: zero for a run at rest.
    float       shift_x, shift_y, loose, zoom, zoom_y;
} Emit;

static void emit_glyph(UiText *t, Emit *em, uint32_t face, uint32_t q4, uint32_t gid, float gx, float base_px, float dy) {
    if (face == NO_FACE || em->n >= em->cap || !isfinite(gx) || !isfinite(base_px) || !isfinite(dy)) return;
    bool single_bin = q4 > GLYPH_SINGLE_BIN_PX * 4u || t->faces[face].color != NULL;
    float fl = single_bin ? roundf(gx) : floorf(gx);
    uint32_t subbin = single_bin ? 0u : ((uint32_t)floorf((gx - fl) * 4.0f) & 3u);
    const GlyphEntry *e = raster(t, face, q4, gid, subbin);
    if (!e || e->w == 0 || e->h == 0) return;
    float inv = 1.0f / (float)(e->color ? COLOR_DIM : UI_ATLAS_DIM);
    GlyphInst *g = &em->out[em->n++];
    // At rest a glyph is the raster of its quarter-pixel bin on a whole pixel, and its baseline is
    // on a whole pixel. A run in motion is that same raster moved by its shift, between pixels
    // (glyph_fs), plus the share of the rest's rounding it has let go of.
    float snap_y = roundf(base_px - dy);
    g->pos = (blood_f32x2){ fl + (float)e->bx, snap_y - (float)e->by };
    if (em->shift_x != 0.0f || em->shift_y != 0.0f || em->loose != 0.0f) {
        g->pos = (blood_f32x2){
            g->pos[0] + em->shift_x + em->loose * (gx - fl - 0.25f * (float)subbin),
            g->pos[1] + em->shift_y + em->loose * (base_px - dy - snap_y),
        };
    }
    if (em->zoom != 1.0f || em->zoom_y != 1.0f) {
        g->pos = (blood_f32x2){ g->pos[0] * em->zoom, g->pos[1] * em->zoom_y };
    }
    _Float16 a = (_Float16)em->alpha;
    g->color = e->color ? (blood_f16x4){ a, a, a, a } : em->color;
    g->size = (blood_f16x2){ (_Float16)(e->w * em->zoom), (_Float16)(e->h * em->zoom_y) };
    g->uv_pos = (blood_f16x2){ (_Float16)((float)e->x * inv), (_Float16)((float)e->y * inv) };
    g->uv_size = (blood_f16x2){ (_Float16)((float)e->w * inv), (_Float16)((float)e->h * inv) };
    g->clip_ix = e->color ? em->clip_ix | (3u << 30) : em->clip_ix;
}

// Shaped glyphs [i0, i1) from pen x_px on the baseline base_px.
static void emit_range(UiText *t, Emit *em, uint32_t q4, const Shaped *shaped, uint32_t i0, uint32_t i1, float x_px, float base_px) {
    float pen = x_px;
    for (uint32_t i = i0; i < i1; i++) {
        const Shaped *g = &shaped[i];
        emit_glyph(t, em, g->face, q4, g->gid, pen + g->dx, base_px, g->dy);
        pen += g->adv;
    }
}

static void emit_line(UiText *t, Emit *em, uint16_t face, uint32_t q4, const uint8_t *s, uint32_t len, const TextRun *tr) {
    const Face *f = &t->faces[face];
    float sc = t->scale, px = (float)q4 / 4.0f;
    float box_x = tr->rect[0] * sc, box_w = tr->rect[2] * sc;
    float tw = 0.0f;
    const Shaped *shaped = NULL;
    uint32_t n = shape(t, face, q4, s, len, &tw, &shaped);
    uint32_t keep = n;
    uint32_t ell = 0;
    if (tw > (tr->rect[2] + 1.0f) * sc && tr->rect[2] > 20.0f) {
        // Too wide: as many glyphs as fit beside an ellipsis, then the ellipsis.
        ell = glyph_of(f, 0x2026u);
        float per_unit = f->hb_q4 ? px / ((float)f->hb_q4 * 16.0f) : 0.0f;
        float ell_adv = ell ? (float)hb_font_get_glyph_h_advance(f->hb, ell) * per_unit : 0.0f;
        float w = 0.0f;
        keep = 0;
        while (keep < n && w + shaped[keep].adv <= box_w - ell_adv) w += shaped[keep++].adv;
        tw = w + ell_adv;
    }
    float ox = box_x;
    uint8_t al = tr->align & 0x03u;
    if (al == 1 && tw < box_w) ox += (box_w - tw) * 0.5f;
    else if (al == 2 && tw < box_w) ox += box_w - tw;
    float base = ((tr->align & UI_RUN_TRIM_CAP) != 0u && f->cap > 0.0f)
        ? (tr->rect[1] * sc + (tr->rect[3] * sc + f->cap * px) * 0.5f)
        : (tr->rect[1] * sc + (tr->rect[3] * sc + (f->ascent - f->descent) * px) * 0.5f);
    float pen = ox;
    for (uint32_t i = 0; i < keep; i++) pen += shaped[i].adv;
    emit_range(t, em, q4, shaped, 0, keep, ox, base);
    if (keep < n && ell) emit_glyph(t, em, face, q4, ell, pen, base, 0.0f);
}

// A run taller than 2.2 lines: each paragraph wrapped greedily at its spaces.
static void emit_wrapped(UiText *t, Emit *em, uint16_t face, uint32_t q4, const uint8_t *s, uint32_t len, const TextRun *tr) {
    const Face *f = &t->faces[face];
    float sc = t->scale, px = (float)q4 / 4.0f;
    float box_x = tr->rect[0] * sc, box_w = tr->rect[2] * sc;
    float bottom = (tr->rect[1] + tr->rect[3]) * sc;
    float pitch = f->line * px, descent = f->descent * px;
    float base = tr->rect[1] * sc + pitch - descent;
    // The advance of the glyphs that start at each byte: lines break in reading order, whichever way the text runs.
    float *adv = calloc((size_t)len + 1u, sizeof(float));
    if (!adv) return;
    uint32_t lines = 0;
    for (uint32_t p0 = 0u; p0 <= len;) {
        uint32_t p1 = p0;
        while (p1 < len && s[p1] != '\n') p1++;
        float pw = 0.0f;
        const Shaped *shaped = NULL;
        uint32_t n = shape(t, face, q4, s + p0, p1 - p0, &pw, &shaped);
        for (uint32_t i = 0u; i < n; i++) adv[p0 + shaped[i].cluster] += shaped[i].adv;
        uint32_t start = p0;
        do {
            if (base + descent > bottom + 0.5f || lines >= MAX_LINES) { free(adv); return; }
            float w = 0.0f;
            uint32_t i = start, brk = UINT32_MAX;
            while (i < p1) {
                bool space = s[i] == ' ';
                if (w > 0.0f && adv[i] > 0.0f && w + adv[i] > box_w) {
                    // HostText.wrap consumes the first space if none in this run fit.
                    if (space && brk != i - 1u) brk = i;
                    break;
                }
                if (space) brk = i;
                w += adv[i];
                i++;
            }
            uint32_t end = i, next = i;
            if (i < p1 && brk != UINT32_MAX && brk > start) { end = brk; next = brk + 1; }
            uint32_t gn = shape(t, face, q4, s + start, end - start, &pw, &shaped);
            emit_range(t, em, q4, shaped, 0u, gn, box_x, base);
            lines++;
            base += pitch;
            start = next;
        } while (start < p1);
        p0 = p1 + 1u;
    }
    free(adv);
}

uint32_t ui_text_shape(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    return ui_text_shape_band(t, runs, run_count, text_bytes, text_len, overlay,
        out, start, cap, clips, clip_count, clip_cap, frame_clips, -1);
}

uint32_t ui_text_shape_band(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips,
    int32_t want_band
) {
    if (!t || !runs || !text_bytes || !out || want_band > (int32_t)UI_MAX_DRAW_BAND) return 0;
    Emit em = { .out = out, .n = start, .cap = cap };
    for (uint32_t i = 0; i < run_count; i++) {
        const TextRun *tr = &runs[i];
        if (((tr->align & UI_RUN_OVERLAY) != 0) != overlay) continue;
        if (want_band >= 0 && ui_run_band(tr) != (uint32_t)want_band) continue;
        // size_milli == 0 encodes a non-positive/NaN/Inf point size: draw zero pixels.
        if (tr->size_milli == 0u) continue;
        if (tr->byte_len == 0 || (uint64_t)tr->byte_off + (uint64_t)tr->byte_len > text_len) continue;
        if (!isfinite(tr->rect[0]) || !isfinite(tr->rect[1]) || !isfinite(tr->rect[2]) || !isfinite(tr->rect[3])) continue;
        if (!(tr->rect[2] > 1.0f) || !(tr->rect[3] > 1.0f) || tr->rgba[3] == 0) continue;

        // A run in motion is drawn TextRun.shift points from its rect.
        float shift_x = isfinite(tr->shift[0]) ? tr->shift[0] : 0.0f;
        float shift_y = isfinite(tr->shift[1]) ? tr->shift[1] : 0.0f;
        em.shift_x = shift_x * t->scale;
        em.shift_y = shift_y * t->scale;
        em.loose = isfinite(tr->loose) ? fminf(fmaxf(tr->loose, 0.0f), 1.0f) : 0.0f;

        bool clip_indexed = (tr->align & UI_RUN_CLIP_INDEX) != 0u;
        bool banded = (tr->align & (UI_RUN_BANDED | UI_RUN_CLIP_INDEX)) == (UI_RUN_BANDED | UI_RUN_CLIP_INDEX);
        ClipRect ref_clip = { { 0.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f } };
        bool has_ref = false;
        // Glyphs are clipped to the run's rect, where it is drawn, cut by its clip when it has one.
        float cx = tr->rect[0] + shift_x, cy = tr->rect[1] + shift_y, cw = tr->rect[2], ch = tr->rect[3];
        if (clip_indexed) {
            uint32_t ref_ix = 0u;
            memcpy(&ref_ix, &tr->clip, sizeof(ref_ix));
            if (!(banded && ref_ix == UI_NO_CLIP)) {
                if (!clips || ref_ix >= frame_clips || ref_ix >= clip_cap) continue;
                ref_clip = clips[ref_ix];
                if (!isfinite(ref_clip.rect[0]) || !isfinite(ref_clip.rect[1]) ||
                    !isfinite(ref_clip.rect[2]) || !isfinite(ref_clip.rect[3])) continue;
                if (ref_clip.rect[0] != 0.0f || ref_clip.rect[1] != 0.0f || ref_clip.rect[2] != 0.0f || ref_clip.rect[3] != 0.0f) {
                    float x0 = fmaxf(cx, ref_clip.rect[0]), y0 = fmaxf(cy, ref_clip.rect[1]);
                    float x1 = fminf(cx + cw, ref_clip.rect[0] + ref_clip.rect[2]), y1 = fminf(cy + ch, ref_clip.rect[1] + ref_clip.rect[3]);
                    cx = x0; cy = y0; cw = fmaxf(0.0f, x1 - x0); ch = fmaxf(0.0f, y1 - y0);
                    has_ref = true;
                }
            }
        } else if (tr->clip[0] != 0.0f || tr->clip[1] != 0.0f || tr->clip[2] != 0.0f || tr->clip[3] != 0.0f) {
            if (!isfinite(tr->clip[0]) || !isfinite(tr->clip[1]) ||
                !isfinite(tr->clip[2]) || !isfinite(tr->clip[3])) continue;
            float x0 = fmaxf(cx, tr->clip[0]), y0 = fmaxf(cy, tr->clip[1]);
            float x1 = fminf(cx + cw, tr->clip[0] + tr->clip[2]), y1 = fminf(cy + ch, tr->clip[1] + tr->clip[3]);
            cx = x0; cy = y0; cw = fmaxf(0.0f, x1 - x0); ch = fmaxf(0.0f, y1 - y0);
        }
        if (!isfinite(cx) || !isfinite(cy) || !(cw > 0.5f) || !(ch > 0.5f)) continue;
        // Every text run requires a clip slot; fail closed (drop) when the clip table is full.
        if (!clips || !clip_count || *clip_count >= clip_cap) continue;
        uint32_t slot = (*clip_count)++;
        float clip_y = cy, clip_h = ch;
        uint32_t clip_ix = slot;
        bool has_fade_rect = clip_indexed
            ? (has_ref && ref_clip.rect[2] > 0.0f && ref_clip.rect[3] > 0.0f)
            : (tr->clip[2] > 0.0f && tr->clip[3] > 0.0f);
        if (isfinite(tr->fade_y) && tr->fade_y > 0.0f && has_fade_rect) {
            uint32_t feather = (uint32_t)lrintf(fminf(255.0f, tr->fade_y) * 64.0f) & 0x3FFFu;
            clip_ix |= feather << 16;
            clip_y = clip_indexed ? ref_clip.rect[1] : tr->clip[1];
            clip_h = clip_indexed ? ref_clip.rect[3] : tr->clip[3];
        }
        if (has_ref) {
            clips[slot] = ui_clip_intersect_aabb(ref_clip, cx, clip_y, cw, clip_h);
        } else {
            clips[slot] = (ClipRect){
                .rect = { cx, clip_y, cw, clip_h },
                .radii = { 0.0f, 0.0f, 0.0f, 0.0f },
            };
        }
        // 1 and 2 are letters, 0 an icon and 3 a color glyph.
        uint32_t pol = (tr->align & UI_RUN_ON_LIGHT) ? 1u : 2u;
        em.clip_ix = clip_ix | (pol << 30);
        float a = (float)tr->rgba[3] / 255.0f;
        em.color = (blood_f16x4){
            (_Float16)(srgb_to_lin(tr->rgba[0]) * a), (_Float16)(srgb_to_lin(tr->rgba[1]) * a),
            (_Float16)(srgb_to_lin(tr->rgba[2]) * a), (_Float16)a,
        };
        em.alpha = a;
        const uint8_t *s = text_bytes + tr->byte_off;
        if (tr->face == UI_FACE_SVG) {
            // The run is one U+E000 + index scalar, centered in its rect.
            if (tr->byte_len != 3u || em.n >= em.cap) continue;
            uint32_t icon = (((uint32_t)s[0] & 0x0Fu) << 12 | ((uint32_t)s[1] & 0x3Fu) << 6 | ((uint32_t)s[2] & 0x3Fu)) - 0xE000u;
            uint32_t px = (uint32_t)lrintf((float)tr->size_milli / 16.0f * t->scale);
            const GlyphEntry *e = px > 0u ? raster_icon(t, icon, px) : NULL;
            if (!e || e->w == 0u) continue;
            float inv = 1.0f / (float)UI_ATLAS_DIM;
            GlyphInst *g = &em.out[em.n++];
            g->pos = (blood_f32x2){
                roundf((tr->rect[0] + tr->rect[2] * 0.5f) * t->scale - (float)px * 0.5f) + em.shift_x,
                roundf((tr->rect[1] + tr->rect[3] * 0.5f) * t->scale - (float)px * 0.5f) + em.shift_y,
            };
            g->color = em.color;
            g->size = (blood_f16x2){ (_Float16)e->w, (_Float16)e->h };
            g->uv_pos = (blood_f16x2){ (_Float16)((float)e->x * inv), (_Float16)((float)e->y * inv) };
            g->uv_size = (blood_f16x2){ (_Float16)((float)e->w * inv), (_Float16)((float)e->h * inv) };
            g->clip_ix = clip_ix;
            continue;
        }
        em.zoom = ui_run_scale(tr);
        em.zoom_y = ui_run_scale_y(tr, em.zoom);
        TextRun natural;
        if (em.zoom != 1.0f || em.zoom_y != 1.0f) {
            natural = ui_natural_run_xy(tr, em.zoom, em.zoom_y);
            tr = &natural;
            em.loose = 1.0f;
            em.shift_x /= em.zoom;
            em.shift_y /= em.zoom_y;
        }
        float size_pt = (float)tr->size_milli / 16.0f;
        uint16_t face = face_of_slot(t, tr->face);
        if (face == NO_FACE) continue;
        uint32_t q4 = size_q4(size_pt, t->scale);
        if ((tr->align & UI_RUN_TRIM_CAP) == 0u && tr->rect[3] > size_pt * 2.2f) emit_wrapped(t, &em, face, q4, s, tr->byte_len, tr);
        else emit_line(t, &em, face, q4, s, tr->byte_len, tr);
    }
    return em.n - start;
}

bool ui_text_take_dirty(UiText *t, uint32_t *y0, uint32_t *y1) {
    if (!t || t->dirty_y1 <= t->dirty_y0) return false;
    *y0 = t->dirty_y0;
    *y1 = t->dirty_y1 > UI_ATLAS_DIM ? UI_ATLAS_DIM : t->dirty_y1;
    t->dirty_y0 = UI_ATLAS_DIM;
    t->dirty_y1 = 0;
    return true;
}

const uint8_t *ui_text_atlas(const UiText *t) {
    return t ? t->atlas : NULL;
}

const uint8_t *ui_text_take_color(UiText *t, uint32_t *dim, uint32_t *y0, uint32_t *y1) {
    if (!t || !t->color || t->color_y1 <= t->color_y0) return NULL;
    *dim = COLOR_DIM;
    *y0 = t->color_y0;
    *y1 = t->color_y1;
    t->color_y0 = COLOR_DIM;
    t->color_y1 = 0u;
    return t->color;
}

// Matches ui.engine.size_pt_to_milli in pkg/ui/gpu/abi.blood for finite sizes; invalid/non-finite sizes return 0.
static uint16_t size_milli_of(float size_pt) {
    if (!(size_pt > 0.0f) || !isfinite(size_pt)) return 0u;
    if (size_pt >= 4095.9375f) return 65535u;
    long long sm = llround((double)size_pt * 16.0);
    return sm < 1 ? 1u : (uint16_t)sm;
}

bool ui_text_font_metrics(UiText *t, float size_pt, uint32_t face, float out[4]) {
    uint16_t sm = size_milli_of(size_pt);
    if (!t || !out || sm == 0u) return false;
    uint16_t fi = face_of_slot(t, face);
    if (fi == NO_FACE) return false;
    const Face *f = &t->faces[fi];
    float pt = (float)size_q4((float)sm / 16.0f, t->scale) / (4.0f * t->scale);
    float descent = fmaxf(f->descent, 0.0f);
    out[0] = f->ascent * pt;
    out[1] = descent * pt;
    out[2] = fmaxf(f->line - f->ascent - descent, 0.0f) * pt;
    out[3] = f->cap * pt;
    return f->ascent > 0.0f;
}

// The face of a family that a measurement names.
static uint16_t family_face(UiText *t, const uint8_t *family, uint64_t len, uint32_t weight) {
    char name[128];
    if (!family || len == 0u || len >= sizeof(name) || memchr(family, 0, (size_t)len)) return NO_FACE;
    memcpy(name, family, (size_t)len);
    name[len] = 0;
    for (uint32_t i = 0u; i < t->family_n && i < FAMILY_CAP; i++) {
        if (t->families[i].weight == weight && strcmp(t->families[i].name, name) == 0) return t->families[i].face;
    }
    bool generic = strcasecmp(name, "monospace") == 0 || strcasecmp(name, "sans-serif") == 0 || strcasecmp(name, "serif") == 0 || strcasecmp(name, "system-ui") == 0;
    int w = weight == UI_FACE_LIGHT ? FC_WEIGHT_LIGHT : fc_weight(weight <= 3u ? weight : 0u);
    FaceFile file;
    uint16_t face = ensure_fc(t) && fc_find(FC_FAMILY, name, w, false, !generic, &file) ? open_face(t, &file) : NO_FACE;
    FamilyEntry *e = &t->families[t->family_n++ % FAMILY_CAP];
    memcpy(e->name, name, (size_t)len + 1u);
    e->weight = weight;
    e->face = face;
    return face;
}

// Shapes without rasterizing, so it never writes to the live glyph atlas.
float ui_text_measure(
    UiText *t, float scale, const uint8_t *text, uint64_t text_len,
    float size_pt, uint32_t weight, const uint8_t *family, uint64_t family_len
) {
    uint16_t sm = size_milli_of(size_pt);
    if (!t || !text || text_len == 0 || text_len > 1048576u || sm == 0u) return 0.0f;
    float sc = (isfinite(scale) && scale >= 0.25f) ? scale : t->scale;
    uint16_t face = family_face(t, family, family_len, weight);
    if (face == NO_FACE) face = face_of_slot(t, weight);
    if (face == NO_FACE) return 0.0f;
    float width = 0.0f;
    const Shaped *shaped = NULL;
    (void)shape(t, face, size_q4((float)sm / 16.0f, sc), text, (uint32_t)text_len, &width, &shaped);
    return width / sc;
}

// The caret map of one shaped line: `out[i]` is the x of the stop before byte `bytes[i]`, in points.
// A stop inside a ligature divides it evenly. Where two directions meet, the stop takes the edge of the
// enclosing (lower level) run, and the line ends take the paragraph's own edges.
bool ui_text_offsets(UiText *t, const uint8_t *text, uint32_t len, float size_pt, uint32_t slot,
                     const uint64_t *bytes, uint64_t count, float *out) {
    uint16_t sm = size_milli_of(size_pt);
    if (!t || !text || len == 0u || sm == 0u) return false;
    uint16_t face = face_of_slot(t, slot);
    if (face == NO_FACE) return false;
    const Shaped *g = NULL;
    float width = 0.0f;
    uint32_t n = shape(t, face, size_q4((float)sm / 16.0f, t->scale), text, len, &width, &g);
    if (n == 0u) return false;
    // For each byte the edges and level of its cluster, the characters [from, to) of the cluster and its own, `at`.
    typedef struct Cell { float lo, hi; uint32_t from, to, at; uint8_t level; bool own; } Cell;
    Cell *cells = calloc(len, sizeof(Cell));
    if (!cells) return false;
    float pen = 0.0f;
    for (uint32_t i = 0u; i < n; i++) {
        Cell *c = &cells[g[i].cluster];
        if (!c->own) *c = (Cell){ .lo = pen, .hi = pen + g[i].adv, .level = g[i].level, .own = true };
        else { c->lo = fminf(c->lo, pen); c->hi = fmaxf(c->hi, pen + g[i].adv); }
        pen += g[i].adv;
    }
    bool ok = cells[0].own;
    uint8_t base = 255u;
    uint32_t at = 0u;
    for (uint32_t i = 0u; i < len; i++) {
        if (i > 0u && (text[i] & 0xC0u) != 0x80u) at++;
        if (cells[i].own) {
            cells[i].from = at;
        } else if (i > 0u) {
            // A byte without a glyph of its own belongs to the cluster before it.
            cells[i] = cells[i - 1u];
            cells[i].own = false;
        }
        cells[i].at = at;
        if (cells[i].level < base) base = cells[i].level;
    }
    for (uint32_t i = len, to = at + 1u; i-- > 0u;) {
        cells[i].to = to;
        if (cells[i].own) to = cells[i].from;
    }
    // The paragraph is right to left when its lowest level is odd.
    bool rtl = (base & 1u) != 0u;
    for (uint64_t i = 0uLL; i < count && ok; i++) {
        if (bytes[i] > len || (i > 0uLL && bytes[i] < bytes[i - 1u])) { ok = false; break; }
        float x;
        if (bytes[i] == 0u) x = rtl ? pen : 0.0f;
        else if (bytes[i] == len) x = rtl ? 0.0f : pen;
        else {
            const Cell *c = &cells[bytes[i]], *p = &cells[bytes[i] - 1u];
            float part = c->to > c->from ? (float)(c->at - c->from) / (float)(c->to - c->from) : 0.0f;
            if (p->level < c->level) x = (p->level & 1u) ? p->lo : p->hi;
            else x = (c->level & 1u) ? c->hi - (c->hi - c->lo) * part : c->lo + (c->hi - c->lo) * part;
        }
        out[i] = x / t->scale;
    }
    free(cells);
    return ok;
}
