// The dialog of macOS and Linux to choose a folder or a file, which `ui.desktop` has. Exported names start with `rt_agents_ui_`.
#include <stdint.h>
#include <string.h>

#include "../../../vendor/ui/desktop/desktop_abi.h"

// Writes the chosen path as UTF-8 and returns its length; 0 when nothing was chosen, -1 on an error.
int64_t rt_agents_ui_pick(uint32_t folders, uint8_t *out, size_t capacity) {
    static const uint8_t none[1];
    uint64_t token = 0, len = 0;
    int32_t error = blood_ui_desktop_open_files(none, 0, none, 0, none, 0, none, 0, folders ? BLOOD_DESKTOP_OPEN_DIRS : BLOOD_DESKTOP_OPEN_FILES, &token, &len);
    if (error != BLOOD_DESKTOP_OK) return -1;
    if (!token) return 0;
    int64_t length = -1;
    if (len <= capacity && blood_ui_desktop_result_copy(token, out, len) == len) {
        // The paths are apart by zeros; one was asked for.
        const uint8_t *end = memchr(out, 0, len);
        length = end ? end - out : (int64_t)len;
    }
    blood_ui_desktop_result_free(token);
    return length;
}
