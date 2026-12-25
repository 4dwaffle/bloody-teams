#include "common.h"

namespace {

// The options WebView2 reads when it starts the browser.
struct Options final : ICoreWebView2EnvironmentOptions {
    LONG refs = 1;
    Text arguments;
    bool os_sso = false;

    static HRESULT copy(const wchar_t *from, LPWSTR *out) {
        size_t bytes = (wcslen(from) + 1) * sizeof(wchar_t);
        *out = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
        if (!*out) return E_OUTOFMEMORY;
        memcpy(*out, from, bytes);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override {
        *out = nullptr;
        if (!IsEqualIID(id, __uuidof(IUnknown)) && !IsEqualIID(id, ICoreWebView2EnvironmentOptions::iid)) return E_NOINTERFACE;
        *out = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
    ULONG STDMETHODCALLTYPE Release() override { LONG left = InterlockedDecrement(&refs); if (!left) delete this; return static_cast<ULONG>(left); }

    HRESULT STDMETHODCALLTYPE AdditionalBrowserArguments(LPWSTR *out) override { return copy(arguments.c(), out); }
    HRESULT STDMETHODCALLTYPE SetAdditionalBrowserArguments(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Language(LPWSTR *out) override { return copy(L"", out); }
    HRESULT STDMETHODCALLTYPE SetLanguage(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE TargetCompatibleBrowserVersion(LPWSTR *out) override { return copy(CORE_WEBVIEW_TARGET_PRODUCT_VERSION, out); }
    HRESULT STDMETHODCALLTYPE SetTargetCompatibleBrowserVersion(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE AllowSingleSignOnUsingOSPrimaryAccount(BOOL *out) override { *out = os_sso; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetAllowSingleSignOnUsingOSPrimaryAccount(BOOL) override { return E_NOTIMPL; }
};

using CreateEnvironment = HRESULT(STDAPICALLTYPE *)(PCWSTR browser, PCWSTR folder, ICoreWebView2EnvironmentOptions *options, IUnknown *done);

}  // namespace

// "The parameter is incorrect. (0x80070057)"
void describe(HRESULT code, Text &out) {
    wchar_t text[512] = {};
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, static_cast<DWORD>(code), 0, text, 480, nullptr);
    while (n && (text[n - 1] == L'\r' || text[n - 1] == L'\n' || text[n - 1] == L' ')) n--;
    static const wchar_t digits[] = L"0123456789ABCDEF";
    if (n) text[n++] = L' ';
    text[n++] = L'(';
    text[n++] = L'0';
    text[n++] = L'x';
    for (int shift = 28; shift >= 0; shift -= 4) text[n++] = digits[(static_cast<uint32_t>(code) >> shift) & 15];
    text[n++] = L')';
    out.set(text, n);
}

// `loader` is the full path of WebView2Loader.dll; empty means the one beside the program. It is never
// searched for anywhere else.
HRESULT create_environment(const Text &loader, const Text &folder, const Text &arguments, bool os_sso, IUnknown *done) {
    static HMODULE module;
    if (!module) {
        module = loader.empty() ? LoadLibraryExW(L"WebView2Loader.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR)
                                : LoadLibraryExW(loader.c(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return HRESULT_FROM_WIN32(GetLastError());
    }
    auto create = reinterpret_cast<CreateEnvironment>(reinterpret_cast<void *>(GetProcAddress(module, "CreateCoreWebView2EnvironmentWithOptions")));
    if (!create) return HRESULT_FROM_WIN32(GetLastError());
    Com<Options> options;
    options.p = new Options();
    options->arguments = arguments;
    options->os_sso = os_sso;
    return create(nullptr, folder.c(), options.p, done);
}

void fit(HWND window, ICoreWebView2Controller *controller) {
    RECT bounds;
    if (GetClientRect(window, &bounds)) controller->SetBounds(bounds);
}

HRESULT set_background(ICoreWebView2Controller *controller, uint32_t rgb) {
    Com<ICoreWebView2Controller2> newer;
    HRESULT hr = controller->QueryInterface(ICoreWebView2Controller2::iid, newer.out());
    if (FAILED(hr)) return hr;
    return newer->SetDefaultBackgroundColor({255, static_cast<BYTE>(rgb >> 16), static_cast<BYTE>(rgb >> 8), static_cast<BYTE>(rgb)});
}

HRESULT hide_status_bar(ICoreWebView2 *webview) {
    Com<ICoreWebView2Settings> settings;
    HRESULT hr = webview->Settings(settings.out());
    return FAILED(hr) ? hr : settings->SetIsStatusBarEnabled(FALSE);
}

// A page must not start the installed Teams (`msteams:`) or any other program.
HRESULT block_app_launch(ICoreWebView2 *webview) {
    Com<ICoreWebView2_18> newer;
    webview->QueryInterface(ICoreWebView2_18::iid, newer.out());
    if (!newer) return S_OK;
    INT64 token = 0;
    return newer->add_LaunchingExternalUriScheme(on_event([](IUnknown *, IUnknown *raw) {
        if (raw) static_cast<ICoreWebView2LaunchingExternalUriSchemeEventArgs *>(raw)->SetCancel(TRUE);
    }).p, &token);
}
