/* C99 printf length modifiers for the PS3's newlib.
 *
 * ps3toolchain builds newlib 1.20 without its C99 I/O formats, so "%zu" prints "zu" and
 * leaves the size_t argument unread: every later conversion then reads the wrong argument,
 * and a following "%s" dereferences an integer (the first frontend launch log did exactly
 * that and killed the game thread). The PS3 link wraps the printf family (-Wl,--wrap, see
 * CMakeLists.txt) through these functions, which rewrite the z, t and j length modifiers to
 * l before handing the format to newlib. On this LP64 target size_t, ptrdiff_t and
 * intmax_t are all 64-bit long, so the rewritten conversion reads the identical argument. */
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(size_t) == sizeof(long) && sizeof(ptrdiff_t) == sizeof(long), "PS3 PPU is LP64");

int __real_vsnprintf(char*, size_t, const char*, va_list);
int __real_vsprintf(char*, const char*, va_list);
int __real_vfprintf(FILE*, const char*, va_list);

/* Returns fmt itself when nothing needs rewriting, else a rewritten copy in local (or on
 * the heap when it does not fit; *owned is then set and the caller frees it). */
static const char* c99_format(const char* fmt, char* local, size_t capacity, char** owned)
{
    *owned = NULL;
    if (!fmt) return fmt;
    int needed = 0;
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') continue;
        ++p;
        if (*p == '%') continue;
        while (*p && strchr("-+ #0123456789.*", *p)) ++p;
        if (*p == 'z' || *p == 't' || *p == 'j') { needed = 1; break; }
        if (!*p) break;
    }
    if (!needed) return fmt;
    const size_t length = strlen(fmt) + 1;
    char* out = local;
    if (length > capacity) {
        out = (char*)malloc(length);
        if (!out) return fmt;
        *owned = out;
    }
    memcpy(out, fmt, length);
    for (char* p = out; *p; ++p) {
        if (*p != '%') continue;
        ++p;
        if (*p == '%') continue;
        while (*p && strchr("-+ #0123456789.*", *p)) ++p;
        if (*p == 'z' || *p == 't' || *p == 'j') *p = 'l';
        if (!*p) break;
    }
    return out;
}

#define WITH_FORMAT(call)                                                     \
    char local[512];                                                          \
    char* owned;                                                              \
    const char* fixed = c99_format(fmt, local, sizeof(local), &owned);        \
    const int result = (call);                                                \
    free(owned);                                                              \
    return result

int __wrap_vsnprintf(char* buffer, size_t size, const char* fmt, va_list args)
{
    WITH_FORMAT(__real_vsnprintf(buffer, size, fixed, args));
}

int __wrap_vsprintf(char* buffer, const char* fmt, va_list args)
{
    WITH_FORMAT(__real_vsprintf(buffer, fixed, args));
}

int __wrap_vfprintf(FILE* file, const char* fmt, va_list args)
{
    WITH_FORMAT(__real_vfprintf(file, fixed, args));
}

int __wrap_vprintf(const char* fmt, va_list args) { return __wrap_vfprintf(stdout, fmt, args); }

int __wrap_snprintf(char* buffer, size_t size, const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    const int result = __wrap_vsnprintf(buffer, size, fmt, args);
    va_end(args);
    return result;
}

int __wrap_sprintf(char* buffer, const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    const int result = __wrap_vsprintf(buffer, fmt, args);
    va_end(args);
    return result;
}

int __wrap_fprintf(FILE* file, const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    const int result = __wrap_vfprintf(file, fmt, args);
    va_end(args);
    return result;
}

int __wrap_printf(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    const int result = __wrap_vfprintf(stdout, fmt, args);
    va_end(args);
    return result;
}
