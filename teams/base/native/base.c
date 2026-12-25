// Windows shim of teams.base: files built into the program, process state, and system calls.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define COBJMACROS
#include <windows.h>
#include <bcrypt.h>
#include <dbghelp.h>
#include <initguid.h>
#include <knownfolders.h>
#include <objbase.h>
#include <shlobj.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "crypto/curve25519/internal.h"

// ---- Files built in ----

static const uint8_t f_icon[] = {
#embed "../../ui_kit/native/icon/bloody-teams-256.png"
};
static const uint8_t f_host_page[] = {
#embed "host_page.html"
};
static const uint8_t f_ar[] = {
#embed "../locales/ar.yml"
};
static const uint8_t f_de[] = {
#embed "../locales/de.yml"
};
static const uint8_t f_en[] = {
#embed "../locales/en.yml"
};
static const uint8_t f_es[] = {
#embed "../locales/es.yml"
};
static const uint8_t f_fr[] = {
#embed "../locales/fr.yml"
};
static const uint8_t f_it[] = {
#embed "../locales/it.yml"
};
static const uint8_t f_ja[] = {
#embed "../locales/ja.yml"
};
static const uint8_t f_ko[] = {
#embed "../locales/ko.yml"
};
static const uint8_t f_nl[] = {
#embed "../locales/nl.yml"
};
static const uint8_t f_pl[] = {
#embed "../locales/pl.yml"
};
static const uint8_t f_pt_br[] = {
#embed "../locales/pt-BR.yml"
};
static const uint8_t f_sk[] = {
#embed "../locales/sk.yml"
};
static const uint8_t f_tr[] = {
#embed "../locales/tr.yml"
};
static const uint8_t f_uk[] = {
#embed "../locales/uk.yml"
};
static const uint8_t f_zh_cn[] = {
#embed "../locales/zh-CN.yml"
};
static const uint8_t f_zh_tw[] = {
#embed "../locales/zh-TW.yml"
};

typedef struct {
    const char *name;
    const uint8_t *bytes;
    size_t len;
} File;

#define FILE_OF(name, id) {name, id, sizeof id}

// 0 the icon, 1 the task dialog page, from 2 the catalogs by language code.
static const File g_files[] = {
    FILE_OF("icon", f_icon),   FILE_OF("host_page", f_host_page),
    FILE_OF("ar", f_ar),       FILE_OF("de", f_de),
    FILE_OF("en", f_en),       FILE_OF("es", f_es),
    FILE_OF("fr", f_fr),       FILE_OF("it", f_it),
    FILE_OF("ja", f_ja),       FILE_OF("ko", f_ko),
    FILE_OF("nl", f_nl),       FILE_OF("pl", f_pl),
    FILE_OF("pt-BR", f_pt_br), FILE_OF("sk", f_sk),
    FILE_OF("tr", f_tr),       FILE_OF("uk", f_uk),
    FILE_OF("zh-CN", f_zh_cn), FILE_OF("zh-TW", f_zh_tw),
};

uint32_t rt_base_file_count(void) { return sizeof g_files / sizeof *g_files; }

static uint64_t copy_out(const void *bytes, size_t len, uint8_t *out, size_t cap) {
    if (len <= cap && len) memcpy(out, bytes, len);
    return len;
}

uint64_t rt_base_file_name(uint32_t i, uint8_t *out, size_t cap) {
    return copy_out(g_files[i].name, strlen(g_files[i].name), out, cap);
}
uint64_t rt_base_file_len(uint32_t i) { return g_files[i].len; }
void rt_base_file_copy(uint32_t i, uint8_t *out, size_t cap) { copy_out(g_files[i].bytes, g_files[i].len, out, cap); }

// ---- Text helpers ----

static wchar_t *to_wide(const uint8_t *text, size_t len) {
    if (len > INT_MAX - 1 || (len && memchr(text, 0, len))) return NULL;
    int wide = len ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)len, NULL, 0) : 0;
    if (len && wide == 0) return NULL;
    wchar_t *out = calloc((size_t)wide + 1, sizeof *out);
    if (out && wide) MultiByteToWideChar(CP_UTF8, 0, (const char *)text, (int)len, out, wide);
    return out;
}

// The length in bytes, 0 when it does not fit or is no Unicode text.
static uint64_t from_wide(const wchar_t *text, uint8_t *out, size_t cap) {
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, (char *)out, (int)cap, NULL, NULL);
    return bytes > 0 ? (uint64_t)bytes - 1 : 0;
}

