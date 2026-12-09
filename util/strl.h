#ifndef UTIL_STRL_H
#define UTIL_STRL_H
#include <string.h>

// strlcpy/strlcat: Darwin and musl have them, glibc only from 2.38.
#if defined(__GLIBC__) && (__GLIBC__ < 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ < 38))
static inline size_t ish_strlcpy(char *dst, const char *src, size_t size) {
    size_t len = strlen(src);
    if (size > 0) {
        size_t n = len < size - 1 ? len : size - 1;
        memcpy(dst, src, n);
        dst[n] = '\0';
    }
    return len;
}
static inline size_t ish_strlcat(char *dst, const char *src, size_t size) {
    size_t have = strnlen(dst, size);
    if (have == size)
        return size + strlen(src);
    return have + ish_strlcpy(dst + have, src, size - have);
}
#define strlcpy ish_strlcpy
#define strlcat ish_strlcat
#endif

#endif
