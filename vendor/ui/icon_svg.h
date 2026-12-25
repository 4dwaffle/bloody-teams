// SVG icons drawn as glyphs (bloody-teams patch, see vendor/PATCH.md). Included by one C file of each host.
// Icons are registered once per process by name. Paths are flattened at registration and rasterized to
// 8-bit coverage at the exact device size, so an icon is sharp at every scale and takes any ink.
// Supported: path, circle, rect, viewBox, fill none, fill-rule evenodd, stroke, stroke-width and round
// caps and joins. Gradients and colors are ignored: an icon has one ink.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef SRWLOCK IconLock;
#define ICON_LOCK_INIT       SRWLOCK_INIT
#define icon_lock_read(l)    AcquireSRWLockShared(l)
#define icon_unlock_read(l)  ReleaseSRWLockShared(l)
#define icon_lock_write(l)   AcquireSRWLockExclusive(l)
#define icon_unlock_write(l) ReleaseSRWLockExclusive(l)
#else
#include <pthread.h>
typedef pthread_rwlock_t IconLock;
#define ICON_LOCK_INIT       PTHREAD_RWLOCK_INITIALIZER
#define icon_lock_read(l)    pthread_rwlock_rdlock(l)
#define icon_unlock_read(l)  pthread_rwlock_unlock(l)
#define icon_lock_write(l)   pthread_rwlock_wrlock(l)
#define icon_unlock_write(l) pthread_rwlock_unlock(l)
#endif

#define ICON_CAP      1024u
#define ICON_NAME_CAP 64u
#define SUBROWS       8

typedef struct IconPt { float x, y; } IconPt;
typedef struct IconShape {
    IconPt   *pts;      // every contour, one after another
    uint32_t  pt_n, pt_cap;
    uint32_t *ends;     // one past the last point of each contour
    uint32_t  end_n, end_cap;
    bool      fill, evenodd;
    float     stroke;   // full width, 0 for none
} IconShape;
typedef struct Icon {
    char       name[ICON_NAME_CAP];
    uint32_t   name_len;
    float      vx, vy, vw, vh;
    IconShape *shapes;
    uint32_t   shape_n;
} Icon;

static IconLock g_icon_mu = ICON_LOCK_INIT;
static Icon     g_icons[ICON_CAP];
static uint32_t g_icon_n = 0u;

static bool put_pt(IconShape *s, float x, float y) {
    if (!isfinite(x) || !isfinite(y)) return false;
    if (s->pt_n == s->pt_cap) {
        uint32_t cap = s->pt_cap ? s->pt_cap * 2u : 64u;
        IconPt *p = realloc(s->pts, (size_t)cap * sizeof(IconPt));
        if (!p) return false;
        s->pts = p;
        s->pt_cap = cap;
    }
    s->pts[s->pt_n++] = (IconPt){ x, y };
    return true;
}

static bool end_contour(IconShape *s) {
    uint32_t from = s->end_n ? s->ends[s->end_n - 1u] : 0u;
    if (s->pt_n == from) return true;
    if (s->end_n == s->end_cap) {
        uint32_t cap = s->end_cap ? s->end_cap * 2u : 8u;
        uint32_t *p = realloc(s->ends, (size_t)cap * sizeof(uint32_t));
        if (!p) return false;
        s->ends = p;
        s->end_cap = cap;
    }
    s->ends[s->end_n++] = s->pt_n;
    return true;
}

static void put_cubic(IconShape *s, IconPt a, IconPt b, IconPt c, IconPt d) {
    for (int i = 1; i <= 12; i++) {
        float t = (float)i / 12.0f, u = 1.0f - t;
        float k0 = u * u * u, k1 = 3.0f * u * u * t, k2 = 3.0f * u * t * t, k3 = t * t * t;
        (void)put_pt(s, k0 * a.x + k1 * b.x + k2 * c.x + k3 * d.x, k0 * a.y + k1 * b.y + k2 * c.y + k3 * d.y);
    }
}