// The path for file calls: absolute and with the prefix that lifts the limit of 260 characters.
static wchar_t *to_path(const uint8_t *text, size_t len) {
    wchar_t *plain = to_wide(text, len);
    if (!plain || !*plain) {
        free(plain);
        return NULL;
    }
    if (wcsncmp(plain, L"\\\\?\\", 4) == 0) return plain;
    DWORD need = GetFullPathNameW(plain, 0, NULL, NULL);
    wchar_t *out = calloc((size_t)need + 16, sizeof *out);
    if (out) {
        bool share = false;
        wchar_t *full = calloc((size_t)need + 1, sizeof *full);
        if (full && GetFullPathNameW(plain, need + 1, full, NULL)) {
            share = full[0] == L'\\' && full[1] == L'\\';
            wcscpy(out, share ? L"\\\\?\\UNC\\" : L"\\\\?\\");
            wcscat(out, share ? full + 2 : full);
        } else {
            free(out);
            out = NULL;
        }
        free(full);
    }
    free(plain);
    return out;
}

// ---- Process state: texts and flags other packages read at any time ----

#define RT_TEXTS 8
static SRWLOCK g_state_lock = SRWLOCK_INIT;
static struct {
    char *text;
    size_t len;
} g_texts[RT_TEXTS];
static volatile LONG64 g_numbers[RT_TEXTS];

// False when `once` is asked for and the slot is already set.
bool rt_base_text_set(uint32_t slot, const uint8_t *text, size_t len, bool once) {
    AcquireSRWLockExclusive(&g_state_lock);
    bool set = !(once && g_texts[slot].text);
    char *copy = set ? malloc(len + 1) : NULL;
    if (copy) {
        if (len) memcpy(copy, text, len);
        free(g_texts[slot].text);
        g_texts[slot].text = copy;
        g_texts[slot].len = len;
    }
    ReleaseSRWLockExclusive(&g_state_lock);
    return copy != NULL;
}

// The length, -1 when it was never set.
int64_t rt_base_text_get(uint32_t slot, uint8_t *out, size_t cap) {
    AcquireSRWLockShared(&g_state_lock);
    int64_t len = g_texts[slot].text ? (int64_t)copy_out(g_texts[slot].text, g_texts[slot].len, out, cap) : -1;
    ReleaseSRWLockShared(&g_state_lock);
    return len;
}

void rt_base_number_set(uint32_t slot, int64_t value) { InterlockedExchange64(&g_numbers[slot], value); }
int64_t rt_base_number_get(uint32_t slot) { return InterlockedCompareExchange64(&g_numbers[slot], 0, 0); }

// ---- System format and language ----

uint64_t rt_base_locale_name(uint8_t *out, size_t cap) {
    wchar_t name[LOCALE_NAME_MAX_LENGTH];
    return GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH) > 0 ? from_wide(name, out, cap) : 0;
}

// A value of the regional format `name`, or of the user's own when `name` is empty.
// `kind`: 0 the first day of the week from Monday as 0, 1 the clock (0 is 12 hours).
uint64_t rt_base_locale_info(const uint8_t *name, size_t name_len, int32_t kind, uint8_t *out, size_t cap) {
    LCTYPE type;
    switch (kind) {
    case 0: type = LOCALE_IFIRSTDAYOFWEEK; break;
    case 1: type = LOCALE_ITIME; break;
    default: return 0;
    }
    wchar_t *wide = name_len > 0 ? to_wide(name, name_len) : NULL;
    if (name_len > 0 && !wide) return 0;
    wchar_t value[8];
    int len = GetLocaleInfoEx(wide ? wide : LOCALE_NAME_USER_DEFAULT, type, value, 8);
    free(wide);
    return len > 0 ? from_wide(value, out, cap) : 0;
}

uint64_t rt_base_ui_language(uint8_t *out, size_t cap) {
    ULONG count = 0, size = 0;
    if (!GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, NULL, &size) || size == 0) return 0;
    wchar_t *names = calloc(size, sizeof *names);
    uint64_t len = 0;
    if (names && GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, names, &size)) len = from_wide(names, out, cap);
    free(names);
    return len;
}

