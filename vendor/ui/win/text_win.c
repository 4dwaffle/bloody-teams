// Owned DirectWrite grayscale R8 text engine for ui on Windows (pkg/ui/win/text_win.c):
// - IDWriteFactory3::CreateGlyphRunAnalysis with DWRITE_RENDERING_MODE1_NATURAL_SYMMETRIC,
//   DWRITE_GRID_FIT_MODE_ENABLED, DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE, and
//   CreateAlphaTexture(DWRITE_TEXTURE_ALIASED_1x1) feeding a 2048x2048 R8 shelf atlas
//   with 4 quarter-pixel horizontal subbins (subbin * 0.25f).
// - 1:1 logical pixel sizing: fontEmSize = (size_milli / 16.0f) * scale, pixelsPerDip = 1.0f
//   (never scaled by 96/72).
// - UTF-16 IDWriteFontFallback::MapCharacters (Segoe UI / Cascadia Mono / Consolas + custom
//   .ttf/.otf files via IDWriteFontSetBuilder1::AddFontFile + IDWriteFontFamily::GetFamilyNames
//   for CJK/symbol fallback), reusable shaping scratch buffers (0 per-frame calloc/free),
//   and a bounded <= 4 MB shaped-glyph + width cache keyed by (face_slot, slot_rev, em_q4, utf8_hash).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include "ui_win.h"
#include "dwrite_c.h"
#include "../ui_ime.h"
#include "../ui_clips.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GLYPH_BITS            14u
#define GLYPH_CAP             (1u << GLYPH_BITS)
#define FACE_ID_CAP           UI_FACE_SLOTS
_Static_assert(FACE_ID_CAP >= UI_FACE_SLOTS && FACE_ID_CAP <= 0x3FFFu, "face_cache must hold every slot with non-zero 14-bit IDs");
#define SHAPE_CAP             4096u
#define MAX_LINES             64u
#define GLYPH_MAX_PX          256u
#define FAMILY_CAP            128u
#define PATH_CAP              1024u
#define SCRIPT_CAP            128u
#define UI_CLUSTER_SPACE      0x80000000u
// ShapedGlyph.u16_cluster: bits 0..23 the UTF-16 unit, 24..30 the bidi level, 31 a space.
#define UI_CLUSTER_UNIT       0x00FFFFFFu
#define UI_CLUSTER_LEVEL      24u

// Bounded <= 4 MB shaped-glyph + width cache (~3.59 MB total footprint).
#define SHAPE_CACHE_BITS      11u
#define SHAPE_CACHE_SLOTS     (1u << SHAPE_CACHE_BITS)
#define SHAPE_CACHE_GLYPH_CAP 98304u
#define SHAPE_CACHE_TEXT_CAP  524288u
#define SHAPE_CACHE_PROBES    16u

#define DW_RELEASE(p) do { if (p) { (p)->lpVtbl->Release(p); (p) = NULL; } } while (0)

typedef struct FaceSlot {
    WCHAR                  family[FAMILY_CAP];
    DWRITE_FONT_WEIGHT     weight;
    DWRITE_FONT_STYLE      style;      // Oblique: DirectWrite slants a family without an italic face
    IDWriteFontCollection *collection; // NULL => system font collection
    IDWriteFontFace       *face;       // Resolved primary face
    DWRITE_FONT_METRICS    metrics;
    uint16_t               face_id;
    bool                   set;
} FaceSlot;

typedef struct FaceCacheEntry {
    IDWriteFontFace    *face;
    DWRITE_FONT_METRICS metrics;
    uint16_t            id;
} FaceCacheEntry;

typedef struct GlyphEntry {
    uint64_t key;
    uint16_t x, y, w, h;
    int16_t  bx, by;
    bool     lcd; // three texels for each pixel
    bool     used;
} GlyphEntry;

typedef struct ShapedGlyph {
    IDWriteFontFace *face;
    uint16_t         face_id;
    uint16_t         gid;
    uint32_t         em_q4;
    uint32_t         u16_cluster; // bit 31 (UI_CLUSTER_SPACE) flags U+0020 space for word wrap
    float            adv;
    float            dx;
    float            dy;
} ShapedGlyph;

// Color layers of one emoji glyph, bottom to top (COLR v0). `n == 0` caches "no color".
#define COLOR_BITS      12u
#define COLOR_CAP       (1u << COLOR_BITS)
#define COLOR_LAYER_CAP 65536u
typedef struct ColorLayer {
    uint16_t gid;
    bool     ink;     // drawn in the text color
    float    rgba[4]; // sRGB
} ColorLayer;
typedef struct ColorEntry {
    uint32_t key;     // face_id << 16 | gid
    uint32_t off;
    uint16_t n;
    bool     used;
} ColorEntry;

typedef struct ShapeCacheEntry {
    uint64_t hash;
    uint32_t face_slot;
    uint32_t slot_rev;
    uint32_t em_q4;
    uint32_t text_off;
    uint32_t text_len;
    uint32_t glyph_off;
    uint32_t glyph_count;
    float    width_px;
    bool     used;
} ShapeCacheEntry;

_Static_assert(
    sizeof(ShapeCacheEntry) * SHAPE_CACHE_SLOTS
        + sizeof(ShapedGlyph) * SHAPE_CACHE_GLYPH_CAP
        + SHAPE_CACHE_TEXT_CAP <= 4u * 1024u * 1024u,
    "shaped-glyph cache must remain bounded <= 4 MB"
);

typedef struct ScriptRun {
    uint32_t               start;
    uint32_t               len;
    DWRITE_SCRIPT_ANALYSIS sa;
} ScriptRun;

struct UiText {
    IDWriteFactory3       *factory;
    IDWriteFontCollection *sys_col;
    IDWriteTextAnalyzer   *analyzer;
    IDWriteFontFallback   *fallback;
    float                  scale;
    FaceSlot               slots[UI_FACE_SLOTS];
    uint32_t               slot_rev[UI_FACE_SLOTS];
    bool                   default_tried[8];
    FaceCacheEntry         face_cache[FACE_ID_CAP];
    uint32_t               face_cache_n;
    uint16_t               next_face_id;
    GlyphEntry             glyphs[GLYPH_CAP];
    uint8_t               *atlas;
    uint32_t               atlas_rows;
    bool                   lcd;     // Windows smooths letters for the stripes of the screen
    uint8_t               *scratch; // GLYPH_MAX_PX * GLYPH_MAX_PX, three times for lcd
    uint32_t               shelf_x, shelf_y, shelf_h;
    uint32_t               dirty_y0, dirty_y1;
    bool                   atlas_full;
    ShapedGlyph            shaped[SHAPE_CAP];

    ColorEntry            *color_entries;
    ColorLayer            *color_layers;
    uint32_t               color_layer_cap;
    uint32_t               color_layer_n;
    ShapedGlyph           *visual; // SHAPE_CAP: reordering scratch for right-to-left text

    // Reusable UTF-16 & shaping scratch buffers (0 per-frame calloc/free churn).
    WCHAR                           *u16_buf;
    uint32_t                         u16_cap;
    UINT16                          *sh_cmap;
    DWRITE_SHAPING_TEXT_PROPERTIES  *sh_tprops;
    uint32_t                         sh_text_cap;
    UINT16                          *sh_gids;
    DWRITE_SHAPING_GLYPH_PROPERTIES *sh_gprops;
    FLOAT                           *sh_advs;
    DWRITE_GLYPH_OFFSET             *sh_offs;
    uint32_t                         sh_glyph_cap;

    // Bounded <= 4 MB shaped-glyph + width cache.
    ShapeCacheEntry       *sc_entries;
    ShapedGlyph           *sc_glyphs;
    uint8_t               *sc_text;
    uint32_t               sc_glyph_cap;
    uint32_t               sc_glyph_used;
    uint32_t               sc_text_used;
    uint64_t               shape_cache_hits;
    uint64_t               shape_cache_misses;
};

static DWRITE_FONT_WEIGHT map_weight(uint32_t w) {
    switch (w) {
        case 0u: return DWRITE_FONT_WEIGHT_REGULAR;
        case 1u: return DWRITE_FONT_WEIGHT_MEDIUM;
        case 2u: return DWRITE_FONT_WEIGHT_SEMI_BOLD;
        case 3u: return DWRITE_FONT_WEIGHT_BOLD;
        case 5u: return DWRITE_FONT_WEIGHT_LIGHT;
        default: return DWRITE_FONT_WEIGHT_BOLD;
    }
}

static uint64_t hash_utf8_bytes(const uint8_t *s, uint32_t len) {
    uint64_t h = 0xCBF29CE484222325uLL;
    for (uint32_t i = 0u; i < len; i++) {
        h ^= (uint64_t)s[i];
        h *= 0x100000001B3uLL;
    }
    return h;
}

static void clear_shape_cache(UiText *t) {
    if (!t) return;
    if (t->sc_entries) memset(t->sc_entries, 0, sizeof(ShapeCacheEntry) * SHAPE_CACHE_SLOTS);
    t->sc_glyph_used = 0u;
    t->sc_text_used = 0u;
}

static bool ensure_u16_scratch(UiText *t, uint32_t need) {
    if (!t || need == 0u) return false;
    if (need <= t->u16_cap) return true;
    uint32_t cap = t->u16_cap ? t->u16_cap : 512u;
    while (cap < need) {
        if (cap > 0x200000u) return false;
        cap *= 2u;
    }
    WCHAR *buf = malloc((size_t)cap * sizeof(WCHAR));
    if (!buf) return false;
    free(t->u16_buf);
    t->u16_buf = buf;
    t->u16_cap = cap;
    return true;
}

static bool ensure_shape_scratch(UiText *t, uint32_t need_text, uint32_t need_glyphs) {
    if (!t) return false;
    if (need_text > t->sh_text_cap) {
        uint32_t cap = t->sh_text_cap ? t->sh_text_cap : 256u;
        while (cap < need_text) {
            if (cap > 0x200000u) return false;
            cap *= 2u;
        }
        UINT16 *cmap = malloc((size_t)cap * sizeof(UINT16));
        DWRITE_SHAPING_TEXT_PROPERTIES *tprops = malloc((size_t)cap * sizeof(DWRITE_SHAPING_TEXT_PROPERTIES));
        if (!cmap || !tprops) {
            free(cmap);
            free(tprops);
            return false;
        }
        free(t->sh_cmap);
        free(t->sh_tprops);
        t->sh_cmap = cmap;
        t->sh_tprops = tprops;
        t->sh_text_cap = cap;
    }
    if (need_glyphs > t->sh_glyph_cap) {
        uint32_t cap = t->sh_glyph_cap ? t->sh_glyph_cap : 512u;
        while (cap < need_glyphs) {
            if (cap > SHAPE_CAP) { cap = SHAPE_CAP; break; }
            cap *= 2u;
        }
        if (cap < need_glyphs) cap = need_glyphs;
        UINT16 *gids = malloc((size_t)cap * sizeof(UINT16));
        DWRITE_SHAPING_GLYPH_PROPERTIES *gprops = malloc((size_t)cap * sizeof(DWRITE_SHAPING_GLYPH_PROPERTIES));
        FLOAT *advs = malloc((size_t)cap * sizeof(FLOAT));
        DWRITE_GLYPH_OFFSET *offs = malloc((size_t)cap * sizeof(DWRITE_GLYPH_OFFSET));
        if (!gids || !gprops || !advs || !offs) {
            free(gids);
            free(gprops);
            free(advs);
            free(offs);
            return false;
        }
        free(t->sh_gids);
        free(t->sh_gprops);
        free(t->sh_advs);
        free(t->sh_offs);
        t->sh_gids = gids;
        t->sh_gprops = gprops;
        t->sh_advs = advs;
        t->sh_offs = offs;
        t->sh_glyph_cap = cap;
    }
    return true;
}

// -----------------------------------------------------------------------------
// Stack-allocated pure-C COM objects: IDWriteTextAnalysisSource & Sink
// -----------------------------------------------------------------------------
typedef struct CTextSource {
    IDWriteTextAnalysisSource iface;
    const WCHAR              *text;
    uint32_t                  len;
    const WCHAR              *locale;
    bool                      rtl;
} CTextSource;