static void put_arc(IconShape *s, IconPt a, float rx, float ry, float deg, bool large, bool sweep, IconPt b) {
    rx = fabsf(rx);
    ry = fabsf(ry);
    if (rx < 1e-6f || ry < 1e-6f) { (void)put_pt(s, b.x, b.y); return; }
    float phi = deg * 3.14159265f / 180.0f, cp = cosf(phi), sp = sinf(phi);
    float dx = (a.x - b.x) * 0.5f, dy = (a.y - b.y) * 0.5f;
    float x1 = cp * dx + sp * dy, y1 = -sp * dx + cp * dy;
    float l = x1 * x1 / (rx * rx) + y1 * y1 / (ry * ry);
    if (l > 1.0f) { rx *= sqrtf(l); ry *= sqrtf(l); }
    float den = rx * rx * y1 * y1 + ry * ry * x1 * x1;
    float num = rx * rx * ry * ry - den;
    float k = den > 0.0f ? sqrtf(fmaxf(num, 0.0f) / den) : 0.0f;
    if (large == sweep) k = -k;
    float cx1 = k * rx * y1 / ry, cy1 = -k * ry * x1 / rx;
    float cx = cp * cx1 - sp * cy1 + (a.x + b.x) * 0.5f, cy = sp * cx1 + cp * cy1 + (a.y + b.y) * 0.5f;
    float t0 = atan2f((y1 - cy1) / ry, (x1 - cx1) / rx);
    float dt = atan2f((-y1 - cy1) / ry, (-x1 - cx1) / rx) - t0;
    if (sweep && dt < 0.0f) dt += 6.2831853f;
    if (!sweep && dt > 0.0f) dt -= 6.2831853f;
    int steps = 4 + (int)(fabsf(dt) * 10.0f);
    for (int i = 1; i <= steps; i++) {
        float t = t0 + dt * (float)i / (float)steps;
        float ex = rx * cosf(t), ey = ry * sinf(t);
        (void)put_pt(s, cp * ex - sp * ey + cx, sp * ex + cp * ey + cy);
    }
}

typedef struct Scan { const char *p, *end; } Scan;

static void skip_sep(Scan *s) {
    while (s->p < s->end && (*s->p == ' ' || *s->p == ',' || *s->p == '\n' || *s->p == '\t' || *s->p == '\r')) s->p++;
}

static bool scan_num(Scan *s, float *out) {
    skip_sep(s);
    const char *p = s->p;
    double sign = 1.0, v = 0.0, frac = 0.1;
    bool any = false;
    if (p < s->end && (*p == '-' || *p == '+')) { if (*p == '-') sign = -1.0; p++; }
    while (p < s->end && *p >= '0' && *p <= '9') { v = v * 10.0 + (*p++ - '0'); any = true; }
    if (p < s->end && *p == '.') {
        p++;
        while (p < s->end && *p >= '0' && *p <= '9') { v += frac * (*p++ - '0'); frac *= 0.1; any = true; }
    }
    if (!any) return false;
    if (p < s->end && (*p == 'e' || *p == 'E')) {
        const char *q = p + 1;
        int es = 1, e = 0;
        if (q < s->end && (*q == '-' || *q == '+')) { if (*q == '-') es = -1; q++; }
        if (q < s->end && *q >= '0' && *q <= '9') {
            while (q < s->end && *q >= '0' && *q <= '9' && e < 100) e = e * 10 + (*q++ - '0');
            v *= pow(10.0, es * e);
            p = q;
        }
    }
    s->p = p;
    *out = (float)(sign * v);
    return true;
}

// Arc flags may run into the next number: "a9 9 0 1018 0".
static bool scan_flag(Scan *s, bool *out) {
    skip_sep(s);
    if (s->p >= s->end || (*s->p != '0' && *s->p != '1')) return false;
    *out = *s->p++ == '1';
    return true;
}

