// What only Linux has for teams.base: the formats of the user, the start at sign-in and the clipboard. The idle time is in `idle.c`.
#include <errno.h>
#include <fcntl.h>
#include <langinfo.h>
#include <limits.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../posix/posix.h"

const char *rt_store_test_folder(void);

// ---- Formats and language ----

static const char *variable(const char *category) {
    const char *names[] = {"LC_ALL", category, "LANG"};
    for (int i = 0; i < 3; i++) {
        const char *value = getenv(names[i]);
        if (value && *value) return value;
    }
    return NULL;
}

// `cs_CZ.UTF-8@euro` as `cs-CZ`. Nothing for the format of no country.
static uint64_t give_locale(const char *value, uint8_t *out, size_t cap) {
    char name[64];
    size_t len = value ? strcspn(value, ".@:") : 0;
    if (len == 0 || len >= sizeof name) return 0;
    memcpy(name, value, len);
    name[len] = 0;
    if (strcmp(name, "C") == 0 || strcmp(name, "POSIX") == 0) return 0;
    for (char *c = name; *c; c++) if (*c == '_') *c = '-';
    return rt_base_give(name, out, cap);
}

uint64_t rt_base_locale_name(uint8_t *out, size_t cap) { return give_locale(variable("LC_TIME"), out, cap); }

uint64_t rt_base_ui_language(uint8_t *out, size_t cap) {
    const char *first = getenv("LANGUAGE");
    uint64_t len = first ? give_locale(first, out, cap) : 0;
    return len ? len : give_locale(variable("LC_MESSAGES"), out, cap);
}

// Where the week does not begin on a Monday (CLDR), and where people read the clock with 12 hours. For the regions whose locale is not
// installed: most computers have only their own.
static const char SUNDAY[] = "AG AS BD BR BS BT BW BZ CA CO DM DO ET GT GU HK HN ID IL IN JM JP KE KH KR LA MH MM MO MT MX MZ NI NP PA PE PH PK PR PT PY SA SG SV TH TT TW UM US VE VI WS YE ZA ZW";
static const char SATURDAY[] = "AE AF BH DJ DZ EG IQ IR JO KW LY OM QA SD SY";
static const char TWELVE[] = "AE AU BD BH CA CO DO DZ EG GH HK HN IN IQ JO KR KW LB LK LY MY NI NP NZ OM PA PH PK PR QA SA SD SG SV SY TW US VE YE";

static bool in_list(const char *list, const char *country) {
    for (const char *at = list; (at = strstr(at, country)); at += 2) if (at == list || at[-1] == ' ') return true;
    return false;
}

// The answer for `cs_CZ`; nothing for a text that is no such name.
static const char *known(const char *name, int32_t kind) {
    const char *country = strchr(name, '_');
    size_t len = country ? (size_t)(country - name) : 0;
    if ((len != 2 && len != 3) || strlen(country + 1) != 2) return NULL;
    for (const char *c = name; *c; c++) if (c != country && !(c < country ? *c >= 'a' && *c <= 'z' : *c >= 'A' && *c <= 'Z')) return NULL;
    if (kind == 0) return strcmp(country + 1, "MV") == 0 ? "4" : in_list(SATURDAY, country + 1) ? "5" : in_list(SUNDAY, country + 1) ? "6" : "0";
    return kind == 1 ? in_list(TWELVE, country + 1) ? "0" : "1" : NULL;
}

// A value of the regional format `name`, or of the user's own when `name` is empty.
// `kind`: 0 the first day of the week from Monday as 0, 1 the clock (0 is 12 hours).
uint64_t rt_base_locale_info(const uint8_t *name, size_t name_len, int32_t kind, uint8_t *out, size_t cap) {
    if (name_len) {
        char wanted[64];
        if (!rt_base_name(name, name_len, wanted, sizeof wanted)) return 0;
        for (char *c = wanted; *c; c++) if (*c == '-') *c = '_';
        const char *answer = known(wanted, kind);
        return answer ? rt_base_give(answer, out, cap) : 0;
    } else {
        const char *own = variable("LC_TIME");
        if (!own || strcmp(own, "C") == 0 || strcmp(own, "POSIX") == 0 || strncmp(own, "C.", 2) == 0) return 0;
    }
    locale_t locale = newlocale(LC_TIME_MASK, "", NULL);
    if (!locale) return 0;
    const char *answer = NULL;
    char day[2] = {0};
    if (kind == 0) {
        // The week of the locale begins at this date, a Sunday or a Monday, and the first day is counted from there.
        uint32_t origin = (uint32_t)(uintptr_t)nl_langinfo_l(_NL_TIME_WEEK_1STDAY, locale);
        int first = *nl_langinfo_l(_NL_TIME_FIRST_WEEKDAY, locale);
        if (first >= 1 && first <= 7) {
            day[0] = (char)('0' + (first - 1 + (origin == 19971201 ? 0 : 6)) % 7);
            answer = day;
        }
    } else if (kind == 1) {
        const char *time = nl_langinfo_l(T_FMT, locale);
        answer = strstr(time, "%r") || strstr(time, "%p") || strstr(time, "%P") || strstr(time, "%I") || strstr(time, "%l") ? "0" : "1";
    }
    uint64_t len = answer ? rt_base_give(answer, out, cap) : 0;
    freelocale(locale);
    return len;
}