static HRESULT STDMETHODCALLTYPE src_qi(IDWriteTextAnalysisSource *This, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &UI_IID_IDWriteTextAnalysisSource)) {
        *ppv = This;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE src_addref(IDWriteTextAnalysisSource *This) { (void)This; return 1u; }
static ULONG STDMETHODCALLTYPE src_release(IDWriteTextAnalysisSource *This) { (void)This; return 1u; }

static HRESULT STDMETHODCALLTYPE src_text_at(IDWriteTextAnalysisSource *This, UINT32 pos, const WCHAR **str, UINT32 *len) {
    CTextSource *s = (CTextSource *)This;
    if (pos >= s->len) { *str = NULL; *len = 0u; return S_OK; }
    *str = s->text + pos;
    *len = s->len - pos;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE src_text_before(IDWriteTextAnalysisSource *This, UINT32 pos, const WCHAR **str, UINT32 *len) {
    CTextSource *s = (CTextSource *)This;
    if (pos == 0u || pos > s->len) { *str = NULL; *len = 0u; return S_OK; }
    *str = s->text;
    *len = pos;
    return S_OK;
}

static DWRITE_READING_DIRECTION STDMETHODCALLTYPE src_dir(IDWriteTextAnalysisSource *This) {
    return ((CTextSource *)This)->rtl ? DWRITE_READING_DIRECTION_RIGHT_TO_LEFT : DWRITE_READING_DIRECTION_LEFT_TO_RIGHT;
}

static HRESULT STDMETHODCALLTYPE src_locale(IDWriteTextAnalysisSource *This, UINT32 pos, UINT32 *len, const WCHAR **locale) {
    CTextSource *s = (CTextSource *)This;
    *len = pos < s->len ? (s->len - pos) : 0u;
    *locale = s->locale;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE src_numsub(IDWriteTextAnalysisSource *This, UINT32 pos, UINT32 *len, void **sub) {
    CTextSource *s = (CTextSource *)This;
    *len = pos < s->len ? (s->len - pos) : 0u;
    *sub = NULL;
    return S_OK;
}

static const IDWriteTextAnalysisSourceVtbl g_src_vtbl = {
    .QueryInterface = src_qi,
    .AddRef = src_addref,
    .Release = src_release,
    .GetTextAtPosition = src_text_at,
    .GetTextBeforePosition = src_text_before,
    .GetParagraphReadingDirection = src_dir,
    .GetLocaleName = src_locale,
    .GetNumberSubstitution = src_numsub,
};

typedef struct CTextSink {
    IDWriteTextAnalysisSink iface;
    ScriptRun               runs[SCRIPT_CAP];
    uint32_t                count;
    bool                    overflow;
    uint8_t                *levels; // one resolved bidi level per UTF-16 unit, for AnalyzeBidi
    uint32_t                level_n;
} CTextSink;

static HRESULT STDMETHODCALLTYPE sink_qi(IDWriteTextAnalysisSink *This, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &UI_IID_IDWriteTextAnalysisSink)) {
        *ppv = This;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE sink_addref(IDWriteTextAnalysisSink *This) { (void)This; return 1u; }
static ULONG STDMETHODCALLTYPE sink_release(IDWriteTextAnalysisSink *This) { (void)This; return 1u; }

static HRESULT STDMETHODCALLTYPE sink_set_script(IDWriteTextAnalysisSink *This, UINT32 pos, UINT32 len, const DWRITE_SCRIPT_ANALYSIS *sa) {
    CTextSink *sk = (CTextSink *)This;
    if (!sa) return E_INVALIDARG;
    if (sk->count >= SCRIPT_CAP) {
        sk->overflow = true;
        return E_FAIL;
    }
    sk->runs[sk->count++] = (ScriptRun){ .start = pos, .len = len, .sa = *sa };
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_set_lb(IDWriteTextAnalysisSink *This, UINT32 p, UINT32 l, const void *b) { (void)This; (void)p; (void)l; (void)b; return S_OK; }
static HRESULT STDMETHODCALLTYPE sink_set_bidi(IDWriteTextAnalysisSink *This, UINT32 p, UINT32 l, UINT8 e, UINT8 r) {
    CTextSink *sk = (CTextSink *)This;
    (void)e;
    for (UINT32 i = p; sk->levels && i < p + l && i < sk->level_n; i++) sk->levels[i] = r;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE sink_set_num(IDWriteTextAnalysisSink *This, UINT32 p, UINT32 l, void *s) { (void)This; (void)p; (void)l; (void)s; return S_OK; }

static const IDWriteTextAnalysisSinkVtbl g_sink_vtbl = {
    .QueryInterface = sink_qi,
    .AddRef = sink_addref,
    .Release = sink_release,
    .SetScriptAnalysis = sink_set_script,
    .SetLineBreakpoints = sink_set_lb,
    .SetBidiLevel = sink_set_bidi,
    .SetNumberSubstitution = sink_set_num,
};

// -----------------------------------------------------------------------------
// Face cache & glyph atlas management
// -----------------------------------------------------------------------------
static void clear_face_cache(UiText *t) {
    for (uint32_t i = 0u; i < t->face_cache_n; i++) {
        DW_RELEASE(t->face_cache[i].face);
    }
    t->face_cache_n = 0u;
    t->next_face_id = 1u;
}

static uint16_t intern_face(UiText *t, IDWriteFontFace *face, DWRITE_FONT_METRICS *out_metrics) {
    if (!face) return 0u;
    for (uint32_t i = 0u; i < t->face_cache_n; i++) {
        if (t->face_cache[i].face == face) {
            if (out_metrics) *out_metrics = t->face_cache[i].metrics;
            return t->face_cache[i].id;
        }
    }
    if (t->face_cache_n >= FACE_ID_CAP) {
        t->atlas_full = true;
        return 0u;
    }
    face->lpVtbl->AddRef(face);
    DWRITE_FONT_METRICS fm;
    memset(&fm, 0, sizeof(fm));
    face->lpVtbl->GetMetrics(face, &fm);
    uint16_t id = t->next_face_id++;
    if (id == 0u) id = t->next_face_id++;
    t->face_cache[t->face_cache_n++] = (FaceCacheEntry){ .face = face, .metrics = fm, .id = id };
    if (out_metrics) *out_metrics = fm;
    return id;
}

static void forget_glyphs(UiText *t) {
    clear_shape_cache(t);
    // Color layers are keyed by face_id, which clear_face_cache hands out anew.
    memset(t->color_entries, 0, sizeof(ColorEntry) * COLOR_CAP);
    t->color_layer_n = 0u;
    memset(t->glyphs, 0, sizeof(t->glyphs));
    memset(t->atlas, 0, (size_t)t->atlas_rows * UI_ATLAS_DIM);
    t->shelf_x = 1u;
    t->shelf_y = 1u;
    t->shelf_h = 0u;
    t->dirty_y0 = 0u;
    t->dirty_y1 = t->atlas_rows;
    t->atlas_full = false;
    clear_face_cache(t);
    for (uint32_t i = 0u; i < UI_FACE_SLOTS; i++) {
        if (t->slots[i].set && t->slots[i].face) {
            t->slots[i].face_id = intern_face(t, t->slots[i].face, &t->slots[i].metrics);
        }
    }
}

static void drop_slot(FaceSlot *fs) {
    DW_RELEASE(fs->face);
    DW_RELEASE(fs->collection);
    memset(fs, 0, sizeof(*fs));
}

static void extract_family_name(IDWriteFontFamily *ff, WCHAR *out_family, uint32_t cap) {
    if (!ff || !out_family || cap == 0u) return;
    out_family[0] = 0;
    IDWriteLocalizedStrings *names = NULL;
    if (FAILED(ff->lpVtbl->GetFamilyNames(ff, &names)) || !names) return;
    UINT32 count = names->lpVtbl->GetCount(names);
    if (count > 0u) {
        UINT32 idx = 0u;
        BOOL exists = FALSE;
        if (FAILED(names->lpVtbl->FindLocaleName(names, L"en-us", &idx, &exists)) || !exists) {
            idx = 0u;
        }
        UINT32 slen = 0u;
        if (SUCCEEDED(names->lpVtbl->GetStringLength(names, idx, &slen)) && slen > 0u) {
            if (slen < cap) {
                if (FAILED(names->lpVtbl->GetString(names, idx, out_family, cap))) {
                    out_family[0] = 0;
                } else {
                    out_family[cap - 1u] = 0;
                }
            } else {
                WCHAR *tmp = calloc((size_t)slen + 1u, sizeof(WCHAR));
                if (tmp) {
                    if (SUCCEEDED(names->lpVtbl->GetString(names, idx, tmp, slen + 1u))) {
                        memcpy(out_family, tmp, (size_t)(cap - 1u) * sizeof(WCHAR));
                        out_family[cap - 1u] = 0;
                    }
                    free(tmp);
                }
            }
        }
    }
    DW_RELEASE(names);
}

static bool resolve_family_in_collection(
    UiText *t, IDWriteFontCollection *col, const WCHAR *family, DWRITE_FONT_WEIGHT weight,
    DWRITE_FONT_STYLE style, bool intern_it, FaceSlot *out
) {
    if (!col || !family || family[0] == 0) return false;
    UINT32 index = 0u;
    BOOL exists = FALSE;
    HRESULT hr = col->lpVtbl->FindFamilyName(col, family, &index, &exists);
    if (FAILED(hr) || !exists) return false;
    IDWriteFontFamily *ff = NULL;
    hr = col->lpVtbl->GetFontFamily(col, index, &ff);
    if (FAILED(hr) || !ff) return false;
    IDWriteFont *font = NULL;
    hr = ff->lpVtbl->GetFirstMatchingFont(ff, weight, DWRITE_FONT_STRETCH_NORMAL, style, &font);
    DW_RELEASE(ff);
    if (FAILED(hr) || !font) return false;
    DWRITE_FONT_STYLE fstyle = font->lpVtbl->GetStyle(font);
    IDWriteFontFace *face = NULL;
    hr = font->lpVtbl->CreateFontFace(font, &face);
    DW_RELEASE(font);
    if (FAILED(hr) || !face) return false;

    memset(out, 0, sizeof(*out));
    size_t flen = wcslen(family);
    if (flen >= FAMILY_CAP) flen = FAMILY_CAP - 1u;
    memcpy(out->family, family, flen * sizeof(WCHAR));
    out->family[flen] = 0;
    out->weight = weight;
    out->style = fstyle;
    out->face = face;
    face->lpVtbl->GetMetrics(face, &out->metrics);
    out->face_id = intern_it ? intern_face(t, face, NULL) : 0u;
    out->set = true;
    return true;
}

static bool localized_strings_match_ci(IDWriteLocalizedStrings *strs, const WCHAR *needle, size_t nlen) {
    UINT32 count = strs->lpVtbl->GetCount(strs);
    WCHAR stack_buf[128];
    for (UINT32 i = 0u; i < count; i++) {
        UINT32 slen = 0u;
        if (FAILED(strs->lpVtbl->GetStringLength(strs, i, &slen)) || (size_t)slen != nlen) continue;
        if (nlen < 128u) {
            if (SUCCEEDED(strs->lpVtbl->GetString(strs, i, stack_buf, 128u)) && _wcsicmp(stack_buf, needle) == 0) {
                return true;
            }
        } else {
            WCHAR *heap_buf = calloc(nlen + 1u, sizeof(WCHAR));
            if (!heap_buf) return false;
            bool eq = SUCCEEDED(strs->lpVtbl->GetString(strs, i, heap_buf, (UINT32)(nlen + 1u)))
                   && _wcsicmp(heap_buf, needle) == 0;
            free(heap_buf);
            if (eq) return true;
        }
    }
    return false;
}

// Matches a PostScript name (OpenType name ID 6) across `col`, preferring non-simulated faces
// because DirectWrite exposes synthetic oblique duplicates sharing the upright PostScript name.
static bool resolve_postscript_in_collection(
    UiText *t, IDWriteFontCollection *col, const WCHAR *ps_name, FaceSlot *out
) {
    if (!col || !ps_name || ps_name[0] == 0) return false;
    size_t plen = wcslen(ps_name);
    if (plen == 0u || plen >= PATH_CAP) return false;

    IDWriteFontFamily *best_ff = NULL;
    IDWriteFont *best_font = NULL;
    bool best_exact = false;

    UINT32 fam_count = col->lpVtbl->GetFontFamilyCount(col);
    for (UINT32 fi = 0u; fi < fam_count && !best_exact; fi++) {
        IDWriteFontFamily *ff = NULL;
        if (FAILED(col->lpVtbl->GetFontFamily(col, fi, &ff)) || !ff) continue;
        UINT32 fcount = ff->lpVtbl->GetFontCount(ff);
        for (UINT32 j = 0u; j < fcount; j++) {
            IDWriteFont *font = NULL;
            if (FAILED(ff->lpVtbl->GetFont(ff, j, &font)) || !font) continue;
            IDWriteLocalizedStrings *strs = NULL;
            BOOL exists = FALSE;
            bool matched = false;
            HRESULT hr = font->lpVtbl->GetInformationalStrings(
                font, DWRITE_INFORMATIONAL_STRING_POSTSCRIPT_NAME, &strs, &exists
            );
            if (SUCCEEDED(hr) && exists && strs) {
                matched = localized_strings_match_ci(strs, ps_name, plen);
            }
            DW_RELEASE(strs);
            if (matched) {
                bool is_exact = font->lpVtbl->GetSimulations(font) == 0u;
                if (is_exact || !best_font) {
                    DW_RELEASE(best_font);
                    DW_RELEASE(best_ff);
                    best_font = font;
                    best_ff = ff;
                    best_ff->lpVtbl->AddRef(best_ff);
                    best_exact = is_exact;
                    font = NULL;
                    if (best_exact) break;
                }
            }
            DW_RELEASE(font);
        }
        DW_RELEASE(ff);
    }

    if (!best_font || !best_ff) {
        DW_RELEASE(best_font);
        DW_RELEASE(best_ff);
        return false;
    }

    IDWriteFontFace *face = NULL;
    HRESULT hr = best_font->lpVtbl->CreateFontFace(best_font, &face);
    if (FAILED(hr) || !face) {
        DW_RELEASE(best_font);
        DW_RELEASE(best_ff);
        return false;
    }

    memset(out, 0, sizeof(*out));
    extract_family_name(best_ff, out->family, FAMILY_CAP);
    out->weight = best_font->lpVtbl->GetWeight(best_font);
    out->style = best_font->lpVtbl->GetStyle(best_font);
    out->face = face;
    face->lpVtbl->GetMetrics(face, &out->metrics);
    out->face_id = intern_face(t, face, NULL);
    out->set = true;
    DW_RELEASE(best_font);
    DW_RELEASE(best_ff);
    return true;
}

// Fonts the program carries (blood_ui_register_font): `Window.font(face, "mem:name")` opens one.
#define MEM_FONT_CAP 32u
typedef struct MemFont { char name[64]; uint8_t *data; uint32_t len; } MemFont;
static SRWLOCK  g_font_mu = SRWLOCK_INIT;
static MemFont  g_fonts[MEM_FONT_CAP];
static uint32_t g_font_n = 0u;
static IDWriteInMemoryFontFileLoader *g_mem_loader = NULL;

// The bytes are kept for the life of the process: DirectWrite reads them lazily. The first
// registration of a name wins.
uint64_t blood_ui_register_font(const uint8_t *name, uint64_t name_len, const uint8_t *data, uint64_t len) {
    if (!name || name_len == 0uLL || name_len >= sizeof(g_fonts[0].name) || !data || len == 0uLL || len > 0x10000000uLL) return 0uLL;
    AcquireSRWLockExclusive(&g_font_mu);
    uint64_t ok = 0uLL;
    for (uint32_t i = 0u; i < g_font_n; i++) {
        if (strlen(g_fonts[i].name) == name_len && memcmp(g_fonts[i].name, name, (size_t)name_len) == 0) ok = 1uLL;
    }
    uint8_t *copy = ok == 0uLL && g_font_n < MEM_FONT_CAP ? malloc((size_t)len) : NULL;
    if (copy) {
        memcpy(copy, data, (size_t)len);
        MemFont *f = &g_fonts[g_font_n++];
        memcpy(f->name, name, (size_t)name_len);
        f->data = copy;
        f->len = (uint32_t)len;
        ok = 1uLL;
    }
    ReleaseSRWLockExclusive(&g_font_mu);
    return ok;
}

static IDWriteFontFile *mem_font_file(UiText *t, const WCHAR *name) {
    IDWriteFontFile *file = NULL;
    AcquireSRWLockExclusive(&g_font_mu);
    if (!g_mem_loader) {
        IDWriteFactory5 *f5 = NULL;
        if (SUCCEEDED(t->factory->lpVtbl->QueryInterface(t->factory, &UI_IID_IDWriteFactory5, (void **)&f5)) && f5) {
            // DWRITE_FACTORY_TYPE_SHARED hands every window the same factory, so one registration serves all.
            if (SUCCEEDED(f5->lpVtbl->CreateInMemoryFontFileLoader(f5, &g_mem_loader)) && g_mem_loader) {
                if (FAILED(f5->lpVtbl->RegisterFontFileLoader(f5, g_mem_loader))) DW_RELEASE(g_mem_loader);
            }
            DW_RELEASE(f5);
        }
    }
    for (uint32_t i = 0u; g_mem_loader && i < g_font_n; i++) {
        size_t k = 0u;
        while (name[k] != 0 && name[k] == (WCHAR)(uint8_t)g_fonts[i].name[k]) k++;
        if (name[k] != 0 || g_fonts[i].name[k] != 0) continue;
        (void)g_mem_loader->lpVtbl->CreateInMemoryFontFileReference(g_mem_loader, t->factory, g_fonts[i].data, g_fonts[i].len, NULL, &file);
        break;
    }
    ReleaseSRWLockExclusive(&g_font_mu);
    return file;
}

static bool resolve_font_file(UiText *t, const WCHAR *wpath, DWRITE_FONT_WEIGHT weight, DWRITE_FONT_STYLE style, FaceSlot *out) {
    if (!t || !t->factory || !wpath || wpath[0] == 0) return false;
    IDWriteFontFile *ffile = NULL;
    HRESULT hr = S_OK;
    if (wcsncmp(wpath, L"mem:", 4u) == 0) ffile = mem_font_file(t, wpath + 4);
    else hr = t->factory->lpVtbl->CreateFontFileReference(t->factory, wpath, NULL, &ffile);
    if (FAILED(hr) || !ffile) return false;

    IDWriteFontSetBuilder *b0 = NULL;
    hr = t->factory->lpVtbl->CreateFontSetBuilder(t->factory, &b0);
    if (FAILED(hr) || !b0) { DW_RELEASE(ffile); return false; }

    IDWriteFontSetBuilder1 *b1 = NULL;
    hr = b0->lpVtbl->QueryInterface(b0, &UI_IID_IDWriteFontSetBuilder1, (void **)&b1);
    DW_RELEASE(b0);
    if (FAILED(hr) || !b1) { DW_RELEASE(ffile); return false; }

    hr = b1->lpVtbl->AddFontFile(b1, ffile);
    DW_RELEASE(ffile);
    if (FAILED(hr)) { DW_RELEASE(b1); return false; }

    IDWriteFontSet *fset = NULL;
    hr = b1->lpVtbl->CreateFontSet(b1, &fset);
    DW_RELEASE(b1);
    if (FAILED(hr) || !fset) return false;

    IDWriteFontCollection1 *col1 = NULL;
    hr = t->factory->lpVtbl->CreateFontCollectionFromFontSet(t->factory, fset, &col1);
    DW_RELEASE(fset);
    if (FAILED(hr) || !col1) return false;

    IDWriteFontCollection *col = (IDWriteFontCollection *)col1;
    UINT32 fcount = col->lpVtbl->GetFontFamilyCount(col);
    if (fcount == 0u) { DW_RELEASE(col); return false; }

    IDWriteFontFamily *ff = NULL;
    hr = col->lpVtbl->GetFontFamily(col, 0u, &ff);
    if (FAILED(hr) || !ff) { DW_RELEASE(col); return false; }

    WCHAR fam_name[FAMILY_CAP];
    extract_family_name(ff, fam_name, FAMILY_CAP);

    IDWriteFont *font = NULL;
    hr = ff->lpVtbl->GetFirstMatchingFont(ff, weight, DWRITE_FONT_STRETCH_NORMAL, style, &font);
    if (FAILED(hr) || !font) {
        hr = ff->lpVtbl->GetFont(ff, 0u, &font);
    }
    DW_RELEASE(ff);
    if (FAILED(hr) || !font) { DW_RELEASE(col); return false; }

    DWRITE_FONT_WEIGHT fweight = font->lpVtbl->GetWeight(font);
    DWRITE_FONT_STYLE fstyle = font->lpVtbl->GetStyle(font);
    IDWriteFontFace *face = NULL;
    hr = font->lpVtbl->CreateFontFace(font, &face);
    DW_RELEASE(font);
    if (FAILED(hr) || !face) { DW_RELEASE(col); return false; }

    memset(out, 0, sizeof(*out));
    memcpy(out->family, fam_name, sizeof(fam_name));
    out->weight = fweight;
    out->style = fstyle;
    out->collection = col; // Takes ownership of col1 ref.
    out->face = face;
    face->lpVtbl->GetMetrics(face, &out->metrics);
    out->face_id = intern_face(t, face, NULL);
    out->set = true;
    return true;
}

static bool init_default_slot(UiText *t, uint32_t slot, const WCHAR *primary, const WCHAR *alt, DWRITE_FONT_WEIGHT weight) {
    if (resolve_family_in_collection(t, t->sys_col, primary, weight, DWRITE_FONT_STYLE_NORMAL, true, &t->slots[slot])) return true;
    if (alt && resolve_family_in_collection(t, t->sys_col, alt, weight, DWRITE_FONT_STYLE_NORMAL, true, &t->slots[slot])) return true;
    return false;
}

static SRWLOCK                g_dw_lock = SRWLOCK_INIT;
static IDWriteFactory3       *g_dw_factory = NULL;
static IDWriteFontCollection *g_dw_sys_col = NULL;
static IDWriteFontFallback   *g_dw_fallback = NULL;

static bool acquire_dw_shared(IDWriteFactory3 **out_fac, IDWriteFontCollection **out_col, IDWriteFontFallback **out_fb) {
    AcquireSRWLockExclusive(&g_dw_lock);
    if (!g_dw_factory) {
        IDWriteFactory3 *fac = NULL;
        IDWriteFontCollection *col = NULL;
        IDWriteFontFallback *fb = NULL;
        HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, &UI_IID_IDWriteFactory3, (IUnknown **)&fac);
        if (SUCCEEDED(hr) && fac) {
            hr = fac->lpVtbl->GetSystemFontCollection(fac, &col, FALSE);
            if (SUCCEEDED(hr) && col) {
                hr = fac->lpVtbl->GetSystemFontFallback(fac, &fb);
                if (SUCCEEDED(hr) && fb) {
                    g_dw_factory = fac;
                    g_dw_sys_col = col;
                    g_dw_fallback = fb;
                } else {
                    DW_RELEASE(col);
                    DW_RELEASE(fac);
                }
            } else {
                DW_RELEASE(fac);
            }
        }
    }
    bool ok = g_dw_factory && g_dw_sys_col && g_dw_fallback;
    if (ok && out_fac && out_col && out_fb) {
        g_dw_factory->lpVtbl->AddRef(g_dw_factory);
        g_dw_sys_col->lpVtbl->AddRef(g_dw_sys_col);
        g_dw_fallback->lpVtbl->AddRef(g_dw_fallback);
        *out_fac = g_dw_factory;
        *out_col = g_dw_sys_col;
        *out_fb = g_dw_fallback;
    }
    ReleaseSRWLockExclusive(&g_dw_lock);
    return ok;
}

void ui_text_warm_up(void) {
    (void)acquire_dw_shared(NULL, NULL, NULL);
}

static bool ensure_default_slot(UiText *t, uint32_t slot) {
    if (!t || slot >= 8u) return false;
    if (t->slots[slot].set) return true;
    if (t->default_tried[slot]) return false;
    t->default_tried[slot] = true;
    static const DWRITE_FONT_WEIGHT sans_w[4] = {
        DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_WEIGHT_MEDIUM,
        DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_WEIGHT_BOLD
    };
    if (slot < 4u) {
        if (init_default_slot(t, slot, L"Segoe UI", L"Arial", sans_w[slot])) return true;
        if (slot == 0u) {
            UINT32 n = t->sys_col->lpVtbl->GetFontFamilyCount(t->sys_col);
            if (n > 0u) {
                IDWriteFontFamily *ff = NULL;
                if (SUCCEEDED(t->sys_col->lpVtbl->GetFontFamily(t->sys_col, 0u, &ff)) && ff) {
                    extract_family_name(ff, t->slots[0].family, FAMILY_CAP);
                    IDWriteFont *f = NULL;
                    if (SUCCEEDED(ff->lpVtbl->GetFirstMatchingFont(ff, DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &f)) && f) {
                        IDWriteFontFace *face = NULL;
                        if (SUCCEEDED(f->lpVtbl->CreateFontFace(f, &face)) && face) {
                            t->slots[0].face = face;
                            t->slots[0].weight = DWRITE_FONT_WEIGHT_REGULAR;
                            face->lpVtbl->GetMetrics(face, &t->slots[0].metrics);
                            t->slots[0].face_id = intern_face(t, face, NULL);
                            t->slots[0].set = true;
                        }
                        DW_RELEASE(f);
                    }
                    DW_RELEASE(ff);
                }
            }
        }
        return t->slots[slot].set;
    }
    if (slot == UI_FACE_MONO || slot == UI_FACE_TABULAR_MONO) {
        return init_default_slot(t, slot, L"Cascadia Mono", L"Consolas", DWRITE_FONT_WEIGHT_REGULAR);
    }
    if (slot == UI_FACE_LIGHT) {
        return init_default_slot(t, slot, L"Segoe UI", L"Arial", DWRITE_FONT_WEIGHT_LIGHT);
    }
    if (slot == UI_FACE_ICON) {
        return init_default_slot(t, slot, L"Segoe Fluent Icons", L"Segoe MDL2 Assets", DWRITE_FONT_WEIGHT_REGULAR);
    }
    return false;
}

static uint32_t resolve_slot_index(UiText *t, uint32_t face) {
    if (face < 8u) (void)ensure_default_slot(t, face);
    if (face < UI_FACE_SLOTS && t->slots[face].set) return face;
    (void)ensure_default_slot(t, 0u);
    return 0u;
}

UiText *ui_text_create(float scale) {
    UiText *t = calloc(1, sizeof(UiText));
    if (!t) return NULL;
    t->atlas_rows = 128u;
    t->atlas = calloc(t->atlas_rows, UI_ATLAS_DIM);
    t->scratch = calloc((size_t)GLYPH_MAX_PX * GLYPH_MAX_PX * 3u, 1u);
    BOOL smooth = FALSE;
    UINT kind = 0u;
    t->lcd = SystemParametersInfoW(SPI_GETFONTSMOOTHING, 0u, &smooth, 0u) && smooth
        && SystemParametersInfoW(SPI_GETFONTSMOOTHINGTYPE, 0u, &kind, 0u) && kind == FE_FONTSMOOTHINGCLEARTYPE;
    t->sc_entries = calloc(SHAPE_CACHE_SLOTS, sizeof(ShapeCacheEntry));
    t->sc_glyph_cap = SHAPE_CAP;
    t->sc_glyphs = malloc((size_t)t->sc_glyph_cap * sizeof(ShapedGlyph));
    t->sc_text = malloc(SHAPE_CACHE_TEXT_CAP);
    t->color_entries = calloc(COLOR_CAP, sizeof(ColorEntry));
    t->color_layer_cap = 256u;
    t->color_layers = malloc((size_t)t->color_layer_cap * sizeof(ColorLayer));
    t->visual = malloc((size_t)SHAPE_CAP * sizeof(ShapedGlyph));
    if (!t->color_entries || !t->color_layers || !t->visual || !t->atlas || !t->scratch || !t->sc_entries || !t->sc_glyphs || !t->sc_text) {
        ui_text_destroy(t);
        return NULL;
    }
    if (!ensure_u16_scratch(t, 512u) || !ensure_shape_scratch(t, 256u, 512u)) {
        ui_text_destroy(t);
        return NULL;
    }
    t->scale = (isfinite(scale) && scale >= 0.5f) ? scale : 1.0f;
    t->next_face_id = 1u;

    if (!acquire_dw_shared(&t->factory, &t->sys_col, &t->fallback)) {
        fprintf(stderr, "ui text_win: DirectWrite factory initialization failed\n");
        ui_text_destroy(t);
        return NULL;
    }
    HRESULT hr = t->factory->lpVtbl->CreateTextAnalyzer(t->factory, &t->analyzer);
    if (FAILED(hr) || !t->analyzer) {
        ui_text_destroy(t);
        return NULL;
    }

    forget_glyphs(t);
    return t;
}

void ui_text_destroy(UiText *t) {
    if (!t) return;
    for (uint32_t i = 0u; i < UI_FACE_SLOTS; i++) {
        if (t->slots[i].set) drop_slot(&t->slots[i]);
    }
    clear_face_cache(t);
    DW_RELEASE(t->fallback);
    DW_RELEASE(t->analyzer);
    DW_RELEASE(t->sys_col);
    DW_RELEASE(t->factory);
    free(t->color_entries);
    free(t->color_layers);
    free(t->visual);
    free(t->sc_text);
    free(t->sc_glyphs);
    free(t->sc_entries);
    free(t->sh_offs);
    free(t->sh_advs);
    free(t->sh_gprops);
    free(t->sh_gids);
    free(t->sh_tprops);
    free(t->sh_cmap);
    free(t->u16_buf);
    free(t->scratch);
    free(t->atlas);
    free(t);
}

void ui_text_set_scale(UiText *t, float scale) {
    if (!t || !isfinite(scale) || scale < 0.5f || scale == t->scale) return;
    t->scale = scale;
    t->atlas_full = true;
}

void ui_text_begin_frame(UiText *t) {
    if (t && t->atlas_full) forget_glyphs(t);
}

static bool utf8_to_utf16_buf(const uint8_t *s, uint64_t len, WCHAR *out, uint32_t out_cap, uint32_t *out_len) {
    if (len == 0u) {
        if (out_cap > 0u) out[0] = 0;
        if (out_len) *out_len = 0u;
        return true;
    }
    if (!s || len > 0x7FFFFFFFu || out_cap < 2u) return false;
    int need = MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, out, (int)(out_cap - 1u));
    if (need <= 0) return false;
    out[need] = 0;
    if (out_len) *out_len = (uint32_t)need;
    return true;
}

static bool spec_is_file_path(const uint8_t *spec, uint64_t len) {
    if (len > 4u && memcmp(spec, "mem:", 4u) == 0) return true;
    if (memchr(spec, '/', (size_t)len) != NULL || memchr(spec, '\\', (size_t)len) != NULL) return true;
    if (len >= 2u && spec[1] == ':') return true;
    if (len >= 4u) {
        const uint8_t *ext = spec + len - 4u;
        if ((ext[0] == '.') &&
            ((ext[1] == 't' || ext[1] == 'T') && (ext[2] == 't' || ext[2] == 'T') && (ext[3] == 'f' || ext[3] == 'F' || ext[3] == 'c' || ext[3] == 'C'))) {
            return true;
        }
        if ((ext[0] == '.') &&
            ((ext[1] == 'o' || ext[1] == 'O') && (ext[2] == 't' || ext[2] == 'T') && (ext[3] == 'f' || ext[3] == 'F'))) {
            return true;
        }
    }
    return false;
}

bool ui_text_has_icon_face(const UiText *t) {
    return t != NULL && ensure_default_slot((UiText *)t, UI_FACE_ICON);
}

uint32_t ui_text_face_style(const UiText *t, uint32_t face) {
    if (!t || face >= UI_FACE_SLOTS) return UINT32_MAX;
    if (face < 8u) (void)ensure_default_slot((UiText *)t, face);
    if (!t->slots[face].set) return UINT32_MAX;
    return (uint32_t)t->slots[face].style;
}

bool ui_text_register_face(UiText *t, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    if (!t || face < UI_FACE_USER || face >= UI_FACE_SLOTS || !spec || spec_len == 0u || spec_len >= PATH_CAP) return false;
    if (memchr(spec, 0, (size_t)spec_len) != NULL) return false;
    WCHAR wspec[PATH_CAP];
    uint32_t wlen = 0u;
    if (!utf8_to_utf16_buf(spec, spec_len, wspec, PATH_CAP, &wlen) || wlen == 0u) return false;

    // `ui.FONT_OBLIQUE` on top of the weight.
    DWRITE_FONT_STYLE style = (weight & 8u) != 0u ? DWRITE_FONT_STYLE_OBLIQUE : DWRITE_FONT_STYLE_NORMAL;
    weight &= 7u;
    DWRITE_FONT_WEIGHT dw_w = map_weight(weight > 3u ? 3u : weight);
    FaceSlot found;
    memset(&found, 0, sizeof(found));
    bool ok = false;
    if (spec_is_file_path(spec, spec_len)) {
        ok = resolve_font_file(t, wspec, dw_w, style, &found);
    } else {
        ok = resolve_family_in_collection(t, t->sys_col, wspec, dw_w, style, true, &found);
        if (!ok) {
            ok = resolve_postscript_in_collection(t, t->sys_col, wspec, &found);
        }
    }
    if (t->slots[face].set) drop_slot(&t->slots[face]);
    t->slot_rev[face]++;
    t->atlas_full = true;
    if (ok) t->slots[face] = found;
    return ok;
}

// -----------------------------------------------------------------------------
// DirectWrite Grayscale 1x1 R8 glyph rasterization (4 horizontal subbins)
// -----------------------------------------------------------------------------
static bool atlas_put(UiText *t, GlyphEntry *e, uint64_t key, uint32_t gw, uint32_t gh, int32_t bx, int32_t by);

static const GlyphEntry *raster_glyph(UiText *t, IDWriteFontFace *face, uint16_t face_id, uint32_t em_q4, uint16_t gid, uint32_t subbin, bool lcd) {
    if (!t || !face || face_id == 0u) return NULL;
    // Key layout (64 bits): lcd (1) | face_id (14) | em_q4 (16) | gid (16) | subbin (2) = 49 bits unique.
    uint64_t key = ((uint64_t)face_id << 34) | ((uint64_t)(em_q4 & 0xFFFFu) << 18) |
                   ((uint64_t)gid << 2) | (uint64_t)(subbin & 3u) | (lcd ? 1uLL << 48 : 0uLL);
    uint32_t home = (uint32_t)((key * 0x9E3779B97F4A7C15uLL) >> (64u - GLYPH_BITS));
    uint32_t ix = GLYPH_CAP;
    for (uint32_t probe = 0u; probe < 64u; probe++) {
        uint32_t i = (home + probe) & (GLYPH_CAP - 1u);
        if (!t->glyphs[i].used) { ix = i; break; }
        if (t->glyphs[i].key == key) return &t->glyphs[i];
    }
    if (ix == GLYPH_CAP) {
        t->atlas_full = true;
        return NULL;
    }
    GlyphEntry *e = &t->glyphs[ix];

    float em_px = (float)em_q4 * 0.25f;
    UINT16 indices[1] = { gid };
    FLOAT advances[1] = { 0.0f };
    DWRITE_GLYPH_OFFSET offsets[1] = { { 0.0f, 0.0f } };
    DWRITE_GLYPH_RUN gr = {
        .fontFace = face,
        .fontEmSize = em_px, // 1:1 logical pixel sizing, pixelsPerDip = 1.0f (NEVER * 96/72)
        .glyphCount = 1u,
        .glyphIndices = indices,
        .glyphAdvances = advances,
        .glyphOffsets = offsets,
        .isSideways = FALSE,
        .bidiLevel = 0u,
    };

    IDWriteGlyphRunAnalysis *analysis = NULL;
    HRESULT hr = t->factory->lpVtbl->CreateGlyphRunAnalysis(
        t->factory,
        &gr,
        NULL,
        DWRITE_RENDERING_MODE1_NATURAL_SYMMETRIC,
        DWRITE_MEASURING_MODE_NATURAL,
        DWRITE_GRID_FIT_MODE_ENABLED,
        lcd ? DWRITE_TEXT_ANTIALIAS_MODE_CLEARTYPE : DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE,
        (FLOAT)(subbin & 3u) * 0.25f,
        0.0f,
        &analysis
    );
    if (FAILED(hr) || !analysis) {
        *e = (GlyphEntry){ .key = key, .used = true };
        return e;
    }

    DWRITE_TEXTURE_TYPE kind = lcd ? DWRITE_TEXTURE_CLEARTYPE_3x1 : DWRITE_TEXTURE_ALIASED_1x1;
    RECT bounds = { 0, 0, 0, 0 };
    hr = analysis->lpVtbl->GetAlphaTextureBounds(analysis, kind, &bounds);
    int32_t bw = bounds.right - bounds.left;
    int32_t bh = bounds.bottom - bounds.top;
    if (FAILED(hr) || bw <= 0 || bh <= 0 || (uint32_t)bw > GLYPH_MAX_PX || (uint32_t)bh > GLYPH_MAX_PX) {
        DW_RELEASE(analysis);
        *e = (GlyphEntry){ .key = key, .used = true };
        return e;
    }
    uint32_t gw = (uint32_t)bw * (lcd ? 3u : 1u);
    uint32_t gh = (uint32_t)bh;
    hr = analysis->lpVtbl->CreateAlphaTexture(analysis, kind, &bounds, t->scratch, gw * gh);
    DW_RELEASE(analysis);
    if (FAILED(hr)) {
        *e = (GlyphEntry){ .key = key, .used = true };
        return e;
    }

    // Y-down bounds.top -> Y-up bitmap_top bearing
    if (!atlas_put(t, e, key, gw, gh, bounds.left, -bounds.top)) return NULL;
    e->lcd = lcd;
    return e;
}

// Copies the gw x gh coverage in t->scratch into the atlas as entry `e`.
static bool atlas_put(UiText *t, GlyphEntry *e, uint64_t key, uint32_t gw, uint32_t gh, int32_t bx, int32_t by) {
    if (t->shelf_x + gw + 1u >= UI_ATLAS_DIM) {
        t->shelf_x = 1u;
        t->shelf_y += t->shelf_h + 1u;
        t->shelf_h = 0u;
    }
    if (t->shelf_y + gh + 1u >= UI_ATLAS_DIM) {
        t->atlas_full = true;
        return false;
    }
    // Keep the full texture coordinates, but back only shelves that have glyphs.
    if (t->shelf_y + gh + 1u > t->atlas_rows) {
        uint32_t rows = t->atlas_rows;
        while (rows < t->shelf_y + gh + 1u) rows *= 2u;
        uint8_t *atlas = realloc(t->atlas, (size_t)rows * UI_ATLAS_DIM);
        if (!atlas) {
            t->atlas_full = true;
            return false;
        }
        memset(atlas + (size_t)t->atlas_rows * UI_ATLAS_DIM, 0, (size_t)(rows - t->atlas_rows) * UI_ATLAS_DIM);
        t->atlas = atlas;
        t->atlas_rows = rows;
    }
    uint32_t ax = t->shelf_x, ay = t->shelf_y;
    for (uint32_t r = 0u; r < gh; r++) {
        memcpy(t->atlas + (size_t)(ay + r) * UI_ATLAS_DIM + ax, t->scratch + (size_t)r * gw, gw);
    }
    t->shelf_x += gw + 1u;
    if (gh > t->shelf_h) t->shelf_h = gh;
    if (ay < t->dirty_y0) t->dirty_y0 = ay;
    if (ay + gh > t->dirty_y1) t->dirty_y1 = ay + gh;
    *e = (GlyphEntry){
        .key = key,
        .x = (uint16_t)ax,
        .y = (uint16_t)ay,
        .w = (uint16_t)gw,
        .h = (uint16_t)gh,
        .bx = (int16_t)bx,
        .by = (int16_t)by,
        .used = true,
    };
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

static const GlyphEntry *raster_icon(UiText *t, uint32_t icon, uint32_t px) {
    if (px > GLYPH_MAX_PX) px = GLYPH_MAX_PX;
    // face_id 0x3FFF is never handed out (FACE_ID_CAP), so icon keys never meet glyph keys.
    uint64_t key = (0x3FFFuLL << 34) | ((uint64_t)px << 18) | ((uint64_t)icon << 2);
    GlyphEntry *e = glyph_slot(t, key);
    if (!e || e->used) return e;
    if (!ui_icon_raster(icon, px, t->scratch)) return NULL;
    return atlas_put(t, e, key, px, px, 0, 0) ? e : NULL;
}

// The color layers of `gid`, or 0 when the glyph has none.
static uint32_t color_layers_of(UiText *t, IDWriteFontFace *face, uint16_t face_id, uint16_t gid, const ColorLayer **out) {
    *out = NULL;
    if (face_id == 0u) return 0u;
    uint32_t key = ((uint32_t)face_id << 16) | gid;
    uint32_t home = (key * 0x9E3779B1u) >> (32u - COLOR_BITS);
    ColorEntry *e = NULL;
    for (uint32_t probe = 0u; probe < 32u; probe++) {
        ColorEntry *c = &t->color_entries[(home + probe) & (COLOR_CAP - 1u)];
        if (c->used && c->key == key) {
            *out = t->color_layers + c->off;
            return c->n;
        }
        if (!c->used) { e = c; break; }
    }
    if (!e) {
        t->atlas_full = true; // the next frame starts with empty caches
        return 0u;
    }
    FLOAT adv = 0.0f;
    DWRITE_GLYPH_OFFSET off = { 0.0f, 0.0f };
    DWRITE_GLYPH_RUN gr = { .fontFace = face, .fontEmSize = 16.0f, .glyphCount = 1u, .glyphIndices = &gid, .glyphAdvances = &adv, .glyphOffsets = &off };
    IDWriteColorGlyphRunEnumerator *en = NULL;
    uint32_t from = t->color_layer_n;
    HRESULT hr = t->factory->lpVtbl->TranslateColorGlyphRun(t->factory, 0.0f, 0.0f, &gr, NULL, DWRITE_MEASURING_MODE_NATURAL, NULL, 0u, &en);
    if (SUCCEEDED(hr) && en) {
        BOOL more = FALSE;
        while (SUCCEEDED(en->lpVtbl->MoveNext(en, &more)) && more) {
            const DWRITE_COLOR_GLYPH_RUN *run = NULL;
            if (FAILED(en->lpVtbl->GetCurrentRun(en, &run)) || !run) break;
            for (UINT32 i = 0u; i < run->glyphRun.glyphCount && t->color_layer_n < COLOR_LAYER_CAP; i++) {
                if (t->color_layer_n == t->color_layer_cap) {
                    uint32_t cap = t->color_layer_cap * 2u;
                    ColorLayer *layers = realloc(t->color_layers, (size_t)cap * sizeof(ColorLayer));
                    if (!layers) {
                        DW_RELEASE(en);
                        t->color_layer_n = from;
                        t->atlas_full = true;
                        return 0u;
                    }
                    t->color_layers = layers;
                    t->color_layer_cap = cap;
                }
                ColorLayer *l = &t->color_layers[t->color_layer_n++];
                l->gid = run->glyphRun.glyphIndices[i];
                l->ink = run->paletteIndex == 0xFFFFu;
                memcpy(l->rgba, run->runColor, sizeof(l->rgba));
            }
        }
        DW_RELEASE(en);
    }
    if (t->color_layer_n >= COLOR_LAYER_CAP) t->atlas_full = true;
    *e = (ColorEntry){ .key = key, .off = from, .n = (uint16_t)(t->color_layer_n - from), .used = true };
    *out = t->color_layers + from;
    return e->n;
}

// -----------------------------------------------------------------------------
// UTF-16 shaping via IDWriteFontFallback::MapCharacters + IDWriteTextAnalyzer
// -----------------------------------------------------------------------------
static uint32_t quantize_em_q4(float em_px) {
    float q4 = roundf(em_px * 4.0f);
    if (q4 < 24.0f) q4 = 24.0f;
    if (q4 > 65535.0f) q4 = 65535.0f;
    return (uint32_t)q4;
}

// Bidi class R/AL ranges of the BMP plus the right-to-left SMP blocks (surrogates D802, D803, D83A, D83B).
static bool is_rtl_unit(WCHAR c) {
    return (c >= 0x0590u && c <= 0x08FFu) || (c >= 0xFB1Du && c <= 0xFDFFu) || (c >= 0xFE70u && c <= 0xFEFEu)
        || c == 0xD802u || c == 0xD803u || c == 0xD83Au || c == 0xD83Bu;
}
static bool is_bidi_control(WCHAR c) {
    return c == 0x200Fu || (c >= 0x202Au && c <= 0x202Eu) || (c >= 0x2066u && c <= 0x2069u);
}

// Fills `levels` and returns true when the text has any right-to-left part. The paragraph takes the
// direction of its first strong character, as dir="auto" does.
static bool bidi_levels(UiText *t, CTextSource *src, uint8_t *levels) {
    bool any = false;
    int first = 0;
    for (uint32_t i = 0u; i < src->len; i++) {
        WCHAR c = src->text[i];
        bool rtl = is_rtl_unit(c) || c == 0x200Fu;
        any = any || rtl || is_bidi_control(c);
        // Arabic digits and their separators are numbers, not letters: they set no direction.
        bool number = (c >= 0x0600u && c <= 0x0607u) || (c >= 0x0660u && c <= 0x066Cu) || c == 0x06DDu || (c >= 0x06F0u && c <= 0x06F9u);
        if (first == 0 && rtl && !number) first = -1;
        if (first == 0 && (IsCharAlphaW(c) || c == 0x200Eu)) first = 1;
    }
    if (!any) return false;
    src->rtl = first < 0;
    memset(levels, src->rtl ? 1 : 0, src->len);
    CTextSink sink;
    memset(&sink, 0, sizeof(sink));
    sink.iface.lpVtbl = &g_sink_vtbl;
    sink.levels = levels;
    sink.level_n = src->len;
    return SUCCEEDED(t->analyzer->lpVtbl->AnalyzeBidi(t->analyzer, &src->iface, 0u, src->len, &sink.iface));
}

typedef struct VisualRun { uint32_t from, n; uint8_t level; } VisualRun;

// Rule L2: reverse every stretch of runs at or above each level, from the highest down.
static void reorder_visual(UiText *t, VisualRun *runs, uint32_t run_n, uint32_t glyph_n) {
    uint8_t top = 0u;
    for (uint32_t i = 0u; i < run_n; i++) if (runs[i].level > top) top = runs[i].level;
    for (uint8_t lv = top; lv > 0u; lv--) {
        for (uint32_t i = 0u; i < run_n;) {
            if (runs[i].level < lv) { i++; continue; }
            uint32_t j = i;
            while (j < run_n && runs[j].level >= lv) j++;
            for (uint32_t a = i, b = j - 1u; a < b; a++, b--) {
                VisualRun tmp = runs[a];
                runs[a] = runs[b];
                runs[b] = tmp;
            }
            i = j;
        }
    }
    uint32_t w = 0u;
    for (uint32_t i = 0u; i < run_n; i++) {
        for (uint32_t k = 0u; k < runs[i].n && w < glyph_n; k++) {
            // DirectWrite shapes a right-to-left run in reading order.
            t->visual[w++] = t->shaped[runs[i].from + ((runs[i].level & 1u) ? runs[i].n - 1u - k : k)];
        }
    }
    memcpy(t->shaped, t->visual, (size_t)w * sizeof(ShapedGlyph));
}

#define VISUAL_RUN_CAP 512u

static uint32_t shape_utf16(
    UiText *t, const FaceSlot *slot, const WCHAR *wstr, uint32_t wlen,
    float base_em_px, bool intern_faces, float *out_width_px, bool *out_all_interned
) {
    *out_width_px = 0.0f;
    if (out_all_interned) *out_all_interned = true;
    if (!t || !slot || !slot->face || !wstr || wlen == 0u) return 0u;

    CTextSource src = { .iface = { &g_src_vtbl }, .text = wstr, .len = wlen, .locale = L"" };
    IDWriteFontCollection *base_col = slot->collection ? slot->collection : t->sys_col;
    const WCHAR *base_family = slot->family[0] ? slot->family : NULL;
    uint8_t level_buf[1024];
    uint8_t *levels = wlen <= sizeof(level_buf) ? level_buf : malloc(wlen);
    bool bidi = levels != NULL && bidi_levels(t, &src, levels);
    VisualRun vruns[VISUAL_RUN_CAP];
    uint32_t vrun_n = 0u;

    uint32_t out_n = 0u;
    float total_w = 0.0f;
    bool all_interned = true;

    uint32_t pos = 0u;
    while (pos < wlen && out_n < SHAPE_CAP) {
        UINT32 mapped_len = 0u;
        IDWriteFont *mapped_font = NULL;
        FLOAT mapped_scale = 1.0f;
        IDWriteFontFace *run_face = NULL;
        bool release_run_face = false;

        if (base_family != NULL) {
            HRESULT hr = t->fallback->lpVtbl->MapCharacters(
                t->fallback, &src.iface, pos, wlen - pos,
                base_col, base_family, slot->weight,
                slot->style, DWRITE_FONT_STRETCH_NORMAL,
                &mapped_len, &mapped_font, &mapped_scale
            );
            if (SUCCEEDED(hr) && mapped_len > 0u) {
                if (mapped_font) {
                    if (SUCCEEDED(mapped_font->lpVtbl->CreateFontFace(mapped_font, &run_face)) && run_face) {
                        release_run_face = true;
                    }
                    DW_RELEASE(mapped_font);
                }
            } else {
                mapped_len = wlen - pos;
                mapped_scale = 1.0f;
            }
        } else {
            mapped_len = wlen - pos;
            mapped_scale = 1.0f;
        }
        if (bidi) {
            uint32_t same = 1u;
            while (pos + same < wlen && levels[pos + same] == levels[pos]) same++;
            if (mapped_len == 0u || mapped_len > same) mapped_len = same;
        }
        BOOL rtl = bidi && (levels[pos] & 1u) != 0u;

        if (!run_face) {
            run_face = slot->face;
            mapped_scale = 1.0f;
            if (mapped_len == 0u) mapped_len = wlen - pos;
        }

        uint16_t run_face_id = intern_faces ? intern_face(t, run_face, NULL) : 0u;
        if (intern_faces && run_face_id == 0u) all_interned = false;
        float run_em = base_em_px * (isfinite(mapped_scale) && mapped_scale > 0.1f ? mapped_scale : 1.0f);
        uint32_t run_em_q4 = quantize_em_q4(run_em);
        float run_em_quant = (float)run_em_q4 * 0.25f;

        // Analyze and shape scripts inside [pos, pos + mapped_len), chunking on SCRIPT_CAP overflow.
        if (mapped_len > wlen - pos) mapped_len = wlen - pos;
        uint32_t seg_pos = pos;
        uint32_t seg_end = pos + mapped_len;
        while (seg_pos < seg_end && out_n < SHAPE_CAP) {
            CTextSink sink;
            memset(&sink, 0, sizeof(sink));
            sink.iface.lpVtbl = &g_sink_vtbl;
            HRESULT hr_sa = t->analyzer->lpVtbl->AnalyzeScript(t->analyzer, &src.iface, seg_pos, seg_end - seg_pos, &sink.iface);
            uint32_t covered = seg_end;
            if (sink.overflow && sink.count > 0u) {
                uint32_t cur = seg_pos;
                bool contiguous = true;
                for (uint32_t ri = 0u; ri < sink.count; ri++) {
                    if (sink.runs[ri].start != cur || sink.runs[ri].len == 0u || sink.runs[ri].len > seg_end - cur) {
                        contiguous = false;
                        break;
                    }
                    cur += sink.runs[ri].len;
                }
                if (contiguous && cur > seg_pos) {
                    covered = cur;
                } else {
                    sink.count = 1u;
                    sink.runs[0] = (ScriptRun){ .start = seg_pos, .len = seg_end - seg_pos, .sa = { 0u, DWRITE_SCRIPT_SHAPES_DEFAULT } };
                }
            } else if (FAILED(hr_sa) || sink.overflow || sink.count == 0u) {
                sink.count = 1u;
                sink.runs[0] = (ScriptRun){ .start = seg_pos, .len = seg_end - seg_pos, .sa = { 0u, DWRITE_SCRIPT_SHAPES_DEFAULT } };
            }

            for (uint32_t si = 0u; si < sink.count && out_n < SHAPE_CAP; si++) {
                uint32_t rstart = sink.runs[si].start;
                uint32_t rlen = sink.runs[si].len;
                if (rlen == 0u || rstart >= wlen) continue;
                if (rstart + rlen > wlen) rlen = wlen - rstart;

                uint32_t max_g = (rlen * 3u) / 2u + 16u;
                if (max_g > SHAPE_CAP) max_g = SHAPE_CAP;

                if (ensure_shape_scratch(t, rlen, max_g)) {
                    UINT32 actual = 0u;
                    HRESULT hrg = t->analyzer->lpVtbl->GetGlyphs(
                        t->analyzer, wstr + rstart, rlen, run_face, FALSE, rtl,
                        &sink.runs[si].sa, L"", NULL, NULL, NULL, 0u,
                        max_g, t->sh_cmap, t->sh_tprops, t->sh_gids, t->sh_gprops, &actual
                    );
                    if (SUCCEEDED(hrg) && actual > 0u) {
                        HRESULT hrp = t->analyzer->lpVtbl->GetGlyphPlacements(
                            t->analyzer, wstr + rstart, t->sh_cmap, t->sh_tprops, rlen,
                            t->sh_gids, t->sh_gprops, actual, run_face, run_em_quant,
                            FALSE, rtl, &sink.runs[si].sa, L"", NULL, NULL, 0u,
                            t->sh_advs, t->sh_offs
                        );
                        if (SUCCEEDED(hrp)) {
                            uint32_t ng = actual;
                            if (ng > SHAPE_CAP - out_n) ng = SHAPE_CAP - out_n;
                            uint32_t glyph_cl[SHAPE_CAP];
                            memset(glyph_cl, 0xFF, (size_t)ng * sizeof(glyph_cl[0]));
                            for (uint32_t ci = 0u; ci < rlen; ci++) {
                                uint32_t gi = t->sh_cmap[ci];
                                if (gi < ng && glyph_cl[gi] == UINT32_MAX) {
                                    glyph_cl[gi] = rstart + ci;
                                }
                            }
                            if (bidi && vrun_n < VISUAL_RUN_CAP) {
                                vruns[vrun_n++] = (VisualRun){ .from = out_n, .n = ng, .level = levels[rstart] };
                            } else {
                                bidi = false; // too many runs: keep reading order rather than drop text
                            }
                            for (uint32_t gi = 0u; gi < ng; gi++) {
                                uint32_t cl = glyph_cl[gi] != UINT32_MAX ? glyph_cl[gi] : rstart;
                                uint32_t cl_tagged = (cl & UI_CLUSTER_UNIT) | ((bidi ? (uint32_t)levels[rstart] & 0x7Fu : 0u) << UI_CLUSTER_LEVEL)
                                    | (wstr[cl] == L' ' ? UI_CLUSTER_SPACE : 0u);
                                t->shaped[out_n++] = (ShapedGlyph){
                                    .face = run_face,
                                    .face_id = run_face_id,
                                    .gid = t->sh_gids[gi],
                                    .em_q4 = run_em_q4,
                                    .u16_cluster = cl_tagged,
                                    .adv = t->sh_advs[gi],
                                    .dx = rtl ? -t->sh_offs[gi].advanceOffset : t->sh_offs[gi].advanceOffset,
                                    .dy = t->sh_offs[gi].ascenderOffset,
                                };
                                total_w += t->sh_advs[gi];
                            }
                        }
                    }
                }
            }
            seg_pos = covered;
        }

        if (release_run_face) {
            // face_cache holds an AddRef when interned, so release our temporary local ref.
            DW_RELEASE(run_face);
        }
        pos += mapped_len;
    }

    if (bidi && vrun_n > 0u) reorder_visual(t, vruns, vrun_n, out_n);
    if (levels != level_buf) free(levels);
    *out_width_px = total_w;
    if (out_all_interned) *out_all_interned = all_interned;
    return out_n;
}

static uint32_t shape_cache_home(uint32_t face_slot, uint32_t slot_rev, uint32_t em_q4, uint64_t utf8_hash) {
    uint64_t k = utf8_hash;
    k ^= ((uint64_t)face_slot << 48) ^ ((uint64_t)slot_rev << 24) ^ (uint64_t)em_q4;
    k *= 0x9E3779B97F4A7C15uLL;
    return (uint32_t)(k >> (64u - SHAPE_CACHE_BITS));
}

static uint32_t shape_cached(
    UiText *t, uint32_t face_slot, const uint8_t *utf8, uint32_t utf8_len,
    float em_px, const ShapedGlyph **out_glyphs, float *out_width_px
) {
    *out_glyphs = t->shaped;
    *out_width_px = 0.0f;
    if (!t || !utf8 || utf8_len == 0u || face_slot >= UI_FACE_SLOTS || !t->slots[face_slot].set) {
        return 0u;
    }
    uint32_t rev = t->slot_rev[face_slot];
    uint32_t em_q4 = quantize_em_q4(em_px);
    uint64_t h = hash_utf8_bytes(utf8, utf8_len);
    uint32_t home = shape_cache_home(face_slot, rev, em_q4, h);

    uint32_t empty_ix = SHAPE_CACHE_SLOTS;
    for (uint32_t probe = 0u; probe < SHAPE_CACHE_PROBES; probe++) {
        uint32_t ix = (home + probe) & (SHAPE_CACHE_SLOTS - 1u);
        const ShapeCacheEntry *e = &t->sc_entries[ix];
        if (!e->used) {
            empty_ix = ix;
            break;
        }
        if (e->hash == h && e->face_slot == face_slot && e->slot_rev == rev
            && e->em_q4 == em_q4 && e->text_len == utf8_len
            && memcmp(t->sc_text + e->text_off, utf8, utf8_len) == 0) {
            t->shape_cache_hits++;
            *out_glyphs = t->sc_glyphs + e->glyph_off;
            *out_width_px = e->width_px;
            return e->glyph_count;
        }
    }

    // Cache miss: convert UTF-8 -> UTF-16 into reusable scratch and shape via DirectWrite.
    t->shape_cache_misses++;
    if (!ensure_u16_scratch(t, utf8_len + 1u)) return 0u;
    uint32_t wlen = 0u;
    if (!utf8_to_utf16_buf(utf8, utf8_len, t->u16_buf, t->u16_cap, &wlen) || wlen == 0u) return 0u;

    float tw = 0.0f;
    bool all_interned = false;
    uint32_t n = shape_utf16(t, &t->slots[face_slot], t->u16_buf, wlen, em_px, true, &tw, &all_interned);
    *out_width_px = tw;
    *out_glyphs = t->shaped;

    if (all_interned && n <= SHAPE_CACHE_GLYPH_CAP && utf8_len <= SHAPE_CACHE_TEXT_CAP) {
        if (empty_ix == SHAPE_CACHE_SLOTS
            || t->sc_glyph_used + n > SHAPE_CACHE_GLYPH_CAP
            || t->sc_text_used + utf8_len > SHAPE_CACHE_TEXT_CAP) {
            clear_shape_cache(t);
            empty_ix = home & (SHAPE_CACHE_SLOTS - 1u);
        }
        // Entries store offsets. If growth fails, return the shaped run without caching it.
        if (t->sc_glyph_used + n > t->sc_glyph_cap) {
            uint32_t cap = t->sc_glyph_cap;
            while (cap < t->sc_glyph_used + n) cap *= 2u;
            if (cap > SHAPE_CACHE_GLYPH_CAP) cap = SHAPE_CACHE_GLYPH_CAP;
            ShapedGlyph *glyphs = realloc(t->sc_glyphs, (size_t)cap * sizeof(ShapedGlyph));
            if (!glyphs) return n;
            t->sc_glyphs = glyphs;
            t->sc_glyph_cap = cap;
        }
        uint32_t t_off = t->sc_text_used;
        uint32_t g_off = t->sc_glyph_used;
        memcpy(t->sc_text + t_off, utf8, utf8_len);
        if (n > 0u) memcpy(t->sc_glyphs + g_off, t->shaped, (size_t)n * sizeof(ShapedGlyph));
        t->sc_text_used += utf8_len;
        t->sc_glyph_used += n;
        t->sc_entries[empty_ix] = (ShapeCacheEntry){
            .hash = h,
            .face_slot = face_slot,
            .slot_rev = rev,
            .em_q4 = em_q4,
            .text_off = t_off,
            .text_len = utf8_len,
            .glyph_off = g_off,
            .glyph_count = n,
            .width_px = tw,
            .used = true,
        };
        *out_glyphs = t->sc_glyphs + g_off;
    }
    return n;
}

typedef struct EmitCtx {
    blood_f16x4 color;
    uint32_t    clip_ix;
    GlyphInst  *out;
    uint32_t    n;
    uint32_t    cap;
    float       shift_x, shift_y, loose, zoom, zoom_y;
    float       alpha;
} EmitCtx;

static void emit_plain(UiText *t, EmitCtx *em, IDWriteFontFace *face, uint16_t face_id, uint32_t em_q4, uint16_t gid, float gx, float base_px, float dy);

// A color glyph (emoji) is its layers, each a plain glyph of the same face in its own ink.
static void emit_glyph(UiText *t, EmitCtx *em, IDWriteFontFace *face, uint16_t face_id, uint32_t em_q4, uint16_t gid, float gx, float base_px, float dy) {
    const ColorLayer *layers = NULL;
    uint32_t n = color_layers_of(t, face, face_id, gid, &layers);
    if (n == 0u) {
        emit_plain(t, em, face, face_id, em_q4, gid, gx, base_px, dy);
        return;
    }
    blood_f16x4 ink = em->color;
    uint32_t clip_ix = em->clip_ix;
    for (uint32_t i = 0u; i < n; i++) {
        const ColorLayer *l = &layers[i];
        if (l->ink) {
            em->color = ink;
            em->clip_ix = clip_ix;
        } else {
            float a = l->rgba[3] * em->alpha;
            em->color = ui_f16x4(
                ui_win_srgb_to_lin((uint8_t)lrintf(l->rgba[0] * 255.0f)) * a,
                ui_win_srgb_to_lin((uint8_t)lrintf(l->rgba[1] * 255.0f)) * a,
                ui_win_srgb_to_lin((uint8_t)lrintf(l->rgba[2] * 255.0f)) * a, a);
            em->clip_ix = clip_ix & 0x3FFFFFFFu; // no text-contrast boost for a picture
        }
        emit_plain(t, em, face, face_id, em_q4, l->gid, gx, base_px, dy);
    }
    em->color = ink;
    em->clip_ix = clip_ix;
}

static void emit_plain(UiText *t, EmitCtx *em, IDWriteFontFace *face, uint16_t face_id, uint32_t em_q4, uint16_t gid, float gx, float base_px, float dy) {
    if (em->n >= em->cap || !isfinite(gx) || !isfinite(base_px) || !isfinite(dy)) return;
    float fl = floorf(gx);
    uint32_t subbin = (uint32_t)floorf((gx - fl) * 4.0f) & 3u;
    // Letters only, and none so large that the stripes do not show.
    bool lcd = t->lcd && (em->clip_ix >> 30) != 0u && em_q4 <= 64u * 4u;
    const GlyphEntry *e = raster_glyph(t, face, face_id, em_q4, gid, subbin, lcd);
    if (!e || e->w == 0u || e->h == 0u) return;
    float inv = 1.0f / (float)UI_ATLAS_DIM;
    GlyphInst *g = &em->out[em->n++];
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
    g->color = em->color;
    g->size = ui_f16x2((float)(e->lcd ? e->w / 3u : e->w) * em->zoom, (float)e->h * em->zoom_y);
    g->uv_pos = ui_f16x2((float)e->x * inv, (float)e->y * inv);
    g->uv_size = ui_f16x2((float)e->w * inv, (float)e->h * inv);
    g->clip_ix = e->lcd ? em->clip_ix | (3u << 30) : em->clip_ix;
}

static void emit_range(UiText *t, EmitCtx *em, const ShapedGlyph *glyphs, uint32_t i0, uint32_t i1, float x_px, float base_px) {
    float pen = x_px;
    for (uint32_t i = i0; i < i1; i++) {
        const ShapedGlyph *g = &glyphs[i];
        emit_glyph(t, em, g->face, g->face_id, g->em_q4, g->gid, pen + g->dx, base_px, g->dy);
        pen += g->adv;
    }
}

static void face_metrics_px(const DWRITE_FONT_METRICS *fm, float em_px, float *ascent_px, float *descent_px, float *line_px) {
    float du = fm->designUnitsPerEm > 0u ? (float)fm->designUnitsPerEm : 2048.0f;
    float k = em_px / du;
    *ascent_px = (float)fm->ascent * k;
    *descent_px = (float)fm->descent * k;
    float gap = (float)fm->lineGap * k;
    *line_px = fmaxf(*ascent_px + *descent_px + (gap > 0.0f ? gap : 0.0f), *ascent_px + *descent_px);
}

static void emit_line(UiText *t, EmitCtx *em, uint32_t fslot, const uint8_t *utf8, uint32_t utf8_len, float em_px, const TextRun *tr) {
    const FaceSlot *slot = &t->slots[fslot];
    float sc = t->scale;
    float box_x = tr->rect[0] * sc, box_w = tr->rect[2] * sc;
    float tw = 0.0f;
    const ShapedGlyph *glyphs = NULL;
    uint32_t n = shape_cached(t, fslot, utf8, utf8_len, em_px, &glyphs, &tw);
    uint32_t keep = n;
    UINT16 ell_gid = 0u;
    float ell_adv = 0.0f;
    if (tw > (tr->rect[2] + 1.0f) * sc && tr->rect[2] > 20.0f) {
        UINT32 cp = 0x2026u;
        if (SUCCEEDED(slot->face->lpVtbl->GetGlyphIndices(slot->face, &cp, 1u, &ell_gid)) && ell_gid != 0u) {
            DWRITE_GLYPH_METRICS gm;
            memset(&gm, 0, sizeof(gm));
            if (SUCCEEDED(slot->face->lpVtbl->GetDesignGlyphMetrics(slot->face, &ell_gid, 1u, &gm, FALSE))) {
                float du = slot->metrics.designUnitsPerEm > 0u ? (float)slot->metrics.designUnitsPerEm : 2048.0f;
                ell_adv = (float)gm.advanceWidth * em_px / du;
            }
        }
        float w = 0.0f;
        keep = 0u;
        while (keep < n && w + glyphs[keep].adv <= box_w - ell_adv) w += glyphs[keep++].adv;
        tw = w + ell_adv;
    }
    float ox = box_x;
    uint8_t al = tr->align & 0x03u;
    if (al == 1u && tw < box_w) ox += (box_w - tw) * 0.5f;
    else if (al == 2u && tw < box_w) ox += box_w - tw;
    float asc = 0.0f, desc = 0.0f, line = 0.0f;
    face_metrics_px(&slot->metrics, em_px, &asc, &desc, &line);
    float base = tr->rect[1] * sc + (tr->rect[3] * sc + asc - desc) * 0.5f;
    if ((tr->align & UI_RUN_TRIM_CAP) != 0u) {
        float du = slot->metrics.designUnitsPerEm > 0u ? (float)slot->metrics.designUnitsPerEm : 2048.0f;
        float cap = (float)slot->metrics.capHeight * (em_px / du);
        if (cap > 0.0f) base = tr->rect[1] * sc + (tr->rect[3] * sc + cap) * 0.5f;
    }
    emit_range(t, em, glyphs, 0u, keep, ox, base);
    if (keep < n && ell_gid != 0u) {
        float pen = ox;
        for (uint32_t i = 0u; i < keep; i++) pen += glyphs[i].adv;
        emit_glyph(t, em, slot->face, slot->face_id, quantize_em_q4(em_px), ell_gid, pen, base, 0.0f);
    }
}

static void emit_wrapped(UiText *t, EmitCtx *em, uint32_t fslot, const uint8_t *utf8, uint32_t utf8_len, float em_px, const TextRun *tr) {
    const FaceSlot *slot = &t->slots[fslot];
    float sc = t->scale;
    float box_x = tr->rect[0] * sc, box_w = tr->rect[2] * sc;
    float bottom = (tr->rect[1] + tr->rect[3]) * sc;
    float asc = 0.0f, desc = 0.0f, line = 0.0f;
    face_metrics_px(&slot->metrics, em_px, &asc, &desc, &line);
    float pitch = line;
    float base = tr->rect[1] * sc + pitch - desc;
    uint32_t lines = 0u;
    uint32_t p0 = 0u;
    while (p0 <= utf8_len) {
        uint32_t p1 = p0;
        while (p1 < utf8_len && utf8[p1] != '\n') p1++;
        float pw = 0.0f;
        const ShapedGlyph *glyphs = NULL;
        uint32_t n = p1 > p0 ? shape_cached(t, fslot, utf8 + p0, p1 - p0, em_px, &glyphs, &pw) : 0u;
        uint32_t start = 0u;
        do {
            if (base + desc > bottom + 0.5f || lines >= MAX_LINES) return;
            float w = 0.0f;
            uint32_t i = start, brk = UINT32_MAX;
            while (i < n) {
                float a = glyphs[i].adv;
                bool space = (glyphs[i].u16_cluster & UI_CLUSTER_SPACE) != 0u;
                if (w + a > box_w && i > start) {
                    // HostText.wrap consumes the first space if none in this run fit.
                    if (space && brk != i - 1u) brk = i;
                    break;
                }
                if (space) brk = i;
                w += a;
                i++;
            }
            uint32_t end = i, next = i;
            if (i < n && brk != UINT32_MAX && brk > start) { end = brk; next = brk + 1u; }
            emit_range(t, em, glyphs, start, end, box_x, base);
            lines++;
            base += pitch;
            start = next;
        } while (start < n);
        if (p1 >= utf8_len) break;
        p0 = p1 + 1u;
    }
}

static uint32_t text_shape_impl(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay, bool filter_band, uint32_t want_band,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
);

uint32_t ui_text_shape(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    return text_shape_impl(
        t, runs, run_count, text_bytes, text_len, overlay, false, 0u,
        out, start, cap, clips, clip_count, clip_cap, frame_clips
    );
}

uint32_t ui_text_shape_band(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay, uint32_t want_band,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    return text_shape_impl(
        t, runs, run_count, text_bytes, text_len, overlay, true, want_band,
        out, start, cap, clips, clip_count, clip_cap, frame_clips
    );
}

static uint32_t text_shape_impl(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay, bool filter_band, uint32_t want_band,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    if (!t || !runs || !text_bytes || !out || start >= cap) return 0u;
    EmitCtx em = { .out = out, .n = start, .cap = cap };
    for (uint32_t i = 0u; i < run_count; i++) {
        const TextRun *tr = &runs[i];
        if (((tr->align & UI_RUN_OVERLAY) != 0u) != overlay) continue;
        if (filter_band && ui_run_band(tr) != want_band) continue;
        // size_milli == 0 encodes a non-positive/NaN/Inf point size: draw zero pixels.
        if (tr->size_milli == 0u) continue;
        if (tr->byte_len == 0u || (uint64_t)tr->byte_off + (uint64_t)tr->byte_len > text_len) continue;
        if (!isfinite(tr->rect[0]) || !isfinite(tr->rect[1]) || !isfinite(tr->rect[2]) || !isfinite(tr->rect[3])) continue;
        if (!(tr->rect[2] > 1.0f) || !(tr->rect[3] > 1.0f) || tr->rgba[3] == 0u) continue;

        float shift_x = isfinite(tr->shift[0]) ? tr->shift[0] : 0.0f;
        float shift_y = isfinite(tr->shift[1]) ? tr->shift[1] : 0.0f;
        em.shift_x = shift_x * t->scale;
        em.shift_y = shift_y * t->scale;
        em.loose = isfinite(tr->loose) ? fminf(fmaxf(tr->loose, 0.0f), 1.0f) : 0.0f;

        bool clip_indexed = (tr->align & UI_RUN_CLIP_INDEX) != 0u;
        bool banded = clip_indexed && (tr->align & UI_RUN_BANDED) != 0u;
        ClipRect ref_clip = { { 0.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f } };
        bool has_ref = false;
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
        uint32_t pol = (tr->align & UI_RUN_ON_LIGHT) ? 1u : 2u;
        em.clip_ix = clip_ix | (pol << 30);
        float a = (float)tr->rgba[3] / 255.0f;
        em.alpha = a;
        em.color = ui_f16x4(
            ui_win_srgb_to_lin(tr->rgba[0]) * a,
            ui_win_srgb_to_lin(tr->rgba[1]) * a,
            ui_win_srgb_to_lin(tr->rgba[2]) * a,
            a
        );

        if (tr->face == UI_FACE_SVG) {
            if (tr->byte_len != 3u || em.n >= em.cap) continue;
            const uint8_t *u = text_bytes + tr->byte_off;
            uint32_t icon = (((uint32_t)u[0] & 0x0Fu) << 12 | ((uint32_t)u[1] & 0x3Fu) << 6 | ((uint32_t)u[2] & 0x3Fu)) - 0xE000u;
            uint32_t px = (uint32_t)lrintf((float)tr->size_milli / 16.0f * t->scale);
            const GlyphEntry *e = px > 0u ? raster_icon(t, icon, px) : NULL;
            if (!e || e->w == 0u) continue;
            float inv = 1.0f / (float)UI_ATLAS_DIM;
            float x = (tr->rect[0] + tr->rect[2] * 0.5f) * t->scale - (float)px * 0.5f;
            float y = (tr->rect[1] + tr->rect[3] * 0.5f) * t->scale - (float)px * 0.5f;
            GlyphInst *g = &em.out[em.n++];
            g->pos = (blood_f32x2){ roundf(x) + em.shift_x, roundf(y) + em.shift_y };
            g->color = em.color;
            g->size = ui_f16x2((float)e->w, (float)e->h);
            g->uv_pos = ui_f16x2((float)e->x * inv, (float)e->y * inv);
            g->uv_size = ui_f16x2((float)e->w * inv, (float)e->h * inv);
            g->clip_ix = em.clip_ix & 0x3FFFFFFFu;
            continue;
        }
        uint32_t fslot = resolve_slot_index(t, tr->face);
        if (!t->slots[fslot].set || !t->slots[fslot].face) continue;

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
        if (!(size_pt > 0.0f) || !isfinite(size_pt)) continue;
        if (size_pt < 6.0f) size_pt = 6.0f;
        // 1:1 logical pixel sizing (pixelsPerDip = 1.0f, never * 96/72).
        float em_px = size_pt * t->scale;

        const uint8_t *utf8 = text_bytes + tr->byte_off;
        if ((tr->align & UI_RUN_TRIM_CAP) == 0u && tr->rect[3] > size_pt * 2.2f) {
            emit_wrapped(t, &em, fslot, utf8, tr->byte_len, em_px, tr);
        } else {
            emit_line(t, &em, fslot, utf8, tr->byte_len, em_px, tr);
        }
    }
    return em.n - start;
}

bool ui_text_take_dirty(UiText *t, uint32_t *y0, uint32_t *y1) {
    if (!t || t->dirty_y1 <= t->dirty_y0) return false;
    *y0 = t->dirty_y0;
    *y1 = t->dirty_y1 > UI_ATLAS_DIM ? UI_ATLAS_DIM : t->dirty_y1;
    t->dirty_y0 = UI_ATLAS_DIM;
    t->dirty_y1 = 0u;
    return true;
}

uint32_t ui_text_atlas_rows(const UiText *t) {
    return t->atlas_rows;
}

const uint8_t *ui_text_atlas(const UiText *t) {
    return t ? t->atlas : NULL;
}

void ui_text_mark_all_dirty(UiText *t) {
    if (!t) return;
    t->dirty_y0 = 0u;
    t->dirty_y1 = t->atlas_rows;
}

void ui_text_mark_dirty_range(UiText *t, uint32_t y0, uint32_t y1) {
    if (!t || y1 <= y0) return;
    if (y1 > t->atlas_rows) y1 = t->atlas_rows;
    if (y0 < t->dirty_y0) t->dirty_y0 = y0;
    if (y1 > t->dirty_y1) t->dirty_y1 = y1;
}

void ui_text_shape_stats(const UiText *t, uint64_t *hits, uint64_t *misses) {
    if (hits) *hits = t ? t->shape_cache_hits : 0uLL;
    if (misses) *misses = t ? t->shape_cache_misses : 0uLL;
}

float ui_text_measure(
    UiText *t, float scale,
    const uint8_t *text, uint64_t text_len,
    float size_pt, uint32_t weight,
    const uint8_t *family, uint64_t family_len
) {
    if (!t || !text || text_len == 0u || text_len > 0x100000u || !isfinite(size_pt) || size_pt <= 0.0f) return 0.0f;
    float sc = (isfinite(scale) && scale >= 0.5f) ? scale : t->scale;
    float pt = size_pt < 6.0f ? 6.0f : size_pt;
    float em_px = pt * sc;

    FaceSlot temp_slot;
    memset(&temp_slot, 0, sizeof(temp_slot));
    weight = ui_win_sanitize_caller_face(weight);
    uint32_t fslot = resolve_slot_index(t, weight);
    const FaceSlot *use_slot = &t->slots[fslot];
    bool release_temp = false;

    if (family && family_len > 0u && family_len < FAMILY_CAP && memchr(family, 0, (size_t)family_len) == NULL) {
        WCHAR wfam[FAMILY_CAP];
        uint32_t wflen = 0u;
        if (utf8_to_utf16_buf(family, family_len, wfam, FAMILY_CAP, &wflen) && wflen > 0u) {
            DWRITE_FONT_WEIGHT fw = (weight == UI_FACE_LIGHT)
                ? DWRITE_FONT_WEIGHT_LIGHT
                : map_weight(weight <= 3u ? weight : 0u);
            if (resolve_family_in_collection(t, t->sys_col, wfam, fw, DWRITE_FONT_STYLE_NORMAL, false, &temp_slot)) {
                use_slot = &temp_slot;
                release_temp = true;
            }
        }
    }

    float width_px = 0.0f;
    if (!release_temp) {
        const ShapedGlyph *glyphs = NULL;
        (void)shape_cached(t, fslot, text, (uint32_t)text_len, em_px, &glyphs, &width_px);
    } else {
        if (ensure_u16_scratch(t, (uint32_t)text_len + 1u)) {
            uint32_t wlen = 0u;
            if (utf8_to_utf16_buf(text, text_len, t->u16_buf, t->u16_cap, &wlen) && wlen > 0u) {
                (void)shape_utf16(t, use_slot, t->u16_buf, wlen, em_px, false, &width_px, NULL);
            }
        }
        drop_slot(&temp_slot);
    }
    return width_px / sc;
}

// The caret map of one shaped line: `out[i]` is the x of the stop before byte `bytes[i]`, in points.
// A stop inside a ligature divides it evenly. Where two directions meet, the stop takes the edge of the
// enclosing (lower level) run, and the line ends take the paragraph's own edges.
bool ui_text_offsets(UiText *t, const uint8_t *text, uint32_t len, float size_pt, uint32_t face,
                     const uint64_t *bytes, uint64_t count, float *out) {
    if (!t || !text || len == 0u || len > 0x10000u || !(size_pt > 0.0f) || !isfinite(size_pt)) return false;
    face = ui_win_sanitize_caller_face(face);
    uint32_t fslot = resolve_slot_index(t, face);
    const ShapedGlyph *g = NULL;
    float width = 0.0f;
    float em_px = (size_pt < 6.0f ? 6.0f : size_pt) * t->scale;
    uint32_t n = shape_cached(t, fslot, text, len, em_px, &g, &width);
    uint32_t units = 0u;
    for (uint32_t i = 0u; i < len; i++) units += (text[i] & 0xC0u) == 0x80u ? 0u : (text[i] >= 0xF0u ? 2u : 1u);
    if (n == 0u || n >= SHAPE_CAP || units == 0u) return false;
    // Left and right edge and level of the cluster each UTF-16 unit belongs to; `lo < 0` marks a gap.
    typedef struct Cell { float lo, hi; uint32_t from, to; uint8_t level; } Cell;
    Cell *cells = malloc((size_t)units * sizeof(Cell));
    if (!cells) return false;
    for (uint32_t u = 0u; u < units; u++) cells[u] = (Cell){ .lo = -1.0f };
    float pen = 0.0f;
    for (uint32_t i = 0u; i < n; i++) {
        uint32_t u = g[i].u16_cluster & UI_CLUSTER_UNIT;
        if (u < units) {
            Cell *c = &cells[u];
            if (c->lo < 0.0f) *c = (Cell){ .lo = pen, .hi = pen + g[i].adv, .from = u, .to = u + 1u, .level = (uint8_t)((g[i].u16_cluster >> UI_CLUSTER_LEVEL) & 0x7Fu) };
            else { c->lo = fminf(c->lo, pen); c->hi = fmaxf(c->hi, pen + g[i].adv); }
        }
        pen += g[i].adv;
    }
    // Units without a glyph of their own belong to the cluster before them.
    for (uint32_t u = 0u; u < units; u++) {
        if (cells[u].lo >= 0.0f) continue;
        if (u == 0u) { free(cells); return false; }
        cells[u] = cells[u - 1u];
        for (uint32_t k = cells[u].from; k <= u; k++) cells[k].to = u + 1u;
    }
    uint8_t base = 255u;
    for (uint32_t u = 0u; u < units; u++) if (cells[u].level < base) base = cells[u].level;
    // The paragraph is right to left when its lowest level is odd, or when it starts at level 2 inside one.
    bool rtl = (base & 1u) != 0u;
    uint32_t at = 0u, unit = 0u;
    bool ok = true;
    for (uint64_t i = 0uLL; i < count && ok; i++) {
        if (bytes[i] < at || bytes[i] > len) { ok = false; break; }
        while (at < bytes[i]) {
            unit += (text[at] & 0xC0u) == 0x80u ? 0u : (text[at] >= 0xF0u ? 2u : 1u);
            at++;
        }
        float x;
        if (unit == 0u) x = rtl ? pen : 0.0f;
        else if (unit >= units) x = rtl ? 0.0f : pen;
        else {
            const Cell *c = &cells[unit], *p = &cells[unit - 1u];
            float part = (float)(unit - c->from) / (float)(c->to - c->from);
            if (p->level < c->level) x = (p->level & 1u) ? p->lo : p->hi;
            else x = (c->level & 1u) ? c->hi - (c->hi - c->lo) * part : c->lo + (c->hi - c->lo) * part;
        }
        out[i] = x / t->scale;
    }
    free(cells);
    return ok;
}

bool ui_text_font_metrics(UiText *t, float size_pt, uint32_t face, float out[4]) {
    if (!t || !out || !(size_pt > 0.0f) || !isfinite(size_pt)) return false;
    uint16_t sm = 65535u;
    if (size_pt < 4095.9375f) {
        long long rounded = llround((double)size_pt * 16.0);
        sm = (uint16_t)(rounded < 1 ? 1 : rounded);
    }
    float pt = (float)sm / 16.0f;
    if (pt < 6.0f) pt = 6.0f;
    face = ui_win_sanitize_caller_face(face);
    uint32_t fslot = resolve_slot_index(t, face);
    if (!t->slots[fslot].set || !t->slots[fslot].face) return false;
    const DWRITE_FONT_METRICS *fm = &t->slots[fslot].metrics;
    float asc = 0.0f, desc = 0.0f, line = 0.0f;
    face_metrics_px(fm, pt, &asc, &desc, &line);
    float du = fm->designUnitsPerEm > 0u ? (float)fm->designUnitsPerEm : 2048.0f;
    float lead = fmaxf(line - asc - desc, 0.0f);
    float cap = (float)fm->capHeight * (pt / du);
    if (!isfinite(asc) || !(asc > 0.0f) || !isfinite(desc) || !isfinite(lead) || !isfinite(cap)) {
        return false;
    }
    out[0] = asc;
    out[1] = desc;
    out[2] = lead;
    out[3] = cap;
    return true;
}