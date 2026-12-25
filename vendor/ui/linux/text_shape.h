// Shaping behind text_linux.c (bloody-teams patch, see vendor/PATCH.md): UTF-8 into glyphs from left to right, with a
// fallback font for what the run's own lacks, emoji in color and both directions of writing. Included by text_linux.c alone.
#pragma once

static uint64_t hash_text(uint32_t font_key, const uint8_t *s, uint32_t len) {
    uint64_t h = 0xcbf29ce484222325uLL ^ font_key;
    h = (h ^ len) * 0x00000100000001b3uLL;
    for (uint32_t i = 0; i < len; i++) h = (h ^ (uint64_t)s[i]) * 0x00000100000001b3uLL;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9uLL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebuLL;
    return h ^ (h >> 31);
}

static bool ensure_shaped(UiText *t, uint32_t need) {
    if (need <= t->shaped_cap) return true;
    uint32_t next = t->shaped_cap ? t->shaped_cap : 1024u;
    while (next < need) next = next > UINT32_MAX / 2u ? need : next * 2u;
    Shaped *a = realloc(t->shaped, (size_t)next * sizeof(Shaped));
    if (a) t->shaped = a;
    Shaped *b = realloc(t->visual, (size_t)next * sizeof(Shaped));
    if (b) t->visual = b;
    if (!a || !b) return false;
    t->shaped_cap = next;
    return true;
}

static bool ensure_cps(UiText *t, uint32_t need) {
    if (need <= t->cp_cap) return true;
    uint32_t next = t->cp_cap ? t->cp_cap : 1024u;
    while (next < need) next = next > UINT32_MAX / 2u ? need : next * 2u;
#define GROW(field) do { void *p = realloc(t->field, (size_t)next * sizeof(*t->field)); if (!p) return false; t->field = p; } while (0)
    GROW(cps);
    GROW(offs);
    GROW(levels);
    GROW(types);
    GROW(brackets);
    GROW(runs);
#undef GROW
    t->cp_cap = next;
    return true;
}

// Unicode's Emoji_Presentation: what is a picture without a variation selector.
static bool is_emoji(uint32_t c) {
    static const uint32_t ranges[][2] = {
        { 0x231A, 0x231B }, { 0x23E9, 0x23EC }, { 0x23F0, 0x23F0 }, { 0x23F3, 0x23F3 }, { 0x25FD, 0x25FE }, { 0x2614, 0x2615 },
        { 0x2648, 0x2653 }, { 0x267F, 0x267F }, { 0x2693, 0x2693 }, { 0x26A1, 0x26A1 }, { 0x26AA, 0x26AB }, { 0x26BD, 0x26BE },
        { 0x26C4, 0x26C5 }, { 0x26CE, 0x26CE }, { 0x26D4, 0x26D4 }, { 0x26EA, 0x26EA }, { 0x26F2, 0x26F3 }, { 0x26F5, 0x26F5 },
        { 0x26FA, 0x26FA }, { 0x26FD, 0x26FD }, { 0x2705, 0x2705 }, { 0x270A, 0x270B }, { 0x2728, 0x2728 }, { 0x274C, 0x274C },
        { 0x274E, 0x274E }, { 0x2753, 0x2755 }, { 0x2757, 0x2757 }, { 0x2795, 0x2797 }, { 0x27B0, 0x27B0 }, { 0x27BF, 0x27BF },
        { 0x2B1B, 0x2B1C }, { 0x2B50, 0x2B50 }, { 0x2B55, 0x2B55 }, { 0x1F004, 0x1F004 }, { 0x1F0CF, 0x1F0CF }, { 0x1F18E, 0x1F18E },
        { 0x1F191, 0x1F19A }, { 0x1F1E6, 0x1F1FF }, { 0x1F201, 0x1F201 }, { 0x1F21A, 0x1F21A }, { 0x1F22F, 0x1F22F }, { 0x1F232, 0x1F236 },
        { 0x1F238, 0x1F23A }, { 0x1F250, 0x1F251 }, { 0x1F300, 0x1F320 }, { 0x1F32D, 0x1F335 }, { 0x1F337, 0x1F37C }, { 0x1F37E, 0x1F393 },
        { 0x1F3A0, 0x1F3CA }, { 0x1F3CF, 0x1F3D3 }, { 0x1F3E0, 0x1F3F0 }, { 0x1F3F4, 0x1F3F4 }, { 0x1F3F8, 0x1F43E }, { 0x1F440, 0x1F440 },
        { 0x1F442, 0x1F4FC }, { 0x1F4FF, 0x1F53D }, { 0x1F54B, 0x1F54E }, { 0x1F550, 0x1F567 }, { 0x1F57A, 0x1F57A }, { 0x1F595, 0x1F596 },
        { 0x1F5A4, 0x1F5A4 }, { 0x1F5FB, 0x1F64F }, { 0x1F680, 0x1F6C5 }, { 0x1F6CC, 0x1F6CC }, { 0x1F6D0, 0x1F6D2 }, { 0x1F6D5, 0x1F6D8 },
        { 0x1F6DC, 0x1F6DF }, { 0x1F6EB, 0x1F6EC }, { 0x1F6F4, 0x1F6FC }, { 0x1F7E0, 0x1F7EB }, { 0x1F7F0, 0x1F7F0 }, { 0x1F90C, 0x1F93A },
        { 0x1F93C, 0x1F945 }, { 0x1F947, 0x1F9FF }, { 0x1FA70, 0x1FAFF },
    };
    uint32_t count = sizeof(ranges) / sizeof(ranges[0]), lo = 0u, hi = count;
    if (c < ranges[0][0]) return false;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2u;
        if (c > ranges[mid][1]) lo = mid + 1u;
        else hi = mid;
    }
    return lo < count && c >= ranges[lo][0];
}

