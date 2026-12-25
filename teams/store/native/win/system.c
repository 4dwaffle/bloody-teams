// The folders, files and Credential Manager of Windows, for teams.store.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <knownfolders.h>
#include <shlobj.h>
#include <wincred.h>
#include <bcrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- System ----

int32_t rt_store_random(uint8_t *out, size_t len) {
    return BCryptGenRandom(NULL, out, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? 0 : -1;
}

static wchar_t *to_wide(const uint8_t *text, size_t len) {
    if (len > INT_MAX - 1 || (len && memchr(text, 0, len))) return NULL;
    int wide = len ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)len, NULL, 0) : 0;
    if (len && wide == 0) return NULL;
    wchar_t *out = calloc((size_t)wide + 1, sizeof *out);
    if (out && wide) MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, out, wide);
    return out;
}

// The folder of this program when `blood test` built it, else empty. Blood puts such a program into `.k2-<kind>.blood-tmp-<number>` in
// the folder for temporary files and removes that folder afterwards. A test of `teams.app_session` notices when that name changes.
static wchar_t g_test_folder[MAX_PATH];
static BOOL CALLBACK find_test_folder(PINIT_ONCE once, PVOID parameter, PVOID *context) {
    (void)once, (void)parameter, (void)context;
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return TRUE;
    for (wchar_t *c = path; *c; c++) if (*c == L'/') *c = L'\\';
    wchar_t *end = wcsrchr(path, L'\\');
    if (!end) return TRUE;
    *end = 0;
    const wchar_t *name = wcsrchr(path, L'\\');
    if (name && wcsncmp(name, L"\\.k2-", 5) == 0 && wcsstr(name, L".blood-tmp-")) wcscpy_s(g_test_folder, MAX_PATH, path);
    return TRUE;
}

static const wchar_t *test_folder(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, find_test_folder, NULL, NULL);
    return g_test_folder;
}

// 0 the roaming, 1 the local application data folder. The length in bytes, or -1. A test program gets folders of its own beside itself,
// so no test can reach the data of the user, whichever account it uses.
// BLOODY_TEAMS_HOME stands for both in a trial run, so that nothing of the user is read or written.
int64_t rt_store_known_folder(int32_t which, uint8_t *out, size_t cap) {
    if (*test_folder()) {
        wchar_t own[MAX_PATH + 64];
        int chars = swprintf(own, MAX_PATH + 64, L"%ls\\folders-%lu\\%ls", test_folder(), GetCurrentProcessId(), which == 0 ? L"Roaming" : L"Local");
        int bytes = chars > 0 ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, own, -1, (char *)out, (int)cap, NULL, NULL) : 0;
        return bytes > 0 ? bytes - 1 : -1;
    }
    wchar_t trial[1024];
    DWORD n = GetEnvironmentVariableW(L"BLOODY_TEAMS_HOME", trial, 1024);
    if (n > 0 && n < 1024) {
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, trial, -1, (char *)out, (int)cap, NULL, NULL);
        return bytes > 0 ? bytes - 1 : -1;
    }
    if (n != 0) return -1;
    PWSTR wide = NULL;
    HRESULT hr = SHGetKnownFolderPath(which == 0 ? &FOLDERID_RoamingAppData : &FOLDERID_LocalAppData, 0, NULL, &wide);
    int64_t len = -1;
    if (SUCCEEDED(hr)) {
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, (char *)out, (int)cap, NULL, NULL);
        if (bytes > 0) len = bytes - 1;
    }
    CoTaskMemFree(wide);
    return len;
}