static void parse_path(IconShape *sh, const char *d, size_t n) {
    Scan s = { d, d + n };
    IconPt cur = { 0, 0 }, start = { 0, 0 }, ctrl = { 0, 0 };
    char cmd = 0, prev = 0;
    for (;;) {
        skip_sep(&s);
        if (s.p >= s.end) break;
        if ((*s.p >= 'a' && *s.p <= 'z') || (*s.p >= 'A' && *s.p <= 'Z')) cmd = *s.p++;
        else if (cmd == 0) return;
        bool rel = cmd >= 'a';
        char up = rel ? (char)(cmd - 32) : cmd;
        IconPt o = rel ? cur : (IconPt){ 0, 0 };
        float v[6];
        switch (up) {
            case 'M':
                if (!scan_num(&s, &v[0]) || !scan_num(&s, &v[1])) return;
                (void)end_contour(sh);
                cur = (IconPt){ o.x + v[0], o.y + v[1] };
                start = cur;
                (void)put_pt(sh, cur.x, cur.y);
                cmd = rel ? 'l' : 'L';
                break;
            case 'L':
                if (!scan_num(&s, &v[0]) || !scan_num(&s, &v[1])) return;
                cur = (IconPt){ o.x + v[0], o.y + v[1] };
                (void)put_pt(sh, cur.x, cur.y);
                break;
            case 'H':
                if (!scan_num(&s, &v[0])) return;
                cur.x = o.x + v[0];
                (void)put_pt(sh, cur.x, cur.y);
                break;
            case 'V':
                if (!scan_num(&s, &v[0])) return;
                cur.y = o.y + v[0];
                (void)put_pt(sh, cur.x, cur.y);
                break;
            case 'C': case 'S': {
                IconPt c1;
                if (up == 'C') {
                    if (!scan_num(&s, &v[0]) || !scan_num(&s, &v[1])) return;
                    c1 = (IconPt){ o.x + v[0], o.y + v[1] };
                } else {
                    c1 = (prev == 'C' || prev == 'S') ? (IconPt){ 2 * cur.x - ctrl.x, 2 * cur.y - ctrl.y } : cur;
                }
                for (int at = 0; at < 4; at++) if (!scan_num(&s, &v[at])) return;
                IconPt c2 = { o.x + v[0], o.y + v[1] }, to = { o.x + v[2], o.y + v[3] };
                put_cubic(sh, cur, c1, c2, to);
                ctrl = c2;
                cur = to;
                break;
            }
            case 'Q': case 'T': {
                IconPt c;
                if (up == 'Q') {
                    if (!scan_num(&s, &v[0]) || !scan_num(&s, &v[1])) return;
                    c = (IconPt){ o.x + v[0], o.y + v[1] };
                } else {
                    c = (prev == 'Q' || prev == 'T') ? (IconPt){ 2 * cur.x - ctrl.x, 2 * cur.y - ctrl.y } : cur;
                }
                if (!scan_num(&s, &v[0]) || !scan_num(&s, &v[1])) return;
                IconPt to = { o.x + v[0], o.y + v[1] };
                IconPt a = { cur.x + (c.x - cur.x) * 2.0f / 3.0f, cur.y + (c.y - cur.y) * 2.0f / 3.0f };
                IconPt b = { to.x + (c.x - to.x) * 2.0f / 3.0f, to.y + (c.y - to.y) * 2.0f / 3.0f };
                put_cubic(sh, cur, a, b, to);
                ctrl = c;
                cur = to;
                break;
            }
            case 'A': {
                bool large = false, sweep = false;
                if (!scan_num(&s, &v[0]) || !scan_num(&s, &v[1]) || !scan_num(&s, &v[2])) return;
                if (!scan_flag(&s, &large) || !scan_flag(&s, &sweep)) return;
                if (!scan_num(&s, &v[3]) || !scan_num(&s, &v[4])) return;
                IconPt to = { o.x + v[3], o.y + v[4] };
                put_arc(sh, cur, v[0], v[1], v[2], large, sweep, to);
                cur = to;
                break;
            }
            case 'Z':
                (void)put_pt(sh, start.x, start.y);
                (void)end_contour(sh);
                cur = start;
                break;
            default: return;
        }
        prev = up;
    }
    (void)end_contour(sh);
}

