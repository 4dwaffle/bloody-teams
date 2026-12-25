// The Windows clipboard: text, HTML, files and pictures. Kinds: 1 UTF-8 text, 2 "HTML Format" as it is,
// 3 file paths split by newlines, 4 a picture as PNG.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

uint64_t rt_ui_kit_png(const uint8_t *rgba, uint64_t len, uint64_t w, uint64_t h, uint8_t *out, uint64_t cap);
uint64_t rt_ui_kit_image_open(const uint8_t *data, uint64_t len, uint64_t edge);
void rt_ui_kit_image_info(uint64_t picture, uint32_t *out, uint64_t cap);
uint64_t rt_ui_kit_image_frame(uint64_t picture, uint64_t ix, uint8_t *out, uint64_t cap);
void rt_ui_kit_image_close(uint64_t picture);

// SetClipboardData fails without an owner, and one of the app's windows may be gone by then.
static HWND owner(void) {
    static HWND w = NULL;
    if (!w || !IsWindow(w)) w = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    return w;
}

// Another program may hold the clipboard for a moment.
static bool open_clipboard(void) {
    for (int i = 0; i < 20; i++) {
        if (OpenClipboard(owner())) return true;
        Sleep(5);
    }
    return false;
}

static uint64_t give(const void *data, uint64_t len, uint8_t *out, uint64_t cap) {
    if (len <= cap && len > 0uLL) memcpy(out, data, (size_t)len);
    return len;
}

static uint64_t give_wide(const WCHAR *w, uint8_t *out, uint64_t cap) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 1) return 0uLL;
    if ((uint64_t)n <= cap) WideCharToMultiByte(CP_UTF8, 0, w, -1, (char *)out, n, NULL, NULL);
    return (uint64_t)n - 1uLL;
}

static uint64_t give_files(HDROP drop, uint8_t *out, uint64_t cap) {
    UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, NULL, 0);
    uint64_t at = 0uLL;
    for (UINT i = 0u; i < count; i++) {
        UINT n = DragQueryFileW(drop, i, NULL, 0);
        WCHAR *w = malloc(((size_t)n + 1u) * sizeof(WCHAR));
        if (!w) return 0uLL;
        DragQueryFileW(drop, i, w, n + 1u);
        int bytes = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, NULL, 0, NULL, NULL);
        if (i > 0u) { if (at < cap) out[at] = '\n'; at++; }
        if (at + (uint64_t)bytes <= cap) WideCharToMultiByte(CP_UTF8, 0, w, (int)n, (char *)out + at, bytes, NULL, NULL);
        at += (uint64_t)bytes;
        free(w);
    }
    return at;
}

// A 24 or 32 bit bitmap as PNG. Programs that put a picture there without the PNG format use these.
static uint64_t give_dib(const BITMAPINFOHEADER *b, SIZE_T size, uint8_t *out, uint64_t cap) {
    if (size < sizeof(*b) || (b->biBitCount != 24u && b->biBitCount != 32u) || b->biWidth <= 0 || b->biHeight == 0) return 0uLL;
    if (b->biCompression != BI_RGB && b->biCompression != BI_BITFIELDS) return 0uLL;
    uint32_t w = (uint32_t)b->biWidth, h = (uint32_t)(b->biHeight < 0 ? -b->biHeight : b->biHeight);
    if (w > 16384u || h > 16384u) return 0uLL;
    size_t head = b->biSize + (b->biCompression == BI_BITFIELDS && b->biSize == sizeof(*b) ? 12u : 0u) + (size_t)b->biClrUsed * 4u;
    size_t stride = (((size_t)w * b->biBitCount + 31u) / 32u) * 4u, bpp = b->biBitCount / 8u;
    if (size < head + stride * h) return 0uLL;
    const uint8_t *px = (const uint8_t *)b + head;
    uint8_t *rgba = malloc((size_t)w * h * 4u);
    if (!rgba) return 0uLL;
    bool any_alpha = false;
    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *s = px + stride * (b->biHeight < 0 ? y : h - 1u - y);
        uint8_t *d = rgba + (size_t)y * w * 4u;
        for (uint32_t x = 0u; x < w; x++, s += bpp, d += 4) {
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = bpp == 4u ? s[3] : 255u;
            any_alpha = any_alpha || d[3] != 0u;
        }
    }
    // Most programs leave the fourth byte zero: then the picture is opaque.
    if (!any_alpha) for (size_t i = 3u; i < (size_t)w * h * 4u; i += 4u) rgba[i] = 255u;
    uint64_t n = rt_ui_kit_png(rgba, (uint64_t)w * h * 4u, w, h, out, cap);
    free(rgba);
    return n;
}