static bool is_ignorable(uint32_t c) {
    return c < 32u || (c >= 0x200Bu && c <= 0x200Fu) || (c >= 0x2028u && c <= 0x202Eu) || (c >= 0x2060u && c <= 0x206Fu)
        || (c >= 0xFE00u && c <= 0xFE0Fu) || c == 0xFEFFu || (c >= 0xE0000u && c <= 0xE0FFFu);
}

static bool is_bidi_control(uint32_t c) {
    return c == 0x200Fu || (c >= 0x202Au && c <= 0x202Eu) || (c >= 0x2066u && c <= 0x2069u);
}

// Whether `c` belongs to the character before it, so both need the same font.
static bool joins(uint32_t c, uint32_t before) {
    if (c < 0x300u) return false;
    if (c == 0x200Du || before == 0x200Du || (c >= 0xFE00u && c <= 0xFE0Fu) || (c >= 0x1F3FBu && c <= 0x1F3FFu) || (c >= 0xE0020u && c <= 0xE007Fu)) return true;
    hb_unicode_general_category_t k = hb_unicode_general_category(hb_unicode_funcs_get_default(), c);
    return k == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK || k == HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK || k == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK;
}

// The font for the characters [from, to) that belong together.
static uint16_t face_for(UiText *t, uint16_t own, bool mono, uint32_t from, uint32_t to) {
    const uint32_t *cps = t->cps;
    uint32_t base = cps[from];
    bool picture = is_emoji(base), text = false, whole = true;
    for (uint32_t i = from; i < to; i++) {
        if (cps[i] == 0xFE0Fu || cps[i] == 0x20E3u) picture = true;
        if (cps[i] == 0xFE0Eu) text = true;
        if (!is_ignorable(cps[i]) && glyph_of(&t->faces[own], cps[i]) == 0u) whole = false;
    }
    if (picture && !text) {
        uint16_t f = fallback_face(t, base, true, false, false);
        if (f != NO_FACE) return f;
    }
    if (whole) return own;
    const FaceFile *file = &t->faces[own].file;
    uint16_t f = fallback_face(t, base, false, own == t->slots[3] || file->bold || strstr(file->path, "Bold") != NULL, mono);
    // Some symbols only the emoji font has.
    if (f == NO_FACE) f = fallback_face(t, base, true, false, false);
    return f != NO_FACE ? f : own;
}

// Fills t->levels and answers whether any text runs right to left. The paragraph takes the direction of its
// first strong character, as dir="auto" does.
static bool bidi_levels(UiText *t, uint32_t n) {
    bool any = false;
    for (uint32_t i = 0u; i < n && !any; i++) {
        uint32_t c = t->cps[i];
        FriBidiCharType type = c >= 0x590u ? fribidi_get_bidi_type(c) : FRIBIDI_TYPE_ON;
        // Arabic digits set no direction, but what stands between them turns.
        any = c >= 0x590u && (is_bidi_control(c) || FRIBIDI_IS_RTL(type) || FRIBIDI_IS_ARABIC(type));
    }
    memset(t->levels, 0, n);
    if (!any) return false;
    fribidi_get_bidi_types(t->cps, (FriBidiStrIndex)n, t->types);
    fribidi_get_bracket_types(t->cps, (FriBidiStrIndex)n, t->types, t->brackets);
    FriBidiParType par = FRIBIDI_PAR_ON;
    if (fribidi_get_par_embedding_levels_ex(t->types, t->brackets, (FriBidiStrIndex)n, &par, (FriBidiLevel *)t->levels) == 0) {
        memset(t->levels, 0, n);
        return false;
    }
    // FriBidi gives a control character no level of its own.
    for (uint32_t i = 0u; i < n; i++) if (t->levels[i] > 126u) t->levels[i] = i > 0u ? t->levels[i - 1u] : 0u;
    return true;
}

