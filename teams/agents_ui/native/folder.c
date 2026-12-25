// The system's dialog to choose a folder or a file. Exported names start with `rt_agents_ui_`.
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <shobjidl.h>
#include <stdint.h>

// The window in front, if it is ours: the dialog then blocks it.
static HWND owner_window(void) {
    HWND window = GetForegroundWindow();
    DWORD process = 0;
    if (window) GetWindowThreadProcessId(window, &process);
    return process == GetCurrentProcessId() ? window : NULL;
}

// Writes the chosen path as UTF-8 and returns its length; 0 when nothing was chosen, -1 on an error.
int64_t rt_agents_ui_pick(uint32_t folders, uint8_t *out, size_t capacity) {
    HRESULT started = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    int64_t length = -1;
    IFileOpenDialog *dialog = NULL;
    if (SUCCEEDED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&dialog))) {
        DWORD options = 0;
        IFileOpenDialog_GetOptions(dialog, &options);
        IFileOpenDialog_SetOptions(dialog, options | FOS_FORCEFILESYSTEM | (folders ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST));
        HRESULT shown = IFileOpenDialog_Show(dialog, owner_window());
        if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) length = 0;
        IShellItem *item = NULL;
        if (SUCCEEDED(shown) && SUCCEEDED(IFileOpenDialog_GetResult(dialog, &item))) {
            PWSTR path = NULL;
            if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &path))) {
                int written = WideCharToMultiByte(CP_UTF8, 0, path, -1, (char *)out, capacity > INT32_MAX ? INT32_MAX : (int)capacity, NULL, NULL);
                if (written > 0) length = written - 1;
                CoTaskMemFree(path);
            }
            IShellItem_Release(item);
        }
        IFileOpenDialog_Release(dialog);
    }
    if (SUCCEEDED(started)) CoUninitialize();
    return length;
}