// ---- Start at sign-in ----

static bool entry_path(const uint8_t *name, size_t len, char out[PATH_MAX], bool make) {
    char text[200], folder[PATH_MAX];
    if (!len || !rt_base_name(name, len, text, sizeof text) || strchr(text, '/')) return false;
    const char *config = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    int size = config && *config == '/' ? snprintf(folder, sizeof folder, "%s", config) : home && *home == '/' ? snprintf(folder, sizeof folder, "%s/.config", home) : -1;
    if (size <= 0 || (size_t)size + sizeof "/autostart/.desktop" + len >= PATH_MAX) return false;
    if (make) mkdir(folder, 0700);
    strcat(folder, "/autostart");
    if (make) mkdir(folder, 0755);
    snprintf(out, PATH_MAX, "%.3800s/%s.desktop", folder, text);
    return true;
}

bool rt_base_autostart_get(const uint8_t *name, size_t len) {
    char path[PATH_MAX];
    return entry_path(name, len, path, false) && access(path, F_OK) == 0;
}

// An argument as the desktop entry specification wants it in `Exec`: quoted for the command, then escaped for the file.
static void put_argument(FILE *file, const char *argument) {
    fputs(" \"", file);
    for (const char *c = argument; *c; c++) {
        if (*c == '\\') fputs("\\\\\\\\", file);
        else if (*c == '"' || *c == '`' || *c == '$') fprintf(file, "\\\\%c", *c);
        else if (*c == '%') fputs("%%", file);
        else fputc(*c, file);
    }
    fputc('"', file);
}

// An empty command deletes the entry. 0 when it worked, else `errno`. A test program may not touch what starts at a sign-in.
int32_t rt_base_autostart_set(const uint8_t *name, size_t len, const uint8_t *command, size_t command_len) {
    if (*rt_store_test_folder()) return EACCES;
    char path[PATH_MAX], line[8192], parts[8192], *arguments[64];
    if (!entry_path(name, len, path, command_len > 0)) return EINVAL;
    if (command_len == 0) return unlink(path) == 0 || errno == ENOENT ? 0 : errno;
    if (!rt_base_name(command, command_len, line, sizeof line - 1) || strchr(line, '\n')) return EINVAL;
    int count = rt_base_split_command(line, parts, arguments, 64);
    if (count <= 0) return EINVAL;
    FILE *file = fopen(path, "we");
    if (!file) return errno;
    fprintf(file, "[Desktop Entry]\nType=Application\nName=%.*s\nIcon=bloody-teams\nTerminal=false\nExec=", (int)len, (const char *)name);
    for (int i = 0; i < count; i++) put_argument(file, arguments[i]);
    fputc('\n', file);
    bool written = !ferror(file);
    return fclose(file) == 0 && written ? 0 : EIO;
}

// ---- Clipboard ----

// Of the window's host in `vendor/ui/linux`. A program without a window has none.
typedef struct {
    const char *mime;
    const uint8_t *data;
    uint64_t len;
} ClipItem;
__attribute__((weak)) uint64_t blood_linux_clip_set(const ClipItem *items, uint32_t n);

bool rt_base_clipboard_image(const uint8_t *png, size_t png_len, const uint8_t *dib, size_t dib_len) {
    (void)dib, (void)dib_len;  // only Windows programs ask for that form
    ClipItem item = {"image/png", png, png_len};
    return blood_linux_clip_set && blood_linux_clip_set(&item, 1) == 1;
}
