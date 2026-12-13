/* Shared helpers for the libFuzzer targets (server/tests/fuzz). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* The input as a NUL-terminated string (inputs may contain NULs: the string stops there). */
static inline char *fz_str(const uint8_t *data, size_t size) {
    char *s = malloc(size + 1);
    if (!s) abort();
    if (size) memcpy(s, data, size);
    s[size] = 0;
    return s;
}

/* Splits the input at the first byte 0x00 into two strings (the second is "" without one). */
static inline void fz_split(const uint8_t *data, size_t size, char **a, char **b) {
    const uint8_t *z = memchr(data, 0, size);
    size_t n = z ? (size_t)(z - data) : size;
    *a = fz_str(data, n);
    *b = z ? fz_str(z + 1, size - n - 1) : fz_str(NULL, 0);
}
