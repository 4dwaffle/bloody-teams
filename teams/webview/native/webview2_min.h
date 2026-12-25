// The part of the WebView2 SDK that `webview.cpp` uses: interface ids, method order and constants.
// Written by a script from the bindings of the Rust crate `webview2-com-sys` 0.39.1 (MIT), because the C++ SDK is not on this machine. Interfaces are COM: never reorder a method.
// Interface parameters are `void *` here.
#pragma once
#include <windows.h>
#include <unknwn.h>

#define CORE_WEBVIEW_TARGET_PRODUCT_VERSION L"145.0.3800.47"

struct COREWEBVIEW2_COLOR { BYTE A, R, G, B; };

constexpr int COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN = 0;
constexpr int COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW = 1;
constexpr int COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_NORMAL = 0;
constexpr int COREWEBVIEW2_PERMISSION_KIND_CAMERA = 2;
constexpr int COREWEBVIEW2_PERMISSION_KIND_MICROPHONE = 1;
constexpr int COREWEBVIEW2_PERMISSION_STATE_ALLOW = 1;
constexpr int COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED = 0;
constexpr int COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED = 1;
constexpr int COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE = 2;
constexpr int COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT = 1;
constexpr int COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL = -1;

struct DECLSPEC_NOVTABLE ICoreWebView2EnvironmentOptions : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE AdditionalBrowserArguments(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetAdditionalBrowserArguments(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE Language(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetLanguage(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE TargetCompatibleBrowserVersion(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetTargetCompatibleBrowserVersion(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE AllowSingleSignOnUsingOSPrimaryAccount(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetAllowSingleSignOnUsingOSPrimaryAccount(BOOL) = 0;
    static constexpr GUID iid = {0x2fde08a8,0x1e9a,0x4766,{0x8c,0x05,0x95,0xa9,0xce,0xb9,0xd1,0xc5}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2Environment : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateCoreWebView2Controller(HWND, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateWebResourceResponse(void*, INT32, LPCWSTR, LPCWSTR, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE BrowserVersionString(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_NewBrowserVersionAvailable(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_NewBrowserVersionAvailable(INT64) = 0;
    static constexpr GUID iid = {0xb96d755e,0x0319,0x4e92,{0xa2,0x96,0x23,0x43,0x6f,0x46,0xa1,0xfc}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2Controller : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE IsVisible(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetIsVisible(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE Bounds(RECT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBounds(RECT) = 0;
    virtual HRESULT STDMETHODCALLTYPE ZoomFactor(double*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetZoomFactor(double) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ZoomFactorChanged(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ZoomFactorChanged(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBoundsAndZoomFactor(RECT, double) = 0;
    virtual HRESULT STDMETHODCALLTYPE MoveFocus(int) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_MoveFocusRequested(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_MoveFocusRequested(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_GotFocus(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_GotFocus(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_LostFocus(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_LostFocus(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_AcceleratorKeyPressed(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_AcceleratorKeyPressed(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE ParentWindow(HWND*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetParentWindow(HWND) = 0;
    virtual HRESULT STDMETHODCALLTYPE NotifyParentWindowPositionChanged() = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
    virtual HRESULT STDMETHODCALLTYPE CoreWebView2(void**) = 0;
    static constexpr GUID iid = {0x4d00c0d1,0x9434,0x4eb6,{0x80,0x78,0x86,0x97,0xa5,0x60,0x33,0x4f}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2Controller2 : ICoreWebView2Controller {
    virtual HRESULT STDMETHODCALLTYPE DefaultBackgroundColor(COREWEBVIEW2_COLOR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultBackgroundColor(COREWEBVIEW2_COLOR) = 0;
    static constexpr GUID iid = {0xc979903e,0xd4ca,0x4228,{0x92,0xeb,0x47,0xee,0x3f,0xa9,0x6e,0xab}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2 : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Settings(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE Source(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Navigate(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE NavigateToString(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_NavigationStarting(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_NavigationStarting(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ContentLoading(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ContentLoading(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_SourceChanged(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_SourceChanged(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_HistoryChanged(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_HistoryChanged(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_NavigationCompleted(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_NavigationCompleted(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_FrameNavigationStarting(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_FrameNavigationStarting(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_FrameNavigationCompleted(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_FrameNavigationCompleted(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ScriptDialogOpening(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ScriptDialogOpening(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_PermissionRequested(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_PermissionRequested(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ProcessFailed(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ProcessFailed(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE AddScriptToExecuteOnDocumentCreated(LPCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE RemoveScriptToExecuteOnDocumentCreated(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE ExecuteScript(LPCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE CapturePreview(int, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Reload() = 0;
    virtual HRESULT STDMETHODCALLTYPE PostWebMessageAsJson(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE PostWebMessageAsString(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_WebMessageReceived(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_WebMessageReceived(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE CallDevToolsProtocolMethod(LPCWSTR, LPCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE BrowserProcessId(UINT32*) = 0;
    virtual HRESULT STDMETHODCALLTYPE CanGoBack(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE CanGoForward(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GoBack() = 0;
    virtual HRESULT STDMETHODCALLTYPE GoForward() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDevToolsProtocolEventReceiver(LPCWSTR, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE Stop() = 0;
    virtual HRESULT STDMETHODCALLTYPE add_NewWindowRequested(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_NewWindowRequested(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_DocumentTitleChanged(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_DocumentTitleChanged(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE DocumentTitle(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE AddHostObjectToScript(LPCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE RemoveHostObjectFromScript(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE OpenDevToolsWindow() = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ContainsFullScreenElementChanged(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ContainsFullScreenElementChanged(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE ContainsFullScreenElement(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_WebResourceRequested(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_WebResourceRequested(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE AddWebResourceRequestedFilter(LPCWSTR, int) = 0;
    virtual HRESULT STDMETHODCALLTYPE RemoveWebResourceRequestedFilter(LPCWSTR, int) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_WindowCloseRequested(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_WindowCloseRequested(INT64) = 0;
    static constexpr GUID iid = {0x76eceacb,0x0462,0x4d94,{0xac,0x83,0x42,0x3a,0x67,0x93,0x77,0x5e}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_2 : ICoreWebView2 {
    virtual HRESULT STDMETHODCALLTYPE add_WebResourceResponseReceived(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_WebResourceResponseReceived(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE NavigateWithWebResourceRequest(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_DOMContentLoaded(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_DOMContentLoaded(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE CookieManager(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE Environment(void**) = 0;
    static constexpr GUID iid = {0x9e8f0cf8,0xe670,0x4b5e,{0xb2,0xbc,0x73,0xe0,0x61,0xe3,0x18,0x4c}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_3 : ICoreWebView2_2 {
    virtual HRESULT STDMETHODCALLTYPE TrySuspend(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Resume() = 0;
    virtual HRESULT STDMETHODCALLTYPE IsSuspended(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetVirtualHostNameToFolderMapping(LPCWSTR, LPCWSTR, int) = 0;
    virtual HRESULT STDMETHODCALLTYPE ClearVirtualHostNameToFolderMapping(LPCWSTR) = 0;
    static constexpr GUID iid = {0xa0d6df20,0x3b92,0x416d,{0xaa,0x0c,0x43,0x7a,0x9c,0x72,0x78,0x57}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_4 : ICoreWebView2_3 {
    virtual HRESULT STDMETHODCALLTYPE add_FrameCreated(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_FrameCreated(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_DownloadStarting(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_DownloadStarting(INT64) = 0;
    static constexpr GUID iid = {0x20d02d59,0x6df2,0x42dc,{0xbd,0x06,0xf9,0x8a,0x69,0x4b,0x13,0x02}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_5 : ICoreWebView2_4 {
    virtual HRESULT STDMETHODCALLTYPE add_ClientCertificateRequested(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ClientCertificateRequested(INT64) = 0;
    static constexpr GUID iid = {0xbedb11b8,0xd63c,0x11eb,{0xb8,0xbc,0x02,0x42,0xac,0x13,0x00,0x03}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_6 : ICoreWebView2_5 {
    virtual HRESULT STDMETHODCALLTYPE OpenTaskManagerWindow() = 0;
    static constexpr GUID iid = {0x499aadac,0xd92c,0x4589,{0x8a,0x75,0x11,0x1b,0xfc,0x16,0x77,0x95}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_7 : ICoreWebView2_6 {
    virtual HRESULT STDMETHODCALLTYPE PrintToPdf(LPCWSTR, void*, void*) = 0;
    static constexpr GUID iid = {0x79c24d83,0x09a3,0x45ae,{0x94,0x18,0x48,0x7f,0x32,0xa5,0x87,0x40}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_8 : ICoreWebView2_7 {
    virtual HRESULT STDMETHODCALLTYPE add_IsMutedChanged(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_IsMutedChanged(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsMuted(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetIsMuted(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_IsDocumentPlayingAudioChanged(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_IsDocumentPlayingAudioChanged(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsDocumentPlayingAudio(BOOL*) = 0;
    static constexpr GUID iid = {0xe9632730,0x6e1e,0x43ab,{0xb7,0xb8,0x7b,0x2c,0x9e,0x62,0xe0,0x94}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_9 : ICoreWebView2_8 {
    virtual HRESULT STDMETHODCALLTYPE add_IsDefaultDownloadDialogOpenChanged(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_IsDefaultDownloadDialogOpenChanged(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsDefaultDownloadDialogOpen(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE OpenDefaultDownloadDialog() = 0;
    virtual HRESULT STDMETHODCALLTYPE CloseDefaultDownloadDialog() = 0;
    virtual HRESULT STDMETHODCALLTYPE DefaultDownloadDialogCornerAlignment(int*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultDownloadDialogCornerAlignment(int) = 0;
    virtual HRESULT STDMETHODCALLTYPE DefaultDownloadDialogMargin(POINT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultDownloadDialogMargin(POINT) = 0;
    static constexpr GUID iid = {0x4d7b2eab,0x9fdc,0x468d,{0xb9,0x98,0xa9,0x26,0x0b,0x5e,0xd6,0x51}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_10 : ICoreWebView2_9 {
    virtual HRESULT STDMETHODCALLTYPE add_BasicAuthenticationRequested(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_BasicAuthenticationRequested(INT64) = 0;
    static constexpr GUID iid = {0xb1690564,0x6f5a,0x4983,{0x8e,0x48,0x31,0xd1,0x14,0x3f,0xec,0xdb}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_11 : ICoreWebView2_10 {
    virtual HRESULT STDMETHODCALLTYPE CallDevToolsProtocolMethodForSession(LPCWSTR, LPCWSTR, LPCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ContextMenuRequested(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ContextMenuRequested(INT64) = 0;
    static constexpr GUID iid = {0x0be78e56,0xc193,0x4051,{0xb9,0x43,0x23,0xb4,0x60,0xc0,0x8b,0xdb}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_12 : ICoreWebView2_11 {
    virtual HRESULT STDMETHODCALLTYPE add_StatusBarTextChanged(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_StatusBarTextChanged(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE StatusBarText(LPWSTR*) = 0;
    static constexpr GUID iid = {0x35d69927,0xbcfa,0x4566,{0x93,0x49,0x6b,0x3e,0x0d,0x15,0x4c,0xac}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_13 : ICoreWebView2_12 {
    virtual HRESULT STDMETHODCALLTYPE Profile(void**) = 0;
    static constexpr GUID iid = {0xf75f09a8,0x667e,0x4983,{0x88,0xd6,0xc8,0x77,0x3f,0x31,0x5e,0x84}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_14 : ICoreWebView2_13 {
    virtual HRESULT STDMETHODCALLTYPE add_ServerCertificateErrorDetected(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ServerCertificateErrorDetected(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE ClearServerCertificateErrorActions(void*) = 0;
    static constexpr GUID iid = {0x6daa4f10,0x4a90,0x4753,{0x88,0x98,0x77,0xc5,0xdf,0x53,0x41,0x65}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_15 : ICoreWebView2_14 {
    virtual HRESULT STDMETHODCALLTYPE add_FaviconChanged(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_FaviconChanged(INT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE FaviconUri(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetFavicon(int, void*) = 0;
    static constexpr GUID iid = {0x517b2d1d,0x7dae,0x4a66,{0xa4,0xf4,0x10,0x35,0x2f,0xfb,0x95,0x18}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_16 : ICoreWebView2_15 {
    virtual HRESULT STDMETHODCALLTYPE Print(void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE ShowPrintUI(int) = 0;
    virtual HRESULT STDMETHODCALLTYPE PrintToPdfStream(void*, void*) = 0;
    static constexpr GUID iid = {0x0eb34dc9,0x9f91,0x41e1,{0x86,0x39,0x95,0xcd,0x59,0x43,0x90,0x6b}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_17 : ICoreWebView2_16 {
    virtual HRESULT STDMETHODCALLTYPE PostSharedBufferToScript(void*, int, LPCWSTR) = 0;
    static constexpr GUID iid = {0x702e75d4,0xfd44,0x434d,{0x9d,0x70,0x1a,0x68,0xa6,0xb1,0x19,0x2a}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_18 : ICoreWebView2_17 {
    virtual HRESULT STDMETHODCALLTYPE add_LaunchingExternalUriScheme(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_LaunchingExternalUriScheme(INT64) = 0;
    static constexpr GUID iid = {0x7a626017,0x28be,0x49b2,{0xb8,0x65,0x3b,0xa2,0xb3,0x52,0x2d,0x90}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_19 : ICoreWebView2_18 {
    virtual HRESULT STDMETHODCALLTYPE MemoryUsageTargetLevel(int*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMemoryUsageTargetLevel(int) = 0;
    static constexpr GUID iid = {0x6921f954,0x79b0,0x437f,{0xa9,0x97,0xc8,0x58,0x11,0x89,0x7c,0x68}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_20 : ICoreWebView2_19 {
    virtual HRESULT STDMETHODCALLTYPE FrameId(UINT32*) = 0;
    static constexpr GUID iid = {0xb4bc1926,0x7305,0x11ee,{0xb9,0x62,0x02,0x42,0xac,0x12,0x00,0x02}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_21 : ICoreWebView2_20 {
    virtual HRESULT STDMETHODCALLTYPE ExecuteScriptWithResult(LPCWSTR, void*) = 0;
    static constexpr GUID iid = {0xc4980dea,0x587b,0x43b9,{0x81,0x43,0x3e,0xf3,0xbf,0x55,0x2d,0x95}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2_22 : ICoreWebView2_21 {
    virtual HRESULT STDMETHODCALLTYPE AddWebResourceRequestedFilterWithRequestSourceKinds(LPCWSTR, int, int) = 0;
    virtual HRESULT STDMETHODCALLTYPE RemoveWebResourceRequestedFilterWithRequestSourceKinds(LPCWSTR, int, int) = 0;
    static constexpr GUID iid = {0xdb75dfc7,0xa857,0x4632,{0xa3,0x98,0x69,0x69,0xdd,0xe2,0x6c,0x0a}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2Settings : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE IsScriptEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetIsScriptEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsWebMessageEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetIsWebMessageEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE AreDefaultScriptDialogsEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetAreDefaultScriptDialogsEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsStatusBarEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetIsStatusBarEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE AreDevToolsEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetAreDevToolsEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE AreDefaultContextMenusEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetAreDefaultContextMenusEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE AreHostObjectsAllowed(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetAreHostObjectsAllowed(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsZoomControlEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetIsZoomControlEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsBuiltInErrorPageEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetIsBuiltInErrorPageEnabled(BOOL) = 0;
    static constexpr GUID iid = {0xe562e4f0,0xd7fa,0x43ac,{0x8d,0x71,0xc0,0x51,0x50,0x49,0x9f,0x00}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2DevToolsProtocolEventReceiver : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE add_DevToolsProtocolEventReceived(void*, INT64*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_DevToolsProtocolEventReceived(INT64) = 0;
    static constexpr GUID iid = {0xb32ca51a,0x8371,0x45e9,{0x93,0x17,0xaf,0x02,0x1d,0x08,0x03,0x67}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2DevToolsProtocolEventReceivedEventArgs : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE ParameterObjectAsJson(LPWSTR*) = 0;
    static constexpr GUID iid = {0x653c2959,0xbb3a,0x4377,{0x86,0x32,0xb5,0x8a,0xda,0x4e,0x66,0xc4}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2ProcessFailedEventArgs : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE ProcessFailedKind(int*) = 0;
    static constexpr GUID iid = {0x8155a9a4,0x1474,0x4a86,{0x8c,0xae,0x15,0x1b,0x0f,0xa6,0xb8,0xca}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2NavigationStartingEventArgs : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Uri(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsUserInitiated(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsRedirected(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE RequestHeaders(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE Cancel(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCancel(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE NavigationId(UINT64*) = 0;
    static constexpr GUID iid = {0x5b495469,0xe119,0x438a,{0x9b,0x18,0x76,0x04,0xf2,0x5f,0x2e,0x49}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2NewWindowRequestedEventArgs : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Uri(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetNewWindow(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE NewWindow(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetHandled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE Handled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsUserInitiated(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeferral(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE WindowFeatures(void**) = 0;
    static constexpr GUID iid = {0x34acb11c,0xfc37,0x4418,{0x91,0x32,0xf9,0xc2,0x1d,0x1e,0xaf,0xb9}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2PermissionRequestedEventArgs : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Uri(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE PermissionKind(int*) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsUserInitiated(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE State(int*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetState(int) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeferral(void**) = 0;
    static constexpr GUID iid = {0x973ae2ef,0xff18,0x4894,{0x8f,0xb2,0x3c,0x75,0x8f,0x04,0x68,0x10}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2WebMessageReceivedEventArgs : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Source(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE WebMessageAsJson(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE TryGetWebMessageAsString(LPWSTR*) = 0;
    static constexpr GUID iid = {0x0f99a40c,0xe962,0x4207,{0x9e,0x92,0xe3,0xd5,0x42,0xef,0xf8,0x49}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2WebResourceRequestedEventArgs : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Request(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE Response(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetResponse(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeferral(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResourceContext(int*) = 0;
    static constexpr GUID iid = {0x453e667f,0x12c7,0x49d4,{0xbe,0x6d,0xdd,0xbe,0x79,0x56,0xf5,0x7a}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2WebResourceRequest : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Uri(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetUri(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE Method(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMethod(LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE Content(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetContent(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Headers(void**) = 0;
    static constexpr GUID iid = {0x97055cd4,0x512c,0x4264,{0x8b,0x5f,0xe3,0xf4,0x46,0xce,0xa6,0xa5}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2WebResourceResponse : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Content(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetContent(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Headers(void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE StatusCode(INT32*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetStatusCode(INT32) = 0;
    virtual HRESULT STDMETHODCALLTYPE ReasonPhrase(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetReasonPhrase(LPCWSTR) = 0;
    static constexpr GUID iid = {0xaafcc94f,0xfa27,0x48fd,{0x97,0xdf,0x83,0x0e,0xf7,0x5a,0xae,0xc9}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2AcceleratorKeyPressedEventArgs : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE KeyEventKind(int*) = 0;
    virtual HRESULT STDMETHODCALLTYPE VirtualKey(UINT32*) = 0;
    virtual HRESULT STDMETHODCALLTYPE KeyEventLParam(INT32*) = 0;
    virtual HRESULT STDMETHODCALLTYPE PhysicalKeyStatus(int*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Handled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetHandled(BOOL) = 0;
    static constexpr GUID iid = {0x9f760f8a,0xfb79,0x42be,{0x99,0x90,0x7b,0x56,0x90,0x0f,0xa9,0xc7}};
};

struct DECLSPEC_NOVTABLE ICoreWebView2LaunchingExternalUriSchemeEventArgs : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Uri(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE InitiatingOrigin(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsUserInitiated(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Cancel(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCancel(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeferral(void**) = 0;
    static constexpr GUID iid = {0x07d1a6c3,0x7175,0x4ba1,{0x93,0x06,0xe5,0x93,0xca,0x07,0xe4,0x6c}};
};