// The length of `kind` on the clipboard, 0 when it is not there; copied when it fits `cap`.
uint64_t rt_ui_kit_clip_get(uint64_t kind, uint8_t *out, uint64_t cap) {
    if (!open_clipboard()) return 0uLL;
    uint64_t n = 0uLL;
    UINT png = RegisterClipboardFormatW(L"PNG");
    UINT fmt = kind == 1uLL ? CF_UNICODETEXT : kind == 2uLL ? RegisterClipboardFormatW(L"HTML Format") : kind == 3uLL ? CF_HDROP : png;
    HANDLE h = GetClipboardData(fmt);
    if (!h && kind == 4uLL) { fmt = CF_DIBV5; h = GetClipboardData(CF_DIBV5); }
    void *p = h ? GlobalLock(h) : NULL;
    if (p) {
        SIZE_T size = GlobalSize(h);
        if (kind == 1uLL) n = give_wide(p, out, cap);
        else if (kind == 2uLL) n = give(p, strnlen(p, size), out, cap);
        else if (kind == 3uLL) n = give_files((HDROP)h, out, cap);
        else if (fmt == png) n = give(p, size, out, cap);
        else n = give_dib(p, size, out, cap);
        GlobalUnlock(h);
    }
    CloseClipboard();
    return n;
}

static bool put(UINT fmt, const void *data, size_t len, size_t extra) {
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, len + extra);
    void *p = g ? GlobalLock(g) : NULL;
    if (!p) { if (g) GlobalFree(g); return false; }
    memcpy(p, data, len);
    GlobalUnlock(g);
    if (SetClipboardData(fmt, g)) return true;
    GlobalFree(g);
    return false;
}

static bool put_wide(const uint8_t *text, uint64_t len) {
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, NULL, 0);
    WCHAR *w = calloc((size_t)n + 1u, sizeof(WCHAR));
    if (!w) return false;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, w, n);
    bool ok = put(CF_UNICODETEXT, w, ((size_t)n + 1u) * sizeof(WCHAR), 0u);
    free(w);
    return ok;
}

static bool put_files(const uint8_t *paths, uint64_t len) {
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)paths, (int)len, NULL, 0);
    size_t bytes = sizeof(DROPFILES) + ((size_t)n + 2u) * sizeof(WCHAR);
    uint8_t *b = calloc(1u, bytes);
    if (!b) return false;
    DROPFILES *d = (DROPFILES *)b;
    d->pFiles = sizeof(DROPFILES);
    d->fWide = TRUE;
    WCHAR *w = (WCHAR *)(b + sizeof(DROPFILES));
    MultiByteToWideChar(CP_UTF8, 0, (const char *)paths, (int)len, w, n);
    for (int i = 0; i < n; i++) if (w[i] == L'\n') w[i] = 0;
    bool ok = put(CF_HDROP, b, bytes, 0u);
    free(b);
    return ok;
}

static bool put_png(const uint8_t *png, uint64_t len) {
    bool ok = put(RegisterClipboardFormatW(L"PNG"), png, (size_t)len, 0u);
    uint64_t pic = rt_ui_kit_image_open(png, len, 0uLL);
    uint32_t info[4] = { 0 };
    rt_ui_kit_image_info(pic, info, 4uLL);
    size_t px = (size_t)info[0] * info[1] * 4u;
    uint8_t *rgba = pic ? malloc(px) : NULL, *dib = pic ? calloc(1u, sizeof(BITMAPV5HEADER) + px) : NULL;
    if (rgba && dib) {
        (void)rt_ui_kit_image_frame(pic, 0uLL, rgba, px);
        *(BITMAPV5HEADER *)dib = (BITMAPV5HEADER){ .bV5Size = sizeof(BITMAPV5HEADER), .bV5Width = (LONG)info[0], .bV5Height = (LONG)info[1], .bV5Planes = 1, .bV5BitCount = 32,
            .bV5Compression = BI_BITFIELDS, .bV5SizeImage = (DWORD)px, .bV5RedMask = 0x00FF0000u, .bV5GreenMask = 0x0000FF00u, .bV5BlueMask = 0x000000FFu, .bV5AlphaMask = 0xFF000000u, .bV5CSType = LCS_sRGB, .bV5Intent = LCS_GM_IMAGES };
        for (uint32_t y = 0u; y < info[1]; y++) {
            const uint8_t *s = rgba + (size_t)y * info[0] * 4u;
            uint8_t *d = dib + sizeof(BITMAPV5HEADER) + (size_t)(info[1] - 1u - y) * info[0] * 4u;
            for (uint32_t x = 0u; x < info[0]; x++, s += 4, d += 4) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3]; }
        }
        ok = put(CF_DIBV5, dib, sizeof(BITMAPV5HEADER) + px, 0u) && ok;
    }
    free(rgba);
    free(dib);
    rt_ui_kit_image_close(pic);
    return ok;
}

// Replaces the clipboard with what is not empty: text, "HTML Format", files and a PNG.
uint64_t rt_ui_kit_clip_set(const uint8_t *text, uint64_t text_len, const uint8_t *html, uint64_t html_len,
                            const uint8_t *files, uint64_t files_len, const uint8_t *png, uint64_t png_len) {
    if (text_len > 0x7fffffffuLL || html_len > 0x7fffffffuLL || files_len > 0x7fffffffuLL || !open_clipboard()) return 0uLL;
    bool ok = EmptyClipboard() != 0;
    if (ok && text_len) ok = put_wide(text, text_len) && ok;
    if (ok && html_len) ok = put(RegisterClipboardFormatW(L"HTML Format"), html, (size_t)html_len, 1u) && ok;
    if (ok && files_len) ok = put_files(files, files_len) && ok;
    if (ok && png_len) ok = put_png(png, png_len) && ok;
    CloseClipboard();
    return ok ? 1uLL : 0uLL;
}
