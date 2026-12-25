// What the sign-in host (`host.cpp`) and the embedded views (`embed.cpp`) share.
// No C++ standard library: the clang on some machines is older than the one its headers ask for.
#pragma once
#include "webview2_min.h"
#include <objbase.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ---- COM ----

template <class T> struct Com {
    T *p = nullptr;
    Com() = default;
    Com(const Com &other) : p(other.p) { if (p) p->AddRef(); }
    Com(Com &&other) : p(other.p) { other.p = nullptr; }
    ~Com() { reset(); }
    Com &operator=(const Com &other) { if (other.p) other.p->AddRef(); T *old = p; p = other.p; if (old) old->Release(); return *this; }
    void reset() { T *old = p; p = nullptr; if (old) old->Release(); }
    T *operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
    void **out() { reset(); return reinterpret_cast<void **>(&p); }
    static Com borrow(void *raw) { Com c; c.p = static_cast<T *>(raw); if (c.p) c.p->AddRef(); return c; }
    template <class U> Com<U> as() const { Com<U> c; if (p) p->QueryInterface(U::iid, c.out()); return c; }
};

// What every WebView2 handler looks like: one method after those of IUnknown.
template <class A, class B> struct DECLSPEC_NOVTABLE Invocable : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(A a, B b) = 0;
};

// A handler that runs `f`. WebView2 asks a handler only for its own interface, whose methods are these,
// so any id gets this object. No virtual destructor: it would take a place in the method table.
template <class A, class B, class F> struct Handler final : Invocable<A, B> {
    LONG refs = 1;
    F f;
    explicit Handler(F &&body) : f(static_cast<F &&>(body)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **out) override { *out = this; AddRef(); return S_OK; }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
    ULONG STDMETHODCALLTYPE Release() override { LONG left = InterlockedDecrement(&refs); if (!left) delete this; return static_cast<ULONG>(left); }
    HRESULT STDMETHODCALLTYPE Invoke(A a, B b) override { f(a, b); return S_OK; }
};

// ---- text ----

struct Text {  // UTF-16, NUL-terminated
    wchar_t *p = nullptr;
    Text() = default;
    Text(const Text &o) { set(o.p, o.p ? wcslen(o.p) : 0); }
    Text(Text &&o) : p(o.p) { o.p = nullptr; }
    Text &operator=(const Text &o) { if (this != &o) set(o.p, o.p ? wcslen(o.p) : 0); return *this; }
    ~Text() { free(p); }
    void set(const wchar_t *from, size_t len) {
        free(p);
        p = static_cast<wchar_t *>(calloc(len + 1, sizeof(wchar_t)));
        if (p && len) memcpy(p, from, len * sizeof(wchar_t));
    }
    void utf8(const uint8_t *from, size_t len) {
        int n = len ? MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char *>(from), static_cast<int>(len), nullptr, 0) : 0;
        free(p);
        p = static_cast<wchar_t *>(calloc(static_cast<size_t>(n) + 1, sizeof(wchar_t)));
        if (p && n) MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char *>(from), static_cast<int>(len), p, n);
    }
    const wchar_t *c() const { return p ? p : L""; }
    bool empty() const { return !p || !*p; }
};

// Text that WebView2 allocated.
struct Taken {
    LPWSTR p = nullptr;
    ~Taken() { CoTaskMemFree(p); }
    const wchar_t *c() const { return p ? p : L""; }
};

struct Bytes {  // UTF-8
    uint8_t *p = nullptr;
    size_t len = 0;
    void take(const wchar_t *from) {
        int n = from ? WideCharToMultiByte(CP_UTF8, 0, from, -1, nullptr, 0, nullptr, nullptr) : 0;
        if (n <= 1) return;
        p = static_cast<uint8_t *>(malloc(static_cast<size_t>(n)));
        if (!p) return;
        WideCharToMultiByte(CP_UTF8, 0, from, -1, reinterpret_cast<char *>(p), n, nullptr, nullptr);
        len = static_cast<size_t>(n) - 1;
    }
};

// ---- events for Blood ----

enum EventKind : uint32_t {
    EV_READY = 1, EV_FAILED, EV_SOURCE, EV_LOADED, EV_PROCESS_GONE, EV_ANSWER, EV_PROTOCOL, EV_DIALOG_MESSAGE, EV_DIALOG_CLOSED, EV_NEW_WINDOW,
};

struct Event {
    Event *next;
    uint32_t kind;
    uint64_t target, number;
    Bytes a, b;
};

struct EventQueue {
    SRWLOCK lock = SRWLOCK_INIT;
    Event *first = nullptr, *last = nullptr;

    void push(uint32_t kind, uint64_t target = 0, uint64_t number = 0, const wchar_t *a = nullptr, const wchar_t *b = nullptr) {
        Event *e = static_cast<Event *>(calloc(1, sizeof *e));
        if (!e) return;
        e->kind = kind;
        e->target = target;
        e->number = number;
        e->a.take(a);
        e->b.take(b);
        AcquireSRWLockExclusive(&lock);
        if (last) last->next = e; else first = e;
        last = e;
        ReleaseSRWLockExclusive(&lock);
    }

    // Fills { kind, target, number, bytes of a, bytes of b, token }. The token goes to `rt_webview_take`.
    int32_t pop(uint64_t *info, size_t len) {
        AcquireSRWLockExclusive(&lock);
        Event *e = first;
        if (e) { first = e->next; if (!first) last = nullptr; }
        ReleaseSRWLockExclusive(&lock);
        if (!e) return 0;
        uint64_t all[6] = {e->kind, e->target, e->number, e->a.len, e->b.len, reinterpret_cast<uint64_t>(e)};
        for (size_t i = 0; i < len && i < 6; i++) info[i] = all[i];
        return 1;
    }
};

// ---- WebView2 ----

void describe(HRESULT code, Text &out);
HRESULT create_environment(const Text &loader, const Text &folder, const Text &arguments, bool os_sso, IUnknown *done);
void fit(HWND window, ICoreWebView2Controller *controller);
HRESULT set_background(ICoreWebView2Controller *controller, uint32_t rgb);
HRESULT hide_status_bar(ICoreWebView2 *webview);
HRESULT block_app_launch(ICoreWebView2 *webview);

template <class A, class B, class F> Com<IUnknown> handler(F &&f) {
    Com<IUnknown> c;
    c.p = new Handler<A, B, F>(static_cast<F &&>(f));
    return c;
}
template <class F> Com<IUnknown> on_event(F &&f) { return handler<IUnknown *, IUnknown *>(static_cast<F &&>(f)); }
template <class F> Com<IUnknown> on_done(F &&f) { return handler<HRESULT, IUnknown *>(static_cast<F &&>(f)); }
template <class F> Com<IUnknown> on_text(F &&f) { return handler<HRESULT, LPCWSTR>(static_cast<F &&>(f)); }
