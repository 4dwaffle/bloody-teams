// The fonts behind text_linux.c (bloody-teams patch, see vendor/PATCH.md): registered bytes, files Fontconfig finds, and
// the faces opened from them. Included by text_linux.c alone.
#pragma once

#define FACE_CAP     512u
#define NO_FACE      0xFFFFu
#define PATH_CAP     1024u
#define MEM_FONT_CAP 32u

// Where a face's glyphs come from: a font file (or a registered font, "mem:name"), the face in it, the place on
// its axes ("wght=600"), and what is drawn on top because the family lacks it.
typedef struct {
    char path[PATH_CAP];
    char axes[128];
    int  index;
    bool oblique, bold, set;
} FaceFile;

// One open font, at any size. The metrics are parts of an em.
typedef struct {
    FaceFile   file;
    FT_Face    ft;
    hb_font_t *hb;
    cairo_font_face_t *color; // only for a font with color glyphs
    uint32_t   ft_q4;  // the size `ft` is set to, in quarter pixels
    uint32_t   hb_q4;  // the size `hb` is set to
    float      ascent, descent, line, cap;
} Face;

typedef struct MemFont { char name[64]; uint8_t *data; size_t len; } MemFont;
static pthread_mutex_t g_font_mu = PTHREAD_MUTEX_INITIALIZER;
static MemFont  g_fonts[MEM_FONT_CAP];
static uint32_t g_font_n;

// The bytes are kept for the life of the process: FreeType and HarfBuzz read them lazily. The first
// registration of a name wins.
uint64_t blood_ui_register_font(const uint8_t *name, uint64_t name_len, const uint8_t *data, uint64_t len) {
    if (!name || name_len == 0uLL || name_len >= sizeof(g_fonts[0].name) || !data || len == 0uLL || len > 0x10000000uLL) return 0uLL;
    pthread_mutex_lock(&g_font_mu);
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
        f->len = (size_t)len;
        ok = 1uLL;
    }
    pthread_mutex_unlock(&g_font_mu);
    return ok;
}

static bool mem_font(const char *name, const uint8_t **data, size_t *len) {
    bool ok = false;
    pthread_mutex_lock(&g_font_mu);
    for (uint32_t i = 0u; !ok && i < g_font_n; i++) {
        if (strcmp(g_fonts[i].name, name) != 0) continue;
        *data = g_fonts[i].data;
        *len = g_fonts[i].len;
        ok = true;
    }
    pthread_mutex_unlock(&g_font_mu);
    return ok;
}

// The Fontconfig weight of system weight w (0 regular, 1 medium, 2 semibold, 3 bold).
static int fc_weight(uint32_t w) {
    return w == 0 ? FC_WEIGHT_REGULAR : (w == 1 ? FC_WEIGHT_MEDIUM : (w == 2 ? FC_WEIGHT_SEMIBOLD : FC_WEIGHT_BOLD));
}

static bool name_matches(FcPattern *m, const char *object, const char *want) {
    FcChar8 *got = NULL;
    for (int i = 0; FcPatternGetString(m, object, i, &got) == FcResultMatch; i++) {
        if (got && strcasecmp((const char *)got, want) == 0) return true;
    }
    return false;
}

static bool face_of_pattern(FcPattern *m, bool want_oblique, FaceFile *out) {
    FcChar8 *file = NULL, *axes = NULL;
    if (FcPatternGetString(m, FC_FILE, 0, &file) != FcResultMatch || !file || strlen((const char *)file) >= PATH_CAP) return false;
    memset(out, 0, sizeof(*out));
    int slant = FC_SLANT_ROMAN;
    FcBool bold = FcFalse;
    if (FcPatternGetInteger(m, FC_INDEX, 0, &out->index) != FcResultMatch) out->index = 0;
    (void)FcPatternGetInteger(m, FC_SLANT, 0, &slant);
    (void)FcPatternGetBool(m, FC_EMBOLDEN, 0, &bold);
    if (FcPatternGetString(m, FC_FONT_VARIATIONS, 0, &axes) == FcResultMatch && axes) {
        snprintf(out->axes, sizeof(out->axes), "%s", (const char *)axes);
    }
    snprintf(out->path, sizeof(out->path), "%s", (const char *)file);
    out->oblique = want_oblique && slant == FC_SLANT_ROMAN;
    out->bold = bold == FcTrue;
    out->set = true;
    return true;
}

