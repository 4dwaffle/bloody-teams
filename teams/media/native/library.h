// Shared libraries that are loaded while the program runs. Always by a full path, so a file planted in the working
// directory or on the search path is never picked up. Paths are UTF-8.
#pragma once

#include "platform.h"
#include <stdio.h>

#define PATH_ROOM 3600

#ifdef _WIN32

#define LIBRARY_FILE(name) name ".dll"
typedef HMODULE library;

PF_UNUSED library library_open(const char *path) {
    WCHAR wide[1200];
    pf_widen(path, wide, 1200);
    // LoadLibraryEx needs a drive path with backslashes for these search flags.
    for (WCHAR *p = wide; *p; p++) if (*p == L'/') *p = L'\\';
    const int absolute = (wide[0] && wide[1] == L':' && wide[2] == L'\\' && wide[3]) || (wide[0] == L'\\' && wide[1] == L'\\' && wide[2]);
    return absolute ? LoadLibraryExW(wide, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32) : NULL;
}
PF_UNUSED void *library_symbol(library l, const char *name) { return (void *)GetProcAddress(l, name); }
PF_UNUSED void library_close(library l) { FreeLibrary(l); }
PF_UNUSED int is_full_path(const char *path) {
    const int slash = path[0] && path[1] && (path[2] == '\\' || path[2] == '/');
    return (slash && path[1] == ':') || ((path[0] == '\\' || path[0] == '/') && (path[1] == '\\' || path[1] == '/'));
}
PF_UNUSED int file_exists(const char *path) {
    WCHAR wide[1200];
    pf_widen(path, wide, 1200);
    return wide[0] && GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES;
}
PF_UNUSED int working_folder(char *out, size_t room) {
    WCHAR wide[1024];
    const DWORD n = GetCurrentDirectoryW(1024, wide);
    return n && n < 1000 && pf_narrow(wide, out, (int)room);
}
static int program_path(char *out, size_t room) {
    WCHAR wide[1024];
    const DWORD n = GetModuleFileNameW(NULL, wide, 1024);
    return n && n < 1000 && pf_narrow(wide, out, (int)room);
}
#define SEPARATORS "\\/"

#else

#include <dlfcn.h>
#include <limits.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#define LIBRARY_FILE(name) "lib" name ".dylib"
#else
#define LIBRARY_FILE(name) "lib" name ".so"
#endif
typedef void *library;

PF_UNUSED library library_open(const char *path) { return path[0] == '/' ? dlopen(path, RTLD_NOW | RTLD_LOCAL) : NULL; }
PF_UNUSED void *library_symbol(library l, const char *name) { return dlsym(l, name); }
PF_UNUSED void library_close(library l) { dlclose(l); }
PF_UNUSED int is_full_path(const char *path) { return path[0] == '/' && path[1]; }
PF_UNUSED int file_exists(const char *path) { return access(path, F_OK) == 0; }
PF_UNUSED int working_folder(char *out, size_t room) { return getcwd(out, room) != NULL; }
// Without links: a link in a folder of programs leads to the folder with the libraries.
static int program_path(char *out, size_t room) {
    char found[PATH_MAX], real[PATH_MAX];
#ifdef __APPLE__
    uint32_t size = sizeof found;
    if (_NSGetExecutablePath(found, &size)) return 0;
#else
    const ssize_t n = readlink("/proc/self/exe", found, sizeof found - 1);
    if (n <= 0) return 0;
    found[n] = 0;
#endif
    if (!realpath(found, real) || strlen(real) >= room) return 0;
    strcpy(out, real);
    return 1;
}
#define SEPARATORS "/"

#endif

// Cuts the last part of a path. 0 when there is none.
static int cut_last(char *path) {
    char *last = NULL;
    for (char *p = path; *p; p++) if (strchr(SEPARATORS, *p)) last = p;
    if (!last) return 0;
    *last = 0;
    return 1;
}
// Opens a library beside the running program. In a Mac bundle that is the folder for frameworks.
PF_UNUSED library library_beside_program(const char *file) {
    char folder[PATH_ROOM], path[PATH_ROOM + 80];
    if (!program_path(folder, sizeof folder) || !cut_last(folder)) return NULL;
    snprintf(path, sizeof path, "%s/%s", folder, file);
#ifdef __APPLE__
    if (!file_exists(path)) snprintf(path, sizeof path, "%s/../Frameworks/%s", folder, file);
#endif
    return library_open(path);
}