// Milliseconds since the last key or mouse input of the session, -1 when unknown.
int64_t rt_base_idle_ms(void) {
    LASTINPUTINFO info = {.cbSize = sizeof info};
    return GetLastInputInfo(&info) ? (int64_t)(DWORD)(GetTickCount() - info.dwTime) : -1;
}

// Whether `blood test` built this program, see `test_folder` in `teams/store/native/store.c`. `out` gets its folder when given.
static bool is_test_program(wchar_t *out) {
    wchar_t path[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    for (wchar_t *c = path; *c; c++) if (*c == L'/') *c = L'\\';
    wchar_t *end = wcsrchr(path, L'\\');
    if (!end) return false;
    *end = 0;
    const wchar_t *name = wcsrchr(path, L'\\');
    if (!name || wcsncmp(name, L"\\.k2-", 5) != 0 || !wcsstr(name, L".blood-tmp-")) return false;
    if (out) wcscpy_s(out, MAX_PATH, path);
    return true;
}

// 0 the home folder, 1 the Downloads folder, 2 the folder for temporary files. A test program has a Downloads folder of its own.
uint64_t rt_base_folder(int32_t which, uint8_t *out, size_t cap) {
    wchar_t own[MAX_PATH + 32];
    if (which == 1 && is_test_program(own)) {
        wcscat_s(own, MAX_PATH + 32, L"\\Downloads");
        return from_wide(own, out, cap);
    }
    if (which == 2) {
        wchar_t path[MAX_PATH + 2];
        DWORD len = GetTempPathW(MAX_PATH + 2, path);
        if (len == 0 || len > MAX_PATH + 1) return 0;
        if (path[len - 1] == L'\\') path[len - 1] = 0;
        return from_wide(path, out, cap);
    }
    PWSTR path = NULL;
    uint64_t len = 0;
    if (SUCCEEDED(SHGetKnownFolderPath(which == 0 ? &FOLDERID_Profile : &FOLDERID_Downloads, 0, NULL, &path)))
        len = from_wide(path, out, cap);
    CoTaskMemFree(path);
    return len;
}

// ---- Start at sign-in ----

#define RUN_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"

bool rt_base_autostart_get(const uint8_t *name, size_t len) {
    wchar_t *wide = to_wide(name, len);
    bool found = wide && RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, wide, RRF_RT_REG_SZ, NULL, NULL, NULL) == ERROR_SUCCESS;
    free(wide);
    return found;
}

// An empty command deletes the entry. A Win32 error, 0 when it worked. A test program may not touch what starts at a sign-in.
int32_t rt_base_autostart_set(const uint8_t *name, size_t len, const uint8_t *command, size_t command_len) {
    if (is_test_program(NULL)) return ERROR_ACCESS_DENIED;
    wchar_t *wide = to_wide(name, len);
    wchar_t *value = to_wide(command, command_len);
    LSTATUS status = ERROR_INVALID_PARAMETER;
    if (wide && value && *value) {
        status = RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, wide, REG_SZ, value, (DWORD)((wcslen(value) + 1) * sizeof *value));
    } else if (wide && value) {
        status = RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, wide);
        if (status == ERROR_FILE_NOT_FOUND) status = ERROR_SUCCESS;
    }
    free(wide);
    free(value);
    return status;
}

uint64_t rt_base_error_text(int32_t code, uint8_t *out, size_t cap) {
    wchar_t text[256];
    DWORD len = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)code, 0, text, 256, NULL);
    while (len && (text[len - 1] == L'\n' || text[len - 1] == L'\r' || text[len - 1] == L' ')) text[--len] = 0;
    return len ? from_wide(text, out, cap) : 0;
}

// ---- Processes ----

uint32_t rt_base_process_id(void) { return GetCurrentProcessId(); }

uint64_t rt_base_executable(uint8_t *out, size_t cap) {
    wchar_t path[32768];
    DWORD len = GetModuleFileNameW(NULL, path, 32768);
    return len && len < 32768 ? from_wide(path, out, cap) : 0;
}

void rt_base_wait_for_exit(uint32_t process_id, uint32_t timeout_ms) {
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, process_id);
    if (!process) return;
    WaitForSingleObject(process, timeout_ms);
    CloseHandle(process);
}

// Ends at once: unloading the media and browser libraries takes seconds and keeps the database locked.
void rt_base_terminate(void) { TerminateProcess(GetCurrentProcess(), 0); }