static uint32_t decode(UiText *t, const uint8_t *s, uint32_t len) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < len;) {
        uint32_t c = s[i], k = c < 0x80u ? 1u : (c >= 0xF0u ? 4u : (c >= 0xE0u ? 3u : (c >= 0xC0u ? 2u : 0u)));
        bool good = k > 0u && k <= len - i;
        for (uint32_t j = 1u; good && j < k; j++) good = (s[i + j] & 0xC0u) == 0x80u;
        t->offs[n] = i;
        t->cps[n++] = good ? ui_utf8_scalar_at(s, len, i) : 0xFFFDu;
        i += good ? k : 1u;
    }
    return n;
}

// Splits t->cps into runs in reading order.
static uint32_t itemize(UiText *t, uint32_t n, uint16_t own, bool mono) {
    hb_unicode_funcs_t *uf = hb_unicode_funcs_get_default();
    uint32_t run_n = 0u;
    hb_script_t script = HB_SCRIPT_COMMON;
    for (uint32_t i = 0u; i < n;) {
        uint32_t c = t->cps[i], end = i + 1u;
        // Two regional indicators make one flag.
        if (c >= 0x1F1E6u && c <= 0x1F1FFu && end < n && t->cps[end] >= 0x1F1E6u && t->cps[end] <= 0x1F1FFu) end++;
        while (end < n && joins(t->cps[end], t->cps[end - 1u])) end++;
        hb_script_t sc = c < 0x80u ? ((c | 32u) >= 'a' && (c | 32u) <= 'z' ? HB_SCRIPT_LATIN : HB_SCRIPT_COMMON) : hb_unicode_script(uf, c);
        bool neutral = sc == HB_SCRIPT_COMMON || sc == HB_SCRIPT_INHERITED || sc == HB_SCRIPT_UNKNOWN;
        if (neutral) sc = script;
        Run *r = run_n > 0u ? &t->runs[run_n - 1u] : NULL;
        uint16_t face = r && is_ignorable(c) ? r->face : face_for(t, own, mono, i, end);
        if (r && r->face == face && r->level == t->levels[i] && (r->script == sc || r->script == HB_SCRIPT_COMMON)) {
            r->to = end;
            r->script = sc;
        } else {
            t->runs[run_n++] = (Run){ .from = i, .to = end, .face = face, .level = t->levels[i], .script = sc };
        }
        script = sc;
        i = end;
    }
    return run_n;
}

// Rule L2: reverse every stretch of runs at or above each level, from the highest down.
static void reorder_runs(Run *runs, uint32_t n) {
    uint8_t top = 0u;
    for (uint32_t i = 0u; i < n; i++) if (runs[i].level > top) top = runs[i].level;
    for (uint8_t lv = top; lv > 0u; lv--) {
        for (uint32_t i = 0u; i < n;) {
            if (runs[i].level < lv) { i++; continue; }
            uint32_t j = i;
            while (j < n && runs[j].level >= lv) j++;
            for (uint32_t a = i, b = j - 1u; a < b; a++, b--) {
                Run tmp = runs[a];
                runs[a] = runs[b];
                runs[b] = tmp;
            }
            i = j;
        }
    }
}

