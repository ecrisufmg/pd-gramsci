/**
 * @file gr_fopen.h
 * @brief fopen() for UTF-8 paths that uses the C runtime of the external itself.
 *
 * Pd's sys_fopen() returns a FILE* of the C runtime that Pd was built with. On Windows plugdata's Pd.dll
 * links its runtime statically (vanilla's pd.dll uses msvcrt.dll), so reading that FILE* with the fread()
 * of the external fails or returns nothing. Opening the file here keeps the FILE* and the calls that use
 * it in the same runtime, in Pure Data, in plugdata and on every system.
 */

#pragma once

#include <cstdio>

#ifdef _WIN32
#include <string>
#include <windows.h>
#endif

namespace gramsci {

inline FILE* fopenUtf8(const char* path, const char* mode) {
#ifdef _WIN32
    auto widen = [](const char* s, UINT cp) {
        const int n = MultiByteToWideChar(cp, 0, s, -1, nullptr, 0);
        std::wstring w;
        if (n > 1) {
            w.resize(static_cast<size_t>(n));
            MultiByteToWideChar(cp, 0, s, -1, &w[0], n);
            w.resize(static_cast<size_t>(n) - 1);
        }
        return w;
    };
    const std::wstring wp = widen(path, CP_UTF8);
    const std::wstring wm = widen(mode, CP_UTF8);
    FILE* f = nullptr;
    if (!wp.empty() && _wfopen_s(&f, wp.c_str(), wm.c_str()) == 0 && f) return f;
    return std::fopen(path, mode);              // not valid UTF-8: the path in the system code page
#else
    return std::fopen(path, mode);
#endif
}

}  // namespace gramsci
