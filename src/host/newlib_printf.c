/* C99 printf length modifiers for newlib builds without them (PS3 and PS Vita).
 *
 * ps3toolchain (newlib 1.20) and VitaSDK both build newlib without its C99 I/O formats, so
 * "%zu" prints "zu" and leaves the size_t argument unread: every later conversion then reads
 * the wrong argument, and a following "%s" dereferences an integer. The first PS3 frontend
 * launch log killed the game thread that way, and the first boot on a real Vita crashed in
 * strlen under vfprintf the same way. Both links wrap the printf family (-Wl,--wrap, see
 * CMakeLists.txt) through these functions, which rewrite the z and t length modifiers to l
 * (size_t and ptrdiff_t have the size of long on both targets: 64-bit on the LP64 PPU, 32-bit
 * on the ILP32 ARM) and j to the modifier of intmax_t's size, before handing the format to
 * newlib. Each rewritten conversion reads the identical argument. */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(size_t) == sizeof(long) && sizeof(ptrdiff_t) == sizeof(long),
               "size_t and ptrdiff_t are long-sized");
_Static_assert(sizeof(intmax_t) == sizeof(long) || sizeof(intmax_t) == sizeof(long long),
               "intmax_t is long or long long");
#define INTMAX_IS_LONG (sizeof(intmax_t) == sizeof(long))

int __real_vsnprintf(char*, size_t, const char*, va_list);
int __real_vsprintf(char*, const char*, va_list);
int __real_vfprintf(FILE*, const char*, va_list);

/* Returns fmt itself when nothing needs rewriting, else a rewritten copy in local (or on
 * the heap when it does not fit; *owned is then set and the caller frees it). */
static const char* c99_format(const char* fmt, char* local, size_t capacity, char** owned)
{
    *owned = NULL;
    if (!fmt) return fmt;
    size_t rewrites = 0, growth = 0;
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') continue;
        ++p;
        if (*p == '%') continue;
        while (*p && strchr("-+ #0123456789.*", *p)) ++p;
        if (*p == 'z' || *p == 't' || *p == 'j') {
            ++rewrites;
            if (*p == 'j' && !INTMAX_IS_LONG) ++growth;
        }
        if (!*p) break;
    }
    if (!rewrites) return fmt;
    const size_t length = strlen(fmt) + 1 + growth;
    char* out = local;
    if (length > capacity) {
        out = (char*)malloc(length);
        if (!out) return fmt;
        *owned = out;
    }
    char* o = out;
    for (const char* p = fmt; *p;) {
        if (*p != '%') { *o++ = *p++; continue; }
        *o++ = *p++;
        if (*p == '%') { *o++ = *p++; continue; }
        while (*p && strchr("-+ #0123456789.*", *p)) *o++ = *p++;
        if (*p == 'z' || *p == 't') { *o++ = 'l'; ++p; }
        else if (*p == 'j') { *o++ = 'l'; if (!INTMAX_IS_LONG) *o++ = 'l'; ++p; }
    }
    *o = 0;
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
