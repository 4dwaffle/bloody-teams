// What the shims of teams.base for macOS and Linux share.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Copies the text without its zero and gives its length, 0 when it does not fit.
uint64_t rt_base_give(const char *text, uint8_t *out, size_t cap);

// A text with a zero at its end. False when it does not fit or holds a zero itself.
bool rt_base_name(const uint8_t *text, size_t len, char *out, size_t cap);

// Takes a command line apart; `out` needs a byte more than `line` for each argument. The count, -1 when there are too many.
int rt_base_split_command(const char *line, char *out, char **arguments, int cap);