// The value of attribute `key` in the tag [p, end), or NULL.
static const char *attr(const char *p, const char *end, const char *key, size_t *len) {
    size_t kl = strlen(key);
    for (const char *q = p + 1; q + kl + 2 < end; q++) {
        if ((q[-1] == ' ' || q[-1] == '\n' || q[-1] == '\t') && memcmp(q, key, kl) == 0 && q[kl] == '=' && q[kl + 1] == '"') {
            const char *v = q + kl + 2, *e = memchr(v, '"', (size_t)(end - v));
            if (!e) return NULL;
            *len = (size_t)(e - v);
            return v;
        }
    }
    return NULL;
}

static float attr_num(const char *p, const char *end, const char *key, float fallback) {
    size_t n = 0u;
    const char *v = attr(p, end, key, &n);
    if (!v) return fallback;
    Scan s = { v, v + n };
    float out = fallback;
    return scan_num(&s, &out) ? out : fallback;
}

static void free_icon(Icon *ic) {
    for (uint32_t i = 0u; i < ic->shape_n; i++) {
        free(ic->shapes[i].pts);
        free(ic->shapes[i].ends);
    }
    free(ic->shapes);
    memset(ic, 0, sizeof(*ic));
}

static bool is_none(const char *v, size_t n) { return v && n == 4u && memcmp(v, "none", 4u) == 0; }

static bool is_tag(const char *tag, const char *gt, const char *name) {
    size_t n = strlen(name);
    return (size_t)(gt - tag) > n && memcmp(tag, name, n) == 0 && (tag[n] == ' ' || tag[n] == '\n');
}

static bool parse_icon(Icon *ic, const char *svg, size_t n) {
    const char *end = svg + n;
    bool root_fill = true, root_stroke = false, seen = false;
    float root_width = 1.0f;
    for (const char *p = svg; p < end;) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt) break;
        const char *gt = memchr(lt, '>', (size_t)(end - lt));
        if (!gt) break;
        const char *tag = lt + 1;
        p = gt + 1;
        size_t len = 0u;
        if (is_tag(tag, gt, "svg")) {
            const char *v = attr(tag, gt, "viewBox", &len);
            if (v) {
                Scan s = { v, v + len };
                if (!scan_num(&s, &ic->vx) || !scan_num(&s, &ic->vy) || !scan_num(&s, &ic->vw) || !scan_num(&s, &ic->vh)) return false;
            } else {
                ic->vw = attr_num(tag, gt, "width", 0.0f);
                ic->vh = attr_num(tag, gt, "height", 0.0f);
            }
            v = attr(tag, gt, "fill", &len);
            root_fill = !is_none(v, len);
            v = attr(tag, gt, "stroke", &len);
            root_stroke = v && !is_none(v, len);
            root_width = attr_num(tag, gt, "stroke-width", 1.0f);
            seen = true;
            continue;
        }
        bool path = is_tag(tag, gt, "path"), circle = is_tag(tag, gt, "circle"), rect = is_tag(tag, gt, "rect");
        if (!path && !circle && !rect) continue;
        IconShape sh;
        memset(&sh, 0, sizeof(sh));
        const char *v = attr(tag, gt, "fill", &len);
        sh.fill = v ? !is_none(v, len) : root_fill;
        v = attr(tag, gt, "stroke", &len);
        bool stroked = v ? !is_none(v, len) : root_stroke;
        sh.stroke = stroked ? attr_num(tag, gt, "stroke-width", root_width) : 0.0f;
        v = attr(tag, gt, "fill-rule", &len);
        sh.evenodd = v && len == 7u && memcmp(v, "evenodd", 7u) == 0;
        if (path) {
            v = attr(tag, gt, "d", &len);
            if (v) parse_path(&sh, v, len);
        } else if (circle) {
            float cx = attr_num(tag, gt, "cx", 0.0f), cy = attr_num(tag, gt, "cy", 0.0f), r = attr_num(tag, gt, "r", 0.0f);
            for (int i = 0; i <= 64; i++) {
                float t = 6.2831853f * (float)i / 64.0f;
                (void)put_pt(&sh, cx + r * cosf(t), cy + r * sinf(t));
            }
            (void)end_contour(&sh);
        } else {
            float x = attr_num(tag, gt, "x", 0.0f), y = attr_num(tag, gt, "y", 0.0f);
            float w = attr_num(tag, gt, "width", 0.0f), h = attr_num(tag, gt, "height", 0.0f);
            float r = fminf(attr_num(tag, gt, "rx", 0.0f), fminf(w, h) * 0.5f);
            for (int c = 0; c < 4; c++) {
                float ox = (c == 0 || c == 3) ? x + w - r : x + r, oy = c < 2 ? y + h - r : y + r;
                for (int i = 0; i <= 8; i++) {
                    float t = 1.5707963f * ((float)c + (float)i / 8.0f);
                    (void)put_pt(&sh, ox + r * cosf(t), oy + r * sinf(t));
                }
            }
            if (sh.pt_n) (void)put_pt(&sh, sh.pts[0].x, sh.pts[0].y);
            (void)end_contour(&sh);
        }
        IconShape *grown = sh.end_n ? realloc(ic->shapes, (size_t)(ic->shape_n + 1u) * sizeof(IconShape)) : NULL;
        if (!grown) { free(sh.pts); free(sh.ends); continue; }
        ic->shapes = grown;
        ic->shapes[ic->shape_n++] = sh;
    }
    return seen && ic->shape_n > 0u && ic->vw > 0.0f && ic->vh > 0.0f;
}