static DWORD WINAPI terminate_later(void *delay) {
    Sleep((DWORD)(uintptr_t)delay);
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}

void rt_base_terminate_after(uint32_t ms) {
    HANDLE thread = CreateThread(NULL, 0, terminate_later, (void *)(uintptr_t)ms, 0, NULL);
    if (thread) CloseHandle(thread);
}

// Whether this program was built for ARM. An x64 build on an ARM machine says no.
bool rt_base_arm64(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return true;
#else
    return false;
#endif
}

// Starts a program and does not wait. `command` is the whole command line; a name and value for the
// environment of the new process may be empty. A Win32 error, 0 when it started.
int32_t rt_base_spawn(const uint8_t *command, size_t len, const uint8_t *name, size_t name_len, const uint8_t *value,
                      size_t value_len) {
    wchar_t *line = to_wide(command, len);
    wchar_t *key = to_wide(name, name_len);
    wchar_t *text = to_wide(value, value_len);
    int32_t error = ERROR_INVALID_PARAMETER;
    if (line && key && text) {
        // The child inherits this environment; the lock keeps two starts from mixing their values.
        AcquireSRWLockExclusive(&g_state_lock);
        if (*key) SetEnvironmentVariableW(key, text);
        STARTUPINFOW startup = {.cb = sizeof startup};
        PROCESS_INFORMATION process;
        error = 0;
        if (CreateProcessW(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process)) {
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
        } else {
            error = (int32_t)GetLastError();
        }
        if (*key) SetEnvironmentVariableW(key, NULL);
        ReleaseSRWLockExclusive(&g_state_lock);
    }
    free(line);
    free(key);
    free(text);
    return error;
}

// ---- Files of a download ----

int32_t rt_base_last_error(void) { return (int32_t)GetLastError(); }

static HANDLE open_shared(const uint8_t *path, size_t len) {
    wchar_t *wide = to_path(path, len);
    if (!wide) return INVALID_HANDLE_VALUE;
    HANDLE file = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    free(wide);
    return file;
}