// Shapes one run into t->shaped from `total` on; HarfBuzz hands a right-to-left run over from left to right.
static uint32_t shape_run(UiText *t, Run *r, uint32_t q4, const uint8_t *s, uint32_t len, uint32_t b0, uint32_t b1, uint32_t total) {
    Face *f = &t->faces[r->face];
    if (f->hb_q4 != q4) {
        hb_font_set_scale(f->hb, (int)(q4 * 16u), (int)(q4 * 16u));
        f->hb_q4 = q4;
    }
    hb_buffer_clear_contents(t->buf);
    hb_buffer_add_utf8(t->buf, (const char *)s, (int)len, b0, (int)(b1 - b0));
    hb_buffer_set_script(t->buf, r->script == HB_SCRIPT_COMMON ? HB_SCRIPT_LATIN : r->script);
    hb_buffer_set_language(t->buf, hb_language_get_default());
    hb_buffer_set_direction(t->buf, (r->level & 1u) != 0u ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    hb_shape(f->hb, t->buf, NULL, 0);
    unsigned count = 0u;
    const hb_glyph_info_t *info = hb_buffer_get_glyph_infos(t->buf, &count);
    const hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(t->buf, &count);
    r->g0 = r->g1 = total;
    if (!ensure_shaped(t, total + count)) return total;
    for (unsigned i = 0u; i < count; i++) {
        uint32_t at = info[i].cluster;
        // A control character has no picture, not even an empty box.
        bool hidden = info[i].codepoint == 0u && s[at] < 32u;
        t->shaped[total++] = (Shaped){
            .gid = info[i].codepoint, .cluster = at,
            .adv = hidden ? 0.0f : (float)pos[i].x_advance / 64.0f,
            .dx = (float)pos[i].x_offset / 64.0f, .dy = (float)pos[i].y_offset / 64.0f,
            .face = hidden ? NO_FACE : r->face, .level = r->level,
        };
    }
    r->g1 = total;
    return total;
}

// Shapes 'len' bytes into glyphs from left to right. Answers the glyph count and, through width_px, their
// whole advance, and returns the glyphs in *out_glyphs, which the next call may overwrite.
static uint32_t shape(UiText *t, uint16_t own, uint32_t q4, const uint8_t *s, uint32_t len, float *width_px, const Shaped **out_glyphs) {
    *width_px = 0.0f;
    *out_glyphs = t->shaped;
    if (!s || len == 0u || len > (uint32_t)INT32_MAX) return 0u;
    uint32_t font_key = ((uint32_t)own << 16) | q4;
    bool cacheable = len <= SHAPE_MAX_BYTES;
    uint64_t hash = 0uLL;
    ShapeEntry *victim = NULL;
    if (cacheable) {
        hash = hash_text(font_key, s, len);
        ShapeEntry *set = &t->shapes[(hash & (SHAPE_SETS - 1u)) * SHAPE_WAYS];
        for (uint32_t way = 0; way < SHAPE_WAYS; way++) {
            ShapeEntry *e = &set[way];
            if (e->used && e->hash == hash && e->font_key == font_key && e->byte_len == len &&
                memcmp((const uint8_t *)e->buf + (size_t)e->glyph_count * sizeof(Shaped), s, len) == 0) {
                e->last_use = ++t->clock;
                *width_px = e->width_px;
                *out_glyphs = (const Shaped *)e->buf;
                return e->glyph_count;
            }
            if (!victim || (victim->used && (!e->used || e->last_use < victim->last_use))) victim = e;
        }
    }
    if (!ensure_cps(t, len)) return 0u;
    uint32_t n = decode(t, s, len);
    bool bidi = bidi_levels(t, n);
    uint32_t run_n = itemize(t, n, own, (t->faces[own].ft->face_flags & FT_FACE_FLAG_FIXED_WIDTH) != 0);
    uint32_t total = 0u;
    for (uint32_t i = 0u; i < run_n; i++) {
        Run *r = &t->runs[i];
        total = shape_run(t, r, q4, s, len, t->offs[r->from], r->to < n ? t->offs[r->to] : len, total);
    }
    if (bidi && run_n > 1u) {
        reorder_runs(t->runs, run_n);
        uint32_t w = 0u;
        for (uint32_t ri = 0u; ri < run_n; ri++) for (uint32_t i = t->runs[ri].g0; i < t->runs[ri].g1; i++) t->visual[w++] = t->shaped[i];
        Shaped *tmp = t->shaped;
        t->shaped = t->visual;
        t->visual = tmp;
    }
    float width = 0.0f;
    for (uint32_t i = 0u; i < total; i++) width += t->shaped[i].adv;
    *width_px = width;
    *out_glyphs = t->shaped;
    if (cacheable && total <= SHAPE_MAX_GLYPHS) {
        size_t glyph_bytes = (size_t)total * sizeof(Shaped);
        void *raw = malloc(glyph_bytes + len);
        if (raw) {
            if (total > 0u) memcpy(raw, t->shaped, glyph_bytes);
            memcpy((uint8_t *)raw + glyph_bytes, s, len);
            free(victim->buf);
            *victim = (ShapeEntry){ .hash = hash, .last_use = ++t->clock, .font_key = font_key, .byte_len = len, .glyph_count = total, .width_px = width, .buf = raw, .used = true };
            *out_glyphs = (const Shaped *)raw;
        }
    }
    return total;
}
