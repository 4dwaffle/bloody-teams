// What the app's own C code may ask of a window on Linux (bloody-teams patch, see vendor/PATCH.md). `host` is what
// blood_ui_native_window answers. Only from the thread of the window, except where it says otherwise.
#pragma once
#include <stdint.h>

// Puts a panel at x, y of the desktop, in points of the screens, and gives it this size. 0 where the compositor places
// windows itself: a normal window on Wayland, or a panel without layer shell.
uint64_t blood_linux_window_place(uint64_t host, int32_t x, int32_t y, int32_t w, int32_t h);
// Where the window lies, as far as it is known: x, y, width and height in the same points.
uint64_t blood_linux_window_rect(uint64_t host, int32_t out[4]);
// The screen the window is on: x, y, width and height, and the scale in thousandths.
uint64_t blood_linux_window_screen(uint64_t host, int32_t out[5]);
uint64_t blood_linux_window_pointer_over(uint64_t host);
// Shows a window without giving it the keyboard.
uint64_t blood_linux_window_show(uint64_t host, uint64_t visible);
// Gives a panel that opened without the keyboard the keyboard, or takes it away again.
uint64_t blood_linux_window_keyboard(uint64_t host, uint64_t on);
// The icon of the window, straight BGRA. 0 on Wayland, where it is that of the program's .desktop file.
uint64_t blood_linux_window_icon(uint64_t host, const uint8_t *bgra, uint32_t size);
// The visible windows, one per line: `host TAB top TAB title`. Answers the length, copied when it fits.
uint64_t blood_linux_own_windows(char *out, uint64_t cap);
// The window's name for desktop portals ("wayland:.." or "x11:.."), ended by NUL; 0 when it has none. From any thread.
uint64_t blood_linux_window_parent(uint64_t host, char *out, uint64_t cap);
// The window with the keyboard, or else any: 0 without one. From any thread.
uint64_t blood_linux_front_window(void);
// The token the desktop gave with a click on a notification or the tray, for the next window that is raised. From any thread.
void blood_linux_activation_token(const char *token);