static int32_t find_locked(const uint8_t *name, uint64_t len) {
    for (uint32_t i = 0u; i < g_icon_n; i++) {
        if (g_icons[i].name_len == len && memcmp(g_icons[i].name, name, (size_t)len) == 0) return (int32_t)i;
    }
    return -1;
}

int32_t ui_icon_find(const uint8_t *name, uint64_t len) {
    if (!name || len == 0uLL || len >= ICON_NAME_CAP) return -1;
    icon_lock_read(&g_icon_mu);
    int32_t ix = find_locked(name, len);
    icon_unlock_read(&g_icon_mu);
    return ix;
}

// The first registration of a name wins: glyph atlases may already hold it.
uint64_t blood_ui_register_icon(const uint8_t *name, uint64_t name_len, const uint8_t *svg, uint64_t svg_len) {
    if (!name || name_len == 0uLL || name_len >= ICON_NAME_CAP || !svg || svg_len == 0uLL || svg_len > 0x100000uLL) return 0uLL;
    Icon ic;
    memset(&ic, 0, sizeof(ic));
    if (!parse_icon(&ic, (const char *)svg, (size_t)svg_len)) { free_icon(&ic); return 0uLL; }
    memcpy(ic.name, name, (size_t)name_len);
    ic.name_len = (uint32_t)name_len;
    icon_lock_write(&g_icon_mu);
    bool known = find_locked(name, name_len) >= 0;
    bool stored = !known && g_icon_n < ICON_CAP;
    if (stored) g_icons[g_icon_n++] = ic;
    icon_unlock_write(&g_icon_mu);
    if (!stored) free_icon(&ic);
    return known || stored ? 1uLL : 0uLL;
}

static void cover_span(float *row, uint32_t px, float x0, float x1) {
    if (x0 < 0.0f) x0 = 0.0f;
    if (x1 > (float)px) x1 = (float)px;
    if (!(x1 > x0)) return;
    uint32_t a = (uint32_t)x0, b = (uint32_t)x1;
    if (a == b) { row[a] += x1 - x0; return; }
    row[a] += (float)(a + 1u) - x0;
    for (uint32_t i = a + 1u; i < b && i < px; i++) row[i] += 1.0f;
    if (b < px) row[b] += x1 - (float)b;
}

typedef struct Cross { float x; int dir; } Cross;

static int cmp_cross(const void *a, const void *b) {
    float x = ((const Cross *)a)->x, y = ((const Cross *)b)->x;
    return (x > y) - (x < y);
}

static float seg_dist(float px, float py, IconPt a, IconPt b) {
    float dx = b.x - a.x, dy = b.y - a.y, l = dx * dx + dy * dy;
    float t = l > 0.0f ? ((px - a.x) * dx + (py - a.y) * dy) / l : 0.0f;
    t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    return hypotf(px - a.x - t * dx, py - a.y - t * dy);
}

