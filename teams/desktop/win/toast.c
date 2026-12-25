// Windows toast notifications with buttons and a reply box.
//
// The app names each toast by a number. Clicks and closes arrive on threads of the system, go
// into a queue and wake the notification center.
#include "rt.h"
#include <roapi.h>
#include <shobjidl.h>
#include <windows.data.xml.dom.h>
#include <windows.ui.notifications.h>
#include <winstring.h>

// The SDK declares these ids for C, but no library defines them.
static const IID IID_ToastStatics = { 0x50ac103f, 0xd235, 0x4598, { 0xbb, 0xef, 0x98, 0xfe, 0x4d, 0x1a, 0x3a, 0xd4 } };
static const IID IID_ToastStatics2 = { 0x7ab93c52, 0x0e48, 0x4750, { 0xba, 0x9d, 0x1a, 0x41, 0x13, 0x98, 0x18, 0x47 } };
static const IID IID_ToastFactory = { 0x04124b20, 0x82c6, 0x4229, { 0xb1, 0x09, 0xfd, 0x9e, 0xd4, 0x66, 0x2b, 0x53 } };
static const IID IID_Toast2 = { 0x9dfb9fd1, 0x143a, 0x490e, { 0x90, 0xbf, 0xb9, 0xfb, 0xa7, 0x13, 0x2d, 0xe7 } };
static const IID IID_ActivatedArgs = { 0xe3bf92f3, 0xc197, 0x436f, { 0x82, 0x65, 0x06, 0x25, 0x82, 0x4f, 0x8d, 0xac } };
static const IID IID_ActivatedArgs2 = { 0xab7da512, 0xcc61, 0x568e, { 0x81, 0xbe, 0x30, 0x4a, 0xc3, 0x10, 0x38, 0xfa } };
static const IID IID_XmlDocumentIO = { 0x6cd0e74e, 0xee65, 0x4489, { 0x9e, 0xbf, 0xca, 0x43, 0xe8, 0x7b, 0xa6, 0x37 } };
static const IID IID_StringMap = { 0x1b0d3570, 0x0877, 0x5ec2, { 0x8a, 0x2c, 0x3b, 0x95, 0x39, 0x50, 0x6a, 0xca } };
static const IID IID_PropertyValue = { 0x4bd682dd, 0x7554, 0x40e9, { 0x9a, 0x9b, 0x82, 0x65, 0x4e, 0xde, 0x7e, 0x62 } };
static const IID IID_OnActivated = { 0xab54de2d, 0x97d9, 0x5528, { 0xb6, 0xad, 0x10, 0x5a, 0xfe, 0x15, 0x65, 0x30 } };
static const IID IID_OnDismissed = { 0x61c2402f, 0x0ed0, 0x5a18, { 0xab, 0x69, 0x59, 0xf4, 0xaa, 0x99, 0xa3, 0x68 } };
static const IID IID_OnFailed = { 0x95e3e803, 0xc969, 0x5e3a, { 0x97, 0x53, 0xea, 0x2a, 0xd2, 0x2a, 0x9a, 0x33 } };

typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotification Toast;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotification2 Toast2;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationManagerStatics ToastStatics;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationManagerStatics2 ToastStatics2;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationHistory ToastHistory;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationFactory ToastFactory;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotifier ToastNotifier;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastActivatedEventArgs ActivatedArgs;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastActivatedEventArgs2 ActivatedArgs2;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastDismissedEventArgs DismissedArgs;
typedef __x_ABI_CWindows_CData_CXml_CDom_CIXmlDocument XmlDocument;
typedef __x_ABI_CWindows_CData_CXml_CDom_CIXmlDocumentIO XmlDocumentIO;
typedef __x_ABI_CWindows_CFoundation_CIPropertyValue PropertyValue;
typedef __FITypedEventHandler_2_Windows__CUI__CNotifications__CToastNotification_IInspectable OnActivated;
typedef __FITypedEventHandler_2_Windows__CUI__CNotifications__CToastNotification_Windows__CUI__CNotifications__CToastDismissedEventArgs OnDismissed;
typedef __FITypedEventHandler_2_Windows__CUI__CNotifications__CToastNotification_Windows__CUI__CNotifications__CToastFailedEventArgs OnFailed;

