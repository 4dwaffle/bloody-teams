// Loads the libwebrtc library and forwards every function of rt_media_api.h to it.
//
// The library is loaded on demand, so a program without it still starts. See webrtc/build.ps1 and webrtc/build.sh for
// why it is a library of its own at all.
#include "library.h"
#include "rt_media_api.h"

#define LIBRARY LIBRARY_FILE("rt_media_webrtc")

typedef const RtMediaTable *(*TableFn)(uint32_t abi, uint64_t size);

static pf_lock g_lock = PF_LOCK_INIT;
static const RtMediaTable *volatile g_table;
static char g_folder[PATH_ROOM];

static int32_t use(library module) {
  if (!module) return RT_NO_LIBRARY;
  TableFn table = (TableFn)library_symbol(module, "rt_media_webrtc_table");
  const RtMediaTable *found = table ? table(RT_MEDIA_ABI, sizeof(RtMediaTable)) : NULL;
  if (!found) {
    library_close(module);
    return RT_REFUSED;  // another version of the library
  }
  g_table = found;
  return RT_OK;
}

// An empty path means the directory of the running program. RT_OK when a library is loaded
// already: it stays for the life of the process, its threads could not survive an unload.
int32_t rt_media_load(const uint8_t *path, size_t path_len) {
  int32_t result = RT_OK;
  pf_enter(&g_lock);
  if (!g_table) {
    char full[PATH_ROOM];
    pf_text(path, path_len, full, sizeof full);
    if (!path_len) {
      result = use(library_beside_program(LIBRARY));
    } else {
      result = path_len < sizeof full && is_full_path(full) ? use(library_open(full)) : RT_REFUSED;
      if (result == RT_OK && cut_last(full)) memcpy(g_folder, full, strlen(full) + 1);
    }
  }
  pf_leave(&g_lock);
  return result;
}

// The folder of a library that was not loaded from beside the program, else empty. Other libraries of the same build
// are there too.
void rt_media_library_folder(char *out, size_t room) {
  pf_enter(&g_lock);
  snprintf(out, room, "%s", g_folder);
  pf_leave(&g_lock);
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

// Where the build script puts the library, found from the working directory of `blood test`. For tests
// only: rt_media_load never looks there by itself.
uint64_t rt_media_build_output(uint8_t *out, size_t cap) {
  char folder[PATH_ROOM], path[PATH_ROOM + 80];
  if (!working_folder(folder, sizeof folder)) return 0;
  do {
    static const char *const places[] = {"teams/media/native/out", "native/out"};
    for (int i = 0; i < 2; ++i) {
      snprintf(path, sizeof path, "%s/%s/%s", folder, places[i], LIBRARY);
      if (!file_exists(path)) continue;
      const size_t len = strlen(path);
      if (len > cap) return 0;
      memcpy(out, path, len);
      return len;
    }
  } while (cut_last(folder));
  return 0;
}