// The file Fontconfig answers for 'name' (a family, or a PostScript name when 'object' is
// FC_POSTSCRIPT_NAME) at 'weight'. With 'exact', only a face whose own name is 'name' counts:
// Fontconfig always answers something, so a substitute would otherwise pass for the family asked.
static bool fc_find(const char *object, const char *name, int weight, bool oblique, bool exact, FaceFile *out) {
    FcPattern *pat = FcPatternCreate();
    if (!pat) return false;
    FcPatternAddString(pat, object, (const FcChar8 *)name);
    FcPatternAddInteger(pat, FC_WEIGHT, weight);
    if (oblique) FcPatternAddInteger(pat, FC_SLANT, FC_SLANT_ITALIC);
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res = FcResultNoMatch;
    FcPattern *m = FcFontMatch(NULL, pat, &res);
    bool ok = m && (!exact || name_matches(m, object, name)) && face_of_pattern(m, oblique, out);
    if (m) FcPatternDestroy(m);
    FcPatternDestroy(pat);
    return ok;
}

// The best installed font that has `cp`.
static bool fc_find_char(uint32_t cp, bool emoji, bool bold, bool mono, FaceFile *out) {
    FcPattern *pat = FcPatternCreate();
    FcCharSet *set = FcCharSetCreate();
    bool ok = false;
    if (pat && set) {
        FcCharSetAddChar(set, cp);
        FcPatternAddCharSet(pat, FC_CHARSET, set);
        FcPatternAddString(pat, FC_FAMILY, (const FcChar8 *)(emoji ? "emoji" : (mono ? "monospace" : "sans-serif")));
        FcPatternAddInteger(pat, FC_WEIGHT, bold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR);
        FcPatternAddBool(pat, emoji ? FC_COLOR : FC_SCALABLE, FcTrue);
        FcConfigSubstitute(NULL, pat, FcMatchPattern);
        FcDefaultSubstitute(pat);
        FcResult res = FcResultNoMatch;
        FcPattern *m = FcFontMatch(NULL, pat, &res);
        FcCharSet *has = NULL;
        FcBool color = FcFalse;
        if (m) {
            (void)FcPatternGetBool(m, FC_COLOR, 0, &color);
            ok = FcPatternGetCharSet(m, FC_CHARSET, 0, &has) == FcResultMatch && FcCharSetHasChar(has, cp)
                && (!emoji || color) && face_of_pattern(m, false, out);
            FcPatternDestroy(m);
        }
    }
    if (set) FcCharSetDestroy(set);
    if (pat) FcPatternDestroy(pat);
    return ok;
}

static void drop_face(Face *f) {
    if (f->color) cairo_font_face_destroy(f->color);
    if (f->hb) hb_font_destroy(f->hb);
    if (f->ft) FT_Done_Face(f->ft);
    memset(f, 0, sizeof(*f));
}

// Puts both libraries at the same place on the axes of a variable font.
static void set_axes(FT_Library ft, Face *f, const char *axes) {
    hb_variation_t vars[16];
    unsigned n = 0u;
    for (const char *p = axes; *p && n < 16u;) {
        size_t len = strcspn(p, ",");
        if (hb_variation_from_string(p, (int)len, &vars[n])) n++;
        p += len;
        if (*p) p++;
    }
    FT_MM_Var *mm = NULL;
    if (n == 0u || FT_Get_MM_Var(f->ft, &mm) != 0) return;
    hb_font_set_variations(f->hb, vars, n);
    FT_Fixed at[16];
    FT_UInt count = mm->num_axis < 16u ? mm->num_axis : 16u;
    for (FT_UInt a = 0u; a < count; a++) {
        at[a] = mm->axis[a].def;
        for (unsigned i = 0u; i < n; i++) {
            if (mm->axis[a].tag != vars[i].tag) continue;
            float v = fminf(fmaxf(vars[i].value, (float)mm->axis[a].minimum / 65536.0f), (float)mm->axis[a].maximum / 65536.0f);
            at[a] = (FT_Fixed)lrintf(v * 65536.0f);
        }
    }
    (void)FT_Set_Var_Design_Coordinates(f->ft, count, at);
    (void)FT_Done_MM_Var(ft, mm);
}