static void fill_row(const IconShape *sh, const IconPt *pts, Cross *cr, float *row, uint32_t y, uint32_t px) {
    for (int sub = 0; sub < SUBROWS; sub++) {
        float sy = (float)y + ((float)sub + 0.5f) / (float)SUBROWS;
        uint32_t cn = 0u, from = 0u;
        for (uint32_t c = 0u; c < sh->end_n; c++) {
            uint32_t to = sh->ends[c];
            for (uint32_t i = from; i < to; i++) {
                IconPt a = pts[i], b = pts[i + 1u < to ? i + 1u : from];
                if ((a.y <= sy) == (b.y <= sy)) continue;
                cr[cn++] = (Cross){ a.x + (sy - a.y) * (b.x - a.x) / (b.y - a.y), b.y > a.y ? 1 : -1 };
            }
            from = to;
        }
        qsort(cr, cn, sizeof(Cross), cmp_cross);
        int wind = 0;
        for (uint32_t i = 0u; i + 1u < cn; i++) {
            wind += sh->evenodd ? 1 : cr[i].dir;
            bool in = sh->evenodd ? (wind & 1) != 0 : wind != 0;
            if (in) cover_span(row, px, cr[i].x, cr[i + 1u].x);
        }
    }
}

static float stroke_cover(const IconShape *sh, const IconPt *pts, float hw, float x, float y) {
    float best = 1e9f;
    uint32_t from = 0u;
    for (uint32_t c = 0u; c < sh->end_n; c++) {
        uint32_t to = sh->ends[c];
        for (uint32_t i = from; i + 1u < to; i++) {
            float d = seg_dist(x, y, pts[i], pts[i + 1u]);
            if (d < best) best = d;
        }
        from = to;
    }
    return fminf(fmaxf(hw - best + 0.5f, 0.0f), 1.0f);
}

// Writes px * px coverage bytes of icon `ix`, fitted and centered in the square.
bool ui_icon_raster(uint32_t ix, uint32_t px, uint8_t *out) {
    if (px == 0u || !out) return false;
    float *cov = calloc((size_t)px * px, sizeof(float));
    if (!cov) return false;
    icon_lock_read(&g_icon_mu);
    bool ok = ix < g_icon_n;
    const Icon *ic = ok ? &g_icons[ix] : NULL;
    for (uint32_t si = 0u; ok && si < ic->shape_n; si++) {
        float k = (float)px / fmaxf(ic->vw, ic->vh);
        float ox = ((float)px - ic->vw * k) * 0.5f - ic->vx * k, oy = ((float)px - ic->vh * k) * 0.5f - ic->vy * k;
        const IconShape *sh = &ic->shapes[si];
        IconPt *pts = malloc((size_t)sh->pt_n * sizeof(IconPt));
        Cross *cr = malloc((size_t)(sh->pt_n + 1u) * sizeof(Cross));
        float *row = calloc((size_t)px + 1u, sizeof(float));
        ok = pts && cr && row;
        for (uint32_t i = 0u; ok && i < sh->pt_n; i++) pts[i] = (IconPt){ sh->pts[i].x * k + ox, sh->pts[i].y * k + oy };
        for (uint32_t y = 0u; ok && y < px; y++) {
            memset(row, 0, ((size_t)px + 1u) * sizeof(float));
            if (sh->fill) fill_row(sh, pts, cr, row, y, px);
            for (uint32_t x = 0u; x < px; x++) {
                float a = row[x] / (float)SUBROWS;
                if (sh->stroke > 0.0f) a = fmaxf(a, stroke_cover(sh, pts, sh->stroke * k * 0.5f, (float)x + 0.5f, (float)y + 0.5f));
                float *dst = &cov[(size_t)y * px + x];
                *dst = 1.0f - (1.0f - *dst) * (1.0f - fminf(a, 1.0f));
            }
        }
        free(pts);
        free(cr);
        free(row);
    }
    icon_unlock_read(&g_icon_mu);
    for (size_t i = 0u; ok && i < (size_t)px * px; i++) out[i] = (uint8_t)lrintf(cov[i] * 255.0f);
    free(cov);
    return ok;
}