// Sets the modification time in nanoseconds since 1970.
int32_t rt_store_touch(const uint8_t *path, size_t len, int64_t ns) {
    wchar_t *wide = to_wide(path, len);
    if (!wide) return -1;
    HANDLE file = CreateFileW(wide, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return -1;
    int64_t ticks = ns / 100 + 116444736000000000LL;
    FILETIME time = {(DWORD)ticks, (DWORD)(ticks >> 32)};
    BOOL done = SetFileTime(file, NULL, NULL, &time);
    CloseHandle(file);
    return done ? 0 : -1;
}

// ---- Credential Manager ----
// Target `<user>.<service>`, generic, enterprise persistence, the secret as UTF-16LE.

#define RT_CRED_OK 0
#define RT_CRED_NONE 1
#define RT_CRED_FAILED 2

// The credentials of a test program: in memory, never in the credential store of the user.
typedef struct TestCredential {
    struct TestCredential *next;
    wchar_t *target;
    DWORD size;
    BYTE blob[CRED_MAX_CREDENTIAL_BLOB_SIZE];
} TestCredential;
static SRWLOCK g_test_credentials_lock = SRWLOCK_INIT;
static TestCredential *g_test_credentials;

static TestCredential **test_credential(const wchar_t *target) {
    TestCredential **at = &g_test_credentials;
    while (*at && _wcsicmp((*at)->target, target) != 0) at = &(*at)->next;
    return at;
}

static bool cred_write(CREDENTIALW *credential) {
    if (!*test_folder()) return CredWriteW(credential, 0);
    bool done = false;
    AcquireSRWLockExclusive(&g_test_credentials_lock);
    TestCredential **at = test_credential(credential->TargetName);
    if (!*at) {
        TestCredential *added = calloc(1, sizeof *added);
        if (added) added->target = _wcsdup(credential->TargetName);
        if (added && added->target) *at = added; else free(added);
    }
    if (*at) {
        (*at)->size = credential->CredentialBlobSize;
        memcpy((*at)->blob, credential->CredentialBlob, credential->CredentialBlobSize);
        done = true;
    }
    ReleaseSRWLockExclusive(&g_test_credentials_lock);
    return done;
}

// Copies the secret into `blob`. A Win32 error, 0 when it worked.
static DWORD cred_read(const wchar_t *target, BYTE blob[CRED_MAX_CREDENTIAL_BLOB_SIZE], DWORD *size) {
    if (!*test_folder()) {
        PCREDENTIALW credential = NULL;
        if (!CredReadW(target, CRED_TYPE_GENERIC, 0, &credential)) return GetLastError();
        bool fits = credential->CredentialBlobSize <= CRED_MAX_CREDENTIAL_BLOB_SIZE;
        if (fits) {
            *size = credential->CredentialBlobSize;
            memcpy(blob, credential->CredentialBlob, *size);
        }
        if (credential->CredentialBlobSize) SecureZeroMemory(credential->CredentialBlob, credential->CredentialBlobSize);
        CredFree(credential);
        return fits ? 0 : ERROR_INSUFFICIENT_BUFFER;
    }
    AcquireSRWLockShared(&g_test_credentials_lock);
    TestCredential *found = *test_credential(target);
    if (found) {
        *size = found->size;
        memcpy(blob, found->blob, found->size);
    }
    ReleaseSRWLockShared(&g_test_credentials_lock);
    return found ? 0 : ERROR_NOT_FOUND;
}

static DWORD cred_remove(const wchar_t *target) {
    if (!*test_folder()) return CredDeleteW(target, CRED_TYPE_GENERIC, 0) ? 0 : GetLastError();
    AcquireSRWLockExclusive(&g_test_credentials_lock);
    TestCredential **at = test_credential(target), *found = *at;
    if (found) *at = found->next;
    ReleaseSRWLockExclusive(&g_test_credentials_lock);
    if (!found) return ERROR_NOT_FOUND;
    free(found->target);
    free(found);
    return 0;
}

int32_t rt_store_cred_set(const uint8_t *target, size_t target_len, const uint8_t *user, size_t user_len,
                          const uint8_t *secret, size_t secret_len) {
    if (user_len > CRED_MAX_USERNAME_LENGTH || target_len == 0 || target_len > CRED_MAX_GENERIC_TARGET_NAME_LENGTH)
        return RT_CRED_FAILED;
    wchar_t *wide_target = to_wide(target, target_len);
    wchar_t *wide_user = to_wide(user, user_len);
    wchar_t comment[] = L"keyring v3.6.3";
    wchar_t blank[] = L"";
    WCHAR blob[CRED_MAX_CREDENTIAL_BLOB_SIZE / sizeof(WCHAR)];
    int chars = 0;
    int32_t rc = RT_CRED_FAILED;
    if (secret_len <= INT_MAX && secret_len) {
        chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)secret, (int)secret_len, blob,
                                    (int)(sizeof blob / sizeof *blob));
    }
    if (wide_target && wide_user && (chars > 0 || secret_len == 0)) {
        CREDENTIALW credential = {0};
        credential.Type = CRED_TYPE_GENERIC;
        credential.TargetName = wide_target;
        credential.Comment = comment;
        credential.CredentialBlobSize = (DWORD)chars * sizeof(WCHAR);
        credential.CredentialBlob = (LPBYTE)blob;
        credential.Persist = CRED_PERSIST_ENTERPRISE;
        credential.TargetAlias = blank;
        credential.UserName = wide_user;
        if (cred_write(&credential)) rc = RT_CRED_OK;
    }
    SecureZeroMemory(blob, sizeof blob);
    free(wide_target);
    free(wide_user);
    return rc;
}

int32_t rt_store_cred_get(const uint8_t *target, size_t target_len, uint8_t *out, size_t cap, uint64_t *out_len) {
    *out_len = 0;
    wchar_t *wide = to_wide(target, target_len);
    if (!wide) return RT_CRED_FAILED;
    BYTE blob[CRED_MAX_CREDENTIAL_BLOB_SIZE];
    DWORD size = 0;
    DWORD error = cred_read(wide, blob, &size);
    free(wide);
    if (error) return error == ERROR_NOT_FOUND ? RT_CRED_NONE : RT_CRED_FAILED;
    int32_t rc = RT_CRED_FAILED;
    if (size == 0) {
        rc = RT_CRED_OK;
    } else if (size % 2 == 0) {
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, (LPCWCH)blob, (int)(size / 2), (char *)out, (int)cap, NULL, NULL);
        if (bytes > 0) {
            *out_len = (uint64_t)bytes;
            rc = RT_CRED_OK;
        }
    }
    SecureZeroMemory(blob, sizeof blob);
    return rc;
}

int32_t rt_store_cred_delete(const uint8_t *target, size_t target_len) {
    wchar_t *wide = to_wide(target, target_len);
    if (!wide) return RT_CRED_FAILED;
    DWORD error = cred_remove(wide);
    free(wide);
    if (!error) return RT_CRED_OK;
    return error == ERROR_NOT_FOUND ? RT_CRED_NONE : RT_CRED_FAILED;
}