static uint32_t glyph_of(const Face *f, uint32_t cp) {
    hb_codepoint_t g = 0u;
    return hb_font_get_nominal_glyph(f->hb, cp, &g) ? g : 0u;
}

static bool load_face(FT_Library ft, const FaceFile *file, Face *f) {
    memset(f, 0, sizeof(*f));
    f->file = *file;
    hb_blob_t *blob;
    if (strncmp(file->path, "mem:", 4u) == 0) {
        const uint8_t *data = NULL;
        size_t len = 0u;
        if (!mem_font(file->path + 4, &data, &len)) return false;
        blob = hb_blob_create((const char *)data, (unsigned)len, HB_MEMORY_MODE_READONLY, NULL, NULL);
        if (FT_New_Memory_Face(ft, data, (FT_Long)len, file->index, &f->ft) != 0) f->ft = NULL;
    } else {
        blob = hb_blob_create_from_file(file->path);
        if (FT_New_Face(ft, file->path, file->index, &f->ft) != 0) f->ft = NULL;
    }
    hb_face_t *hbf = hb_face_create(blob, (unsigned)file->index & 0xFFFFu);
    hb_blob_destroy(blob);
    f->hb = hb_font_create(hbf);
    if (!f->ft || hb_face_get_glyph_count(hbf) == 0u) {
        hb_face_destroy(hbf);
        drop_face(f);
        return false;
    }
    // The upper half of an index names an instance of a variable font; 0x8000 only says that it is one.
    unsigned instance = (unsigned)file->index >> 16;
    if (instance > 0u && instance < 0x8000u) hb_font_set_var_named_instance(f->hb, instance - 1u);
    if (file->axes[0]) set_axes(ft, f, file->axes);
    hb_ot_font_set_funcs(f->hb);
    if (hb_ot_color_has_layers(hbf) || hb_ot_color_has_paint(hbf) || hb_ot_color_has_png(hbf) || hb_ot_color_has_svg(hbf)) {
        f->color = cairo_ft_font_face_create_for_ft_face(f->ft, FT_LOAD_COLOR);
    }
    float upem = (float)hb_face_get_upem(hbf);
    hb_face_destroy(hbf);
    const TT_HoriHeader *hhea = (const TT_HoriHeader *)FT_Get_Sfnt_Table(f->ft, FT_SFNT_HHEA);
    const TT_OS2 *os2 = (const TT_OS2 *)FT_Get_Sfnt_Table(f->ft, FT_SFNT_OS2);
    // A font of bitmaps alone has no scalable metrics in FreeType.
    bool bare = f->ft->ascender == 0 && hhea != NULL;
    f->ascent = (float)(bare ? hhea->Ascender : f->ft->ascender) / upem;
    f->descent = -(float)(bare ? hhea->Descender : f->ft->descender) / upem;
    f->line = fmaxf((float)f->ft->height / upem, f->ascent + f->descent);
    if (os2 && os2->version >= 2u && os2->version != 0xFFFFu && os2->sCapHeight > 0) {
        f->cap = (float)os2->sCapHeight / upem;
    } else {
        hb_glyph_extents_t ext;
        hb_font_set_scale(f->hb, (int)upem, (int)upem);
        if (hb_font_get_glyph_extents(f->hb, glyph_of(f, 'H'), &ext) && ext.y_bearing > 0) f->cap = (float)ext.y_bearing / upem;
    }
    return true;
}