#define GROUP L"bloody-teams"
#define EVENT_ACTIVATED 0
#define EVENT_DISMISSED 1
#define EVENT_FAILED 2

typedef struct shown_toast {
    struct shown_toast *next;
    uint32_t id;
    Toast *toast;
} shown_toast_t;

static rt_queue_t g_events = RT_QUEUE_INIT;
static volatile LONG64 g_event_waker;
static SRWLOCK g_toasts_lock = SRWLOCK_INIT;
static ToastNotifier *g_notifier;
static wchar_t *g_app_id;
static shown_toast_t *g_shown;

static HSTRING text_of(const wchar_t *text) {
    HSTRING string = NULL;
    WindowsCreateString(text, (UINT32)wcslen(text), &string);
    return string;
}

static HRESULT class_factory(const wchar_t *name, const IID *iid, void **out) {
    rt_com();
    HSTRING class = text_of(name);
    HRESULT hr = RoGetActivationFactory(class, iid, out);
    WindowsDeleteString(class);
    return hr;
}

static void push_event(uint32_t id, uint32_t kind, uint32_t value, HSTRING first, HSTRING second) {
    // The payload is the arguments, a NUL and the reply.
    size_t first_len = 0, second_len = 0;
    uint8_t *a = rt_utf8(WindowsGetStringRawBuffer(first, NULL), &first_len);
    uint8_t *b = rt_utf8(WindowsGetStringRawBuffer(second, NULL), &second_len);
    uint8_t *payload = calloc(1, first_len + second_len + 1);
    if (payload != NULL) {
        if (a != NULL) memcpy(payload, a, first_len);
        if (b != NULL) memcpy(payload + first_len + 1, b, second_len);
        uint32_t meta[3] = { id, kind, value };
        rt_queue_push(&g_events, meta, payload, first_len + second_len + 1);
        rt_desktop_wake_signal((uint64_t)InterlockedCompareExchange64(&g_event_waker, 0, 0));
    }
    free(payload);
    free(a);
    free(b);
}

typedef struct {
    const void *vtable;
    volatile LONG refs;
    uint32_t id;
    const IID *iid;
} handler_t;