// A handle that keeps the regular file at `path` and its identity (volume, index). 0 without one.
uint64_t rt_base_hold_file(const uint8_t *path, size_t len, uint32_t *volume, uint64_t *index) {
    *volume = 0;
    *index = 0;
    HANDLE file = open_shared(path, len);
    if (file == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileInformationByHandle(file, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(file);
        return 0;
    }
    *volume = info.dwVolumeSerialNumber;
    *index = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
    return (uint64_t)(uintptr_t)file;
}

void rt_base_close(uint64_t handle) {
    if (handle) CloseHandle((HANDLE)(uintptr_t)handle);
}

// The folder itself behind links, with the long path prefix.
uint64_t rt_base_canonical(const uint8_t *path, size_t len, uint8_t *out, size_t cap) {
    wchar_t *wide = to_path(path, len);
    if (!wide) return 0;
    HANDLE file = CreateFileW(wide, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return 0;
    wchar_t name[32768];
    DWORD got = GetFinalPathNameByHandleW(file, name, 32768, FILE_NAME_NORMALIZED);
    CloseHandle(file);
    return got && got < 32768 ? from_wide(name, out, cap) : 0;
}

// Creates a file that must not exist yet, open for this caller alone. 0 on failure.
uint64_t rt_base_create_new(const uint8_t *path, size_t len, int32_t *error) {
    wchar_t *wide = to_path(path, len);
    HANDLE file = INVALID_HANDLE_VALUE;
    *error = ERROR_INVALID_NAME;
    if (wide) {
        file = CreateFileW(wide, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        *error = file == INVALID_HANDLE_VALUE ? (int32_t)GetLastError() : 0;
    }
    free(wide);
    return file == INVALID_HANDLE_VALUE ? 0 : (uint64_t)(uintptr_t)file;
}

// Opens or creates a file that no other process may write. 0 on failure.
uint64_t rt_base_open_exclusive(const uint8_t *path, size_t len, uint64_t *size, int32_t *error) {
    wchar_t *wide = to_path(path, len);
    HANDLE file = INVALID_HANDLE_VALUE;
    *size = 0;
    *error = ERROR_INVALID_NAME;
    if (wide) {
        file = CreateFileW(wide, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
        *error = file == INVALID_HANDLE_VALUE ? (int32_t)GetLastError() : 0;
    }
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER end = {0};
    if (SetFilePointerEx(file, (LARGE_INTEGER){0}, &end, FILE_END)) *size = (uint64_t)end.QuadPart;
    return (uint64_t)(uintptr_t)file;
}

bool rt_base_write(uint64_t handle, const uint8_t *bytes, size_t len) {
    while (len) {
        DWORD part = len > 1u << 20 ? 1u << 20 : (DWORD)len, done = 0;
        if (!WriteFile((HANDLE)(uintptr_t)handle, bytes, part, &done, NULL) || done == 0) return false;
        bytes += done;
        len -= done;
    }
    return true;
}

// Empties the file and goes back to its start.
bool rt_base_truncate(uint64_t handle) {
    HANDLE file = (HANDLE)(uintptr_t)handle;
    return SetFilePointerEx(file, (LARGE_INTEGER){0}, NULL, FILE_BEGIN) && SetEndOfFile(file);
}

// 0 or a Win32 error.
int32_t rt_base_replace(const uint8_t *from, size_t from_len, const uint8_t *to, size_t to_len) {
    wchar_t *a = to_path(from, from_len), *b = to_path(to, to_len);
    int32_t error = ERROR_INVALID_NAME;
    if (a && b) error = MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING) ? 0 : (int32_t)GetLastError();
    free(a);
    free(b);
    return error;
}

int32_t rt_base_delete(const uint8_t *path, size_t len) {
    wchar_t *wide = to_path(path, len);
    int32_t error = wide && DeleteFileW(wide) ? 0 : (int32_t)GetLastError();
    free(wide);
    return error;
}

// Writes the note "from the internet" that Windows and Office look at.
int32_t rt_base_mark_internet(const uint8_t *path, size_t len, const uint8_t *zone, size_t zone_len) {
    wchar_t *wide = to_path(path, len);
    if (!wide) return ERROR_INVALID_NAME;
    size_t chars = wcslen(wide) + sizeof ":Zone.Identifier";
    wchar_t *stream = calloc(chars, sizeof *stream);
    int32_t error = ERROR_NOT_ENOUGH_MEMORY;
    if (stream) {
        wcscpy(stream, wide);
        wcscat(stream, L":Zone.Identifier");
        HANDLE file = CreateFileW(stream, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        error = 0;
        if (file == INVALID_HANDLE_VALUE || !rt_base_write((uint64_t)(uintptr_t)file, zone, zone_len))
            error = (int32_t)GetLastError();
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
    free(stream);
    free(wide);
    return error;
}

// ---- Hashes and signatures ----

static bool hash(LPCWSTR algorithm, const uint8_t *const parts[3], const size_t lens[3], uint8_t *out, ULONG out_len) {
    BCRYPT_ALG_HANDLE provider = NULL;
    BCRYPT_HASH_HANDLE state = NULL;
    bool ok = BCryptOpenAlgorithmProvider(&provider, algorithm, NULL, 0) == 0 &&
              BCryptCreateHash(provider, &state, NULL, 0, NULL, 0, 0) == 0;
    for (int i = 0; ok && i < 3; i++) {
        const uint8_t *at = parts[i];
        size_t left = lens[i];
        while (ok && left) {
            ULONG part = left > 1u << 30 ? 1u << 30 : (ULONG)left;
            ok = BCryptHashData(state, (PUCHAR)at, part, 0) == 0;
            at += part;
            left -= part;
        }
    }
    ok = ok && BCryptFinishHash(state, out, out_len, 0) == 0;
    if (state) BCryptDestroyHash(state);
    if (provider) BCryptCloseAlgorithmProvider(provider, 0);
    return ok;
}

bool rt_base_sha256(const uint8_t *bytes, size_t len, uint8_t *out, size_t cap) {
    return cap == 32 && hash(BCRYPT_SHA256_ALGORITHM, (const uint8_t *const[]){bytes, NULL, NULL}, (const size_t[]){len, 0, 0}, out, 32);
}

// What the curve code of ring needs from outside: 0 when equal, without an early end.
int CRYPTO_memcmp(const void *a, const void *b, size_t len) {
    const uint8_t *x = a, *y = b;
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) diff |= x[i] ^ y[i];
    return diff;
}

int x25519_ge_frombytes_vartime(ge_p3 *h, const uint8_t s[32]);
void x25519_sc_reduce(uint8_t s[64]);
void x25519_fe_invert(fe *out, const fe *z);
void x25519_fe_mul_ttt(fe *h, const fe *f, const fe *g);
void x25519_fe_neg(fe *f);
void x25519_fe_tobytes(uint8_t s[32], const fe *h);
void x25519_ge_double_scalarmult_vartime(ge_p2 *r, const uint8_t *a, const ge_p3 *A, const uint8_t *b);

// Ed25519 as `ring` checks it, with the curve code of `ring` and SHA-512 of the system.
bool rt_base_ed25519_verify(const uint8_t *key, size_t key_len, const uint8_t *message, size_t len, const uint8_t *signature,
                            size_t signature_len) {
    if (key_len != 32 || signature_len != 64) return false;
    // S must be below the order of the group, or one signature would have several forms.
    static const uint8_t order[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                                      0xa2, 0xde, 0xf9, 0xde, 0x14, 0,    0,    0,    0,    0,    0,
                                      0,    0,    0,    0,    0,    0,    0,    0,    0,    0x10};
    bool below = false;
    for (int i = 31; i >= 0 && !below; i--) {
        if (signature[32 + i] > order[i]) return false;
        below = signature[32 + i] < order[i];
    }
    if (!below) return false;
    ge_p3 a;
    if (!x25519_ge_frombytes_vartime(&a, key)) return false;
    x25519_fe_neg(&a.X);
    x25519_fe_neg(&a.T);
    uint8_t digest[64];
    if (!hash(BCRYPT_SHA512_ALGORITHM, (const uint8_t *const[]){signature, key, message}, (const size_t[]){32, 32, len}, digest, 64))
        return false;
    x25519_sc_reduce(digest);
    ge_p2 r;
    x25519_ge_double_scalarmult_vartime(&r, digest, &a, signature + 32);
    fe recip, x, y;
    x25519_fe_invert(&recip, &r.Z);
    x25519_fe_mul_ttt(&x, &r.X, &recip);
    x25519_fe_mul_ttt(&y, &r.Y, &recip);
    uint8_t encoded[32], x_bytes[32];
    x25519_fe_tobytes(encoded, &y);
    x25519_fe_tobytes(x_bytes, &x);
    encoded[31] ^= (uint8_t)((x_bytes[0] & 1) << 7);
    return memcmp(encoded, signature, 32) == 0;
}

// ---- Clipboard ----

static bool clipboard_bytes(const uint8_t *bytes, size_t len, UINT format) {
    HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE, len);
    void *at = global ? GlobalLock(global) : NULL;
    if (at) {
        memcpy(at, bytes, len);
        GlobalUnlock(global);
        if (SetClipboardData(format, global)) return true;
    }
    if (global) GlobalFree(global);
    return false;
}

bool rt_base_clipboard_image(const uint8_t *png, size_t png_len, const uint8_t *dib, size_t dib_len) {
    if (!OpenClipboard(NULL)) return false;
    bool done = EmptyClipboard() && clipboard_bytes(png, png_len, RegisterClipboardFormatW(L"PNG")) &&
                clipboard_bytes(dib, dib_len, CF_DIB);
    CloseClipboard();
    return done;
}

// ---- Dumps of crashes and hangs ----

#define HANG_MS 10000
#define WATCH_MS 1000
#define MAX_DUMPS 5

static wchar_t g_dump_folder[MAX_PATH];
static wchar_t g_crash_log[MAX_PATH];
static char g_build[64];
static volatile LONG64 g_heartbeat;
static volatile LONG g_writing;

// Whether a stall is to be reported: once, when the heartbeat is `threshold` old, and again only after
// the heart beat in between. `age` below 0 means there was no heartbeat yet.
bool rt_base_stall_observe(int64_t threshold, int64_t age, bool *reported) {
    if (age < 0) return false;
    if (age < threshold) {
        *reported = false;
        return false;
    }
    if (*reported) return false;
    *reported = true;
    return true;
}

static void append_crash_log(const char *detail) {
    HANDLE file = CreateFileW(g_crash_log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME now;
    GetSystemTime(&now);
    char line[512];
    int len = snprintf(line, sizeof line, "=== %04u-%02u-%02uT%02u:%02u:%02u.%03u+00:00 build %s %s\n", now.wYear, now.wMonth, now.wDay,
                       now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, g_build, detail);
    DWORD done;
    if (len > 0) WriteFile(file, line, (DWORD)(len < (int)sizeof line ? len : (int)sizeof line - 1), &done, NULL);
    CloseHandle(file);
}

// Deletes the oldest dumps so that at most MAX_DUMPS are left after the next one.
static void prune_dumps(const wchar_t *folder) {
    for (;;) {
        wchar_t pattern[MAX_PATH + 8], oldest[MAX_PATH] = L"";
        FILETIME oldest_time = {0};
        int count = 0;
        swprintf(pattern, MAX_PATH + 8, L"%ls\\*.dmp", folder);
        WIN32_FIND_DATAW found;
        HANDLE search = FindFirstFileW(pattern, &found);
        if (search == INVALID_HANDLE_VALUE) return;
        do {
            count++;
            LONG order = oldest[0] ? CompareFileTime(&found.ftLastWriteTime, &oldest_time) : -1;
            if (order < 0 || (order == 0 && wcscmp(found.cFileName, oldest) < 0)) {
                oldest_time = found.ftLastWriteTime;
                wcscpy(oldest, found.cFileName);
            }
        } while (FindNextFileW(search, &found));
        FindClose(search);
        if (count < MAX_DUMPS) return;
        wchar_t path[MAX_PATH * 2];
        swprintf(path, MAX_PATH * 2, L"%ls\\%ls", folder, oldest);
        if (!DeleteFileW(path)) return;
    }
}

// The rule for the tests: makes room in `folder` as before a dump.
void rt_base_dumps_prune(const uint8_t *folder, size_t len) {
    wchar_t *wide = to_wide(folder, len);
    if (wide && wcslen(wide) < MAX_PATH) prune_dumps(wide);
    free(wide);
}

static bool write_dump(const char *prefix, EXCEPTION_POINTERS *pointers, char *name, size_t cap) {
    if (!g_dump_folder[0] || InterlockedExchange(&g_writing, 1)) return false;
    prune_dumps(g_dump_folder);
    SYSTEMTIME now;
    GetSystemTime(&now);
    snprintf(name, cap, "%s-%04u%02u%02uT%02u%02u%02uZ.dmp", prefix, now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    wchar_t path[MAX_PATH * 2];
    swprintf(path, MAX_PATH * 2, L"%ls\\%hs", g_dump_folder, name);
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    bool ok = false;
    if (file != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION exception = {GetCurrentThreadId(), pointers, FALSE};
        ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
                               MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory,
                               pointers ? &exception : NULL, NULL, NULL);
        CloseHandle(file);
    }
    InterlockedExchange(&g_writing, 0);
    return ok;
}

static LONG WINAPI exception_filter(EXCEPTION_POINTERS *pointers) {
    char name[64], detail[128];
    DWORD code = pointers && pointers->ExceptionRecord ? pointers->ExceptionRecord->ExceptionCode : 0;
    if (write_dump("crash", pointers, name, sizeof name)) {
        snprintf(detail, sizeof detail, "native crash 0x%08lx dump %s", code, name);
        append_crash_log(detail);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void abort_handler(int signal_number) {
    (void)signal_number;
    char name[64], detail[128];
    if (write_dump("abort", NULL, name, sizeof name)) {
        snprintf(detail, sizeof detail, "abort dump %s", name);
        append_crash_log(detail);
    }
    signal(SIGABRT, SIG_DFL);
    abort();
}

static DWORD WINAPI watch_for_hangs(void *unused) {
    (void)unused;
    bool reported = false;
    for (;;) {
        ULONGLONG slept = GetTickCount64();
        Sleep(WATCH_MS);
        ULONGLONG now = GetTickCount64();
        // The machine slept: the old heartbeat says nothing about the app.
        if (now - slept >= HANG_MS) reported = true;
        LONG64 beat = InterlockedCompareExchange64(&g_heartbeat, 0, 0);
        int64_t age = beat ? (int64_t)(now - (ULONGLONG)beat) : -1;
        if (!rt_base_stall_observe(HANG_MS, age, &reported)) continue;
        char name[64], detail[128];
        if (write_dump("hang", NULL, name, sizeof name)) {
            snprintf(detail, sizeof detail, "hang %llds dump %s", (long long)(age / 1000), name);
            append_crash_log(detail);
        }
    }
}

// Only the first call counts.
bool rt_base_dumps_install(const uint8_t *folder, size_t len, const uint8_t *log, size_t log_len, const uint8_t *build, size_t build_len) {
    static volatile LONG installed;
    wchar_t *wide = to_wide(folder, len), *wide_log = to_wide(log, log_len);
    bool fits = wide && wide_log && wcslen(wide) < MAX_PATH && wcslen(wide_log) < MAX_PATH;
    bool first = fits && !InterlockedExchange(&installed, 1);
    if (first) {
        wcscpy(g_crash_log, wide_log);
        if (build_len >= sizeof g_build) build_len = sizeof g_build - 1;
        if (build_len) memcpy(g_build, build, build_len);
        wcscpy(g_dump_folder, wide);
        SetUnhandledExceptionFilter(exception_filter);
        signal(SIGABRT, abort_handler);
        HANDLE thread = CreateThread(NULL, 0, watch_for_hangs, NULL, 0, NULL);
        if (thread) CloseHandle(thread);
    }
    free(wide);
    free(wide_log);
    return first;
}

void rt_base_heartbeat(void) { InterlockedExchange64(&g_heartbeat, (LONG64)GetTickCount64()); }

// ---- The text of a trap ----
//
// A trap of Blood writes one line and the return addresses to standard error and ends the process at once:
// no filter, signal or exit handler of this file runs. A program with a window has no standard error, so it
// gets a file, and the next start moves what is in it to the crash log.

#define TRAP_MARK "blood trap: "
#define TRAP_CAP 16384

// Takes the text of the last run out of `path`, adds it to `log` and gives the empty file, or 0 when another
// process of the app has it. Close it with rt_base_trap_file_close.
int64_t rt_base_trap_file_open(const uint8_t *path, size_t len, const uint8_t *log, size_t log_len, const uint8_t *build, size_t build_len) {
    wchar_t *wide = to_wide(path, len), *wide_log = to_wide(log, log_len);
    HANDLE file = wide && wide_log ? CreateFileW(wide, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
    if (file != INVALID_HANDLE_VALUE) {
        static char text[TRAP_CAP + 1];
        DWORD got = 0, done;
        FILETIME written;
        SYSTEMTIME at;
        bool timed = GetFileTime(file, NULL, NULL, &written) && FileTimeToSystemTime(&written, &at);
        if (!ReadFile(file, text, TRAP_CAP, &got, NULL)) got = 0;
        text[got] = 0;
        char *trap = strstr(text, TRAP_MARK);
        char *end = strchr(text, '\n');
        HANDLE out = trap && end && timed ? CreateFileW(wide_log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
        if (out != INVALID_HANDLE_VALUE) {
            char head[64];
            int size = snprintf(head, sizeof head, "=== %04u-%02u-%02uT%02u:%02u:%02u.%03u+00:00 ", at.wYear, at.wMonth, at.wDay, at.wHour, at.wMinute, at.wSecond, at.wMilliseconds);
            WriteFile(out, head, (DWORD)size, &done, NULL);
            WriteFile(out, text, (DWORD)(end + 1 - text), &done, NULL);
            WriteFile(out, trap, (DWORD)(text + got - trap), &done, NULL);
            CloseHandle(out);
        }
        SetFilePointer(file, 0, NULL, FILE_BEGIN);
        SetEndOfFile(file);
        // The addresses of a trap mean something only with the place of the program.
        int size = snprintf(text, TRAP_CAP, "build %.*s program at %p\n", (int)(build_len > 64 ? 64 : build_len), (const char *)build, (void *)GetModuleHandleW(NULL));
        WriteFile(file, text, (DWORD)size, &done, NULL);
    }
    free(wide);
    free(wide_log);
    return file == INVALID_HANDLE_VALUE ? 0 : (int64_t)(intptr_t)file;
}

void rt_base_trap_file_close(int64_t file) { if (file) CloseHandle((HANDLE)(intptr_t)file); }

// False for a program that was started from a console or with its output redirected.
bool rt_base_lacks_stderr(void) {
    HANDLE now = GetStdHandle(STD_ERROR_HANDLE);
    return !now || now == INVALID_HANDLE_VALUE || GetFileType(now) == FILE_TYPE_UNKNOWN;
}

// Traps write to `file` from now on.
void rt_base_trap_file_use(int64_t file) { SetStdHandle(STD_ERROR_HANDLE, (HANDLE)(intptr_t)file); }
