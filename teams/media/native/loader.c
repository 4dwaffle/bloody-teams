// Loads rt_media_webrtc.dll and forwards every function of rt_media_api.h to it.
//
// The library is loaded on demand and by its full path only, so a program without it still starts
// and a DLL planted in the working directory or on PATH is never picked up. See webrtc/build.ps1
// for why it is a DLL at all.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "rt_media_api.h"

typedef const RtMediaTable *(*TableFn)(uint32_t abi, uint64_t size);

static SRWLOCK g_lock = SRWLOCK_INIT;
static const RtMediaTable *volatile g_table;

static int32_t load_from(const wchar_t *path) {
  HMODULE module = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!module) return RT_NO_LIBRARY;
  TableFn table = (TableFn)(void *)GetProcAddress(module, "rt_media_webrtc_table");
  const RtMediaTable *found = table ? table(RT_MEDIA_ABI, sizeof(RtMediaTable)) : NULL;
  if (!found) {
    FreeLibrary(module);
    return RT_REFUSED;  // another version of the library
  }
  g_table = found;
  return RT_OK;
}

static int32_t load_beside_program(void) {
  wchar_t path[1024];
  const DWORD n = GetModuleFileNameW(NULL, path, 1024);
  if (!n || n >= 1000) return RT_NO_LIBRARY;
  wchar_t *name = wcsrchr(path, L'\\');
  if (!name) return RT_NO_LIBRARY;
  wcscpy_s(name + 1, 1024 - (size_t)(name + 1 - path), L"rt_media_webrtc.dll");
  return load_from(path);
}

// An empty path means the directory of the running program. RT_OK when a library is loaded
// already: it stays for the life of the process, its threads could not survive an unload.
int32_t rt_media_load(const uint8_t *path, size_t path_len) {
  int32_t result = RT_OK;
  AcquireSRWLockExclusive(&g_lock);
  if (!g_table) {
    wchar_t wide[1024];
    if (!path_len) {
      result = load_beside_program();
    } else {
      const int n = path_len < 1000 ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)path,
                                                          (int)path_len, wide, 1023)
                                    : 0;
      wide[n > 0 ? n : 0] = 0;
      // LoadLibraryEx needs a drive path with backslashes for these search flags.
      for (int i = 0; i < n; ++i)
        if (wide[i] == L'/') wide[i] = L'\\';
      const int absolute = n > 3 && ((wide[1] == L':' && wide[2] == L'\\') || (wide[0] == L'\\' && wide[1] == L'\\'));
      result = absolute ? load_from(wide) : RT_REFUSED;
    }
  }
  ReleaseSRWLockExclusive(&g_lock);
  return result;
}

#define NONE_int32_t RT_NO_LIBRARY
#define NONE_uint64_t 0
#define X(ret, name, params, args)               \
  ret rt_media_##name params {                   \
    const RtMediaTable *table = g_table;         \
    return table ? table->name args : NONE_##ret; \
  }
RT_MEDIA_FUNCTIONS(X)
#undef X

// Where build.ps1 puts the library, found from the working directory of `blood test`. For tests
// only: rt_media_load never looks there by itself.
uint64_t rt_media_build_output(uint8_t *out, size_t cap) {
  wchar_t dir[1024], path[1200];
  char utf8[3600];
  DWORD n = GetCurrentDirectoryW(1024, dir);
  if (!n || n >= 1000) return 0;
  for (;;) {
    static const wchar_t *const places[] = {L"\\teams\\media\\native\\out\\rt_media_webrtc.dll",
                                            L"\\native\\out\\rt_media_webrtc.dll"};
    for (int i = 0; i < 2; ++i) {
      _snwprintf_s(path, 1200, _TRUNCATE, L"%s%s", dir, places[i]);
      if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) continue;
      const int len = WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, sizeof(utf8), NULL, NULL) - 1;
      if (len <= 0 || (size_t)len > cap) return 0;
      memcpy(out, utf8, (size_t)len);
      return (uint64_t)len;
    }
    wchar_t *up = wcsrchr(dir, L'\\');
    if (!up) return 0;
    *up = 0;
  }
}