static HRESULT STDMETHODCALLTYPE handler_query(handler_t *self, REFIID iid, void **out) {
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IAgileObject) ||
        IsEqualIID(iid, self->iid)) {
        InterlockedIncrement(&self->refs);
        *out = self;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE handler_add_ref(handler_t *self) {
    return (ULONG)InterlockedIncrement(&self->refs);
}

static ULONG STDMETHODCALLTYPE handler_release(handler_t *self) {
    LONG refs = InterlockedDecrement(&self->refs);
    if (refs == 0) free(self);
    return (ULONG)refs;
}

// The text the user typed into the reply box, or NULL. The caller deletes it.
static HSTRING reply_of(IInspectable *args) {
    ActivatedArgs2 *with_input = NULL;
    if (FAILED(args->lpVtbl->QueryInterface(args, &IID_ActivatedArgs2, (void **)&with_input))) {
        return NULL;
    }
    HSTRING reply = NULL;
    __x_ABI_CWindows_CFoundation_CCollections_CIPropertySet *input = NULL;
    if (SUCCEEDED(with_input->lpVtbl->get_UserInput(with_input, &input)) && input != NULL) {
        __FIMap_2_HSTRING_IInspectable *values = NULL;
        if (SUCCEEDED(input->lpVtbl->QueryInterface(input, &IID_StringMap, (void **)&values))) {
            HSTRING key = text_of(L"reply");
            IInspectable *value = NULL;
            if (SUCCEEDED(values->lpVtbl->Lookup(values, key, &value)) && value != NULL) {
                PropertyValue *property = NULL;
                if (SUCCEEDED(value->lpVtbl->QueryInterface(value, &IID_PropertyValue,
                                                            (void **)&property))) {
                    property->lpVtbl->GetString(property, &reply);
                    property->lpVtbl->Release(property);
                }
                value->lpVtbl->Release(value);
            }
            WindowsDeleteString(key);
            values->lpVtbl->Release(values);
        }
        input->lpVtbl->Release(input);
    }
    with_input->lpVtbl->Release(with_input);
    return reply;
}

static HRESULT STDMETHODCALLTYPE on_activated(handler_t *self, Toast *toast, IInspectable *args) {
    (void)toast;
    ActivatedArgs *activated = NULL;
    HSTRING arguments = NULL, reply = NULL;
    if (args != NULL &&
        SUCCEEDED(args->lpVtbl->QueryInterface(args, &IID_ActivatedArgs, (void **)&activated))) {
        activated->lpVtbl->get_Arguments(activated, &arguments);
        activated->lpVtbl->Release(activated);
        reply = reply_of(args);
    }
    push_event(self->id, EVENT_ACTIVATED, 0, arguments, reply);
    WindowsDeleteString(arguments);
    WindowsDeleteString(reply);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE on_dismissed(handler_t *self, Toast *toast, DismissedArgs *args) {
    (void)toast;
    enum __x_ABI_CWindows_CUI_CNotifications_CToastDismissalReason reason = 0;
    if (args != NULL) args->lpVtbl->get_Reason(args, &reason);
    push_event(self->id, EVENT_DISMISSED, (uint32_t)reason, NULL, NULL);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE on_failed(handler_t *self, Toast *toast, IInspectable *args) {
    (void)toast;
    (void)args;
    push_event(self->id, EVENT_FAILED, 0, NULL, NULL);
    return S_OK;
}

// Pointers to functions are not constant `void *` values in standard C, so each table is typed.
typedef struct {
    HRESULT(STDMETHODCALLTYPE *query)(handler_t *, REFIID, void **);
    ULONG(STDMETHODCALLTYPE *add_ref)(handler_t *);
    ULONG(STDMETHODCALLTYPE *release)(handler_t *);
    HRESULT(STDMETHODCALLTYPE *invoke)(handler_t *, Toast *, IInspectable *);
} handler_table_t;
typedef struct {
    HRESULT(STDMETHODCALLTYPE *query)(handler_t *, REFIID, void **);
    ULONG(STDMETHODCALLTYPE *add_ref)(handler_t *);
    ULONG(STDMETHODCALLTYPE *release)(handler_t *);
    HRESULT(STDMETHODCALLTYPE *invoke)(handler_t *, Toast *, DismissedArgs *);
} dismissed_table_t;
static const handler_table_t ACTIVATED_TABLE = { handler_query, handler_add_ref, handler_release, on_activated };
static const dismissed_table_t DISMISSED_TABLE = { handler_query, handler_add_ref, handler_release, on_dismissed };
static const handler_table_t FAILED_TABLE = { handler_query, handler_add_ref, handler_release, on_failed };

static handler_t *new_handler(const void *vtable, const IID *iid, uint32_t id) {
    handler_t *handler = calloc(1, sizeof(*handler));
    if (handler != NULL) {
        handler->vtable = vtable;
        handler->refs = 1;
        handler->id = id;
        handler->iid = iid;
    }
    return handler;
}

static HRESULT build_toast(const uint8_t *xml, size_t xml_len, Toast **out) {
    *out = NULL;
    rt_com();
    wchar_t *wide = rt_wide(xml, xml_len);
    if (wide == NULL) return E_INVALIDARG;
    HSTRING class = text_of(RuntimeClass_Windows_Data_Xml_Dom_XmlDocument);
    HSTRING source = text_of(wide);
    free(wide);
    IInspectable *object = NULL;
    XmlDocumentIO *loader = NULL;
    ToastFactory *factory = NULL;
    HRESULT hr = RoActivateInstance(class, &object);
    if (SUCCEEDED(hr)) {
        hr = object->lpVtbl->QueryInterface(object, &IID_XmlDocumentIO, (void **)&loader);
    }
    if (SUCCEEDED(hr)) hr = loader->lpVtbl->LoadXml(loader, source);
    if (SUCCEEDED(hr)) {
        hr = class_factory(RuntimeClass_Windows_UI_Notifications_ToastNotification,
                           &IID_ToastFactory, (void **)&factory);
    }
    if (SUCCEEDED(hr)) {
        // Activation returned the default interface of the class, which is IXmlDocument.
        hr = factory->lpVtbl->CreateToastNotification(factory, (XmlDocument *)object, out);
    }
    if (factory != NULL) factory->lpVtbl->Release(factory);
    if (loader != NULL) loader->lpVtbl->Release(loader);
    if (object != NULL) object->lpVtbl->Release(object);
    WindowsDeleteString(source);
    WindowsDeleteString(class);
    return hr;
}

// Lets Windows read the toast text without showing anything. An HRESULT.
int32_t rt_desktop_toast_check(const uint8_t *xml, size_t len) {
    Toast *toast = NULL;
    HRESULT hr = build_toast(xml, len, &toast);
    if (toast != NULL) toast->lpVtbl->Release(toast);
    return hr;
}

// Connects to the notification platform for this app id. An HRESULT.
int32_t rt_desktop_toast_start(const uint8_t *app_id, size_t len, uint64_t waker) {
    wchar_t *id = rt_wide(app_id, len);
    if (id == NULL) return E_INVALIDARG;
    ToastStatics *statics = NULL;
    ToastNotifier *notifier = NULL;
    HRESULT hr = class_factory(RuntimeClass_Windows_UI_Notifications_ToastNotificationManager,
                               &IID_ToastStatics, (void **)&statics);
    if (SUCCEEDED(hr)) {
        HSTRING name = text_of(id);
        hr = statics->lpVtbl->CreateToastNotifierWithId(statics, name, &notifier);
        WindowsDeleteString(name);
        statics->lpVtbl->Release(statics);
    }
    if (FAILED(hr)) {
        free(id);
        return hr;
    }
    AcquireSRWLockExclusive(&g_toasts_lock);
    if (g_notifier != NULL) g_notifier->lpVtbl->Release(g_notifier);
    free(g_app_id);
    g_notifier = notifier;
    g_app_id = id;
    ReleaseSRWLockExclusive(&g_toasts_lock);
    InterlockedExchange64(&g_event_waker, (LONG64)waker);
    return S_OK;
}

void rt_desktop_toast_release(uint32_t id) {
    Toast *toast = NULL;
    AcquireSRWLockExclusive(&g_toasts_lock);
    for (shown_toast_t **slot = &g_shown; *slot != NULL; slot = &(*slot)->next) {
        if ((*slot)->id == id) {
            shown_toast_t *shown = *slot;
            *slot = shown->next;
            toast = shown->toast;
            free(shown);
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_toasts_lock);
    if (toast != NULL) toast->lpVtbl->Release(toast);
}

void rt_desktop_toast_stop(void) {
    InterlockedExchange64(&g_event_waker, 0);
    AcquireSRWLockExclusive(&g_toasts_lock);
    shown_toast_t *shown = g_shown;
    g_shown = NULL;
    if (g_notifier != NULL) g_notifier->lpVtbl->Release(g_notifier);
    g_notifier = NULL;
    free(g_app_id);
    g_app_id = NULL;
    ReleaseSRWLockExclusive(&g_toasts_lock);
    while (shown != NULL) {
        shown_toast_t *next = shown->next;
        shown->toast->lpVtbl->Release(shown->toast);
        free(shown);
        shown = next;
    }
}

// Shows a toast. One with the same tag replaces the older one. An HRESULT.
int32_t rt_desktop_toast_show(uint32_t id, const uint8_t *tag, size_t tag_len, const uint8_t *xml,
                              size_t xml_len) {
    Toast *toast = NULL;
    HRESULT hr = build_toast(xml, xml_len, &toast);
    if (FAILED(hr)) return hr;
    wchar_t *wide_tag = rt_wide(tag, tag_len);
    Toast2 *named = NULL;
    if (wide_tag != NULL &&
        SUCCEEDED(toast->lpVtbl->QueryInterface(toast, &IID_Toast2, (void **)&named))) {
        HSTRING name = text_of(wide_tag), group = text_of(GROUP);
        named->lpVtbl->put_Tag(named, name);
        named->lpVtbl->put_Group(named, group);
        WindowsDeleteString(name);
        WindowsDeleteString(group);
        named->lpVtbl->Release(named);
    }
    free(wide_tag);
    EventRegistrationToken token;
    handler_t *activated = new_handler(&ACTIVATED_TABLE, &IID_OnActivated, id);
    handler_t *dismissed = new_handler(&DISMISSED_TABLE, &IID_OnDismissed, id);
    handler_t *failed = new_handler(&FAILED_TABLE, &IID_OnFailed, id);
    shown_toast_t *shown = calloc(1, sizeof(*shown));
    if (activated == NULL || dismissed == NULL || failed == NULL || shown == NULL) hr = E_OUTOFMEMORY;
    if (SUCCEEDED(hr)) hr = toast->lpVtbl->add_Activated(toast, (OnActivated *)activated, &token);
    if (SUCCEEDED(hr)) hr = toast->lpVtbl->add_Dismissed(toast, (OnDismissed *)dismissed, &token);
    if (SUCCEEDED(hr)) hr = toast->lpVtbl->add_Failed(toast, (OnFailed *)failed, &token);
    if (activated != NULL) handler_release(activated);
    if (dismissed != NULL) handler_release(dismissed);
    if (failed != NULL) handler_release(failed);
    if (SUCCEEDED(hr)) {
        AcquireSRWLockShared(&g_toasts_lock);
        ToastNotifier *notifier = g_notifier;
        if (notifier != NULL) notifier->lpVtbl->AddRef(notifier);
        ReleaseSRWLockShared(&g_toasts_lock);
        hr = notifier != NULL ? notifier->lpVtbl->Show(notifier, toast) : E_NOT_VALID_STATE;
        if (notifier != NULL) notifier->lpVtbl->Release(notifier);
    }
    if (FAILED(hr)) {
        free(shown);
        toast->lpVtbl->Release(toast);
        return hr;
    }
    // Windows sends the events of a toast only while the app holds on to it.
    shown->id = id;
    shown->toast = toast;
    AcquireSRWLockExclusive(&g_toasts_lock);
    shown->next = g_shown;
    g_shown = shown;
    ReleaseSRWLockExclusive(&g_toasts_lock);
    return S_OK;
}

// Takes a toast off the screen and out of the notification list. An HRESULT.
int32_t rt_desktop_toast_remove(uint32_t id, const uint8_t *tag, size_t tag_len) {
    Toast *toast = NULL;
    HSTRING app_id = NULL;
    AcquireSRWLockShared(&g_toasts_lock);
    for (shown_toast_t *shown = g_shown; shown != NULL; shown = shown->next) {
        if (shown->id == id) toast = shown->toast;
    }
    if (toast != NULL) toast->lpVtbl->AddRef(toast);
    ToastNotifier *notifier = g_notifier;
    if (notifier != NULL) {
        notifier->lpVtbl->AddRef(notifier);
        app_id = text_of(g_app_id);
    }
    ReleaseSRWLockShared(&g_toasts_lock);
    if (notifier == NULL) {
        if (toast != NULL) toast->lpVtbl->Release(toast);
        return E_NOT_VALID_STATE;
    }
    if (toast != NULL) {
        notifier->lpVtbl->Hide(notifier, toast);
        toast->lpVtbl->Release(toast);
    }
    notifier->lpVtbl->Release(notifier);
    ToastStatics2 *statics = NULL;
    ToastHistory *history = NULL;
    HRESULT hr = class_factory(RuntimeClass_Windows_UI_Notifications_ToastNotificationManager,
                               &IID_ToastStatics2, (void **)&statics);
    if (SUCCEEDED(hr)) hr = statics->lpVtbl->get_History(statics, &history);
    wchar_t *wide_tag = rt_wide(tag, tag_len);
    if (SUCCEEDED(hr) && wide_tag != NULL) {
        HSTRING name = text_of(wide_tag), group = text_of(GROUP);
        hr = history->lpVtbl->RemoveGroupedTagWithId(history, name, group, app_id);
        WindowsDeleteString(name);
        WindowsDeleteString(group);
    }
    free(wide_tag);
    if (history != NULL) history->lpVtbl->Release(history);
    if (statics != NULL) statics->lpVtbl->Release(statics);
    WindowsDeleteString(app_id);
    rt_desktop_toast_release(id);
    return hr;
}

// Reads the next event into `meta` (toast, kind, value) and `buf`.
int64_t rt_desktop_toast_next(uint32_t *meta, size_t meta_len, uint8_t *buf, size_t cap) {
    if (meta_len < 3) return -1;
    return rt_queue_take(&g_events, meta, buf, cap);
}

static LSTATUS set_text(HKEY key, const wchar_t *name, const uint8_t *text, size_t len) {
    wchar_t *wide = rt_wide(text, len);
    if (wide == NULL) return ERROR_OUTOFMEMORY;
    LSTATUS status = RegSetValueExW(key, name, 0, REG_SZ, (const BYTE *)wide,
                                    (DWORD)((wcslen(wide) + 1) * sizeof(wchar_t)));
    free(wide);
    return status;
}

static HKEY app_ids_key(void) {
    HKEY key = NULL;
    RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\AppUserModelId", 0, NULL, 0,
                    KEY_ALL_ACCESS, NULL, &key, NULL);
    return key;
}

// Windows shows toasts of a program without an installer package only for a registered app id.
int32_t rt_desktop_app_id_register(const uint8_t *app_id, size_t len, const uint8_t *name,
                                   size_t name_len, const uint8_t *icon, size_t icon_len) {
    wchar_t *id = rt_wide(app_id, len);
    HKEY parent = app_ids_key(), key = NULL;
    LSTATUS status = ERROR_INVALID_PARAMETER;
    if (id != NULL && *id != 0 && wcschr(id, L'\\') == NULL && parent != NULL) {
        status = RegCreateKeyExW(parent, id, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL);
    }
    if (status == ERROR_SUCCESS) status = set_text(key, L"DisplayName", name, name_len);
    if (status == ERROR_SUCCESS && icon_len > 0) status = set_text(key, L"IconUri", icon, icon_len);
    if (key != NULL) RegCloseKey(key);
    if (parent != NULL) RegCloseKey(parent);
    if (status == ERROR_SUCCESS) SetCurrentProcessExplicitAppUserModelID(id);
    free(id);
    return status == ERROR_SUCCESS ? 1 : 0;
}

int32_t rt_desktop_app_id_unregister(const uint8_t *app_id, size_t len) {
    wchar_t *id = rt_wide(app_id, len);
    HKEY parent = app_ids_key();
    LSTATUS status = ERROR_INVALID_PARAMETER;
    // An empty name would delete the list of every app.
    if (id != NULL && *id != 0 && wcschr(id, L'\\') == NULL && parent != NULL) {
        status = RegDeleteTreeW(parent, id);
    }
    if (parent != NULL) RegCloseKey(parent);
    free(id);
    return status == ERROR_SUCCESS ? 1 : 0;
}
