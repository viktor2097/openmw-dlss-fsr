#pragma once

// Minimal Linux/GCC C++20 portability shim force-included when compiling
// AMD FidelityFX SDK v1.1.4 (whose upstream C++ sources assume MSVC CRT helpers).

#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <math.h>
#include <locale>
#include <codecvt>

inline int strcpy_s(char* dst, size_t dstSize, const char* src)
{
    if (!dst || dstSize == 0)
        return -1;
    if (!src)
    {
        dst[0] = '\0';
        return 0;
    }
    size_t i = 0;
    while (i + 1 < dstSize && src[i] != '\0')
    {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
    return 0;
}

template <size_t N>
inline int strcpy_s(char (&dst)[N], const char* src)
{
    return strcpy_s(dst, N, src);
}

#ifndef _countof
#define _countof(arr) (sizeof(arr) / sizeof((arr)[0]))
#endif

#ifndef FFX_UNUSED
#define FFX_UNUSED(x) ((void)(x))
#endif

inline int wcscpy_s(wchar_t* dst, size_t dstCount, const wchar_t* src)
{
    if (!dst || dstCount == 0)
        return -1;
    if (!src)
    {
        dst[0] = L'\0';
        return 0;
    }
    size_t i = 0;
    while (i + 1 < dstCount && src[i] != L'\0')
    {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = L'\0';
    return 0;
}

template <size_t N>
inline int wcscpy_s(wchar_t (&dst)[N], const wchar_t* src)
{
    return wcscpy_s(dst, N, src);
}

inline int sprintf_s(char* dst, size_t dstSize, const char* fmt, ...)
{
    if (!dst || dstSize == 0)
        return -1;
    va_list args;
    va_start(args, fmt);
    int rc = std::vsnprintf(dst, dstSize, fmt, args);
    va_end(args);
    return rc;
}

template <size_t N>
inline int sprintf_s(char (&dst)[N], const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int rc = std::vsnprintf(dst, N, fmt, args);
    va_end(args);
    return rc;
}
