// Windows helpers shared by the object and by the native helper of gr.agent. Strings are UTF-8
// everywhere; paths use "/" (as Pd's do) and are converted to UTF-16 only to call the system.
#pragma once
#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <string>
#include <vector>

namespace gragent {
namespace win {

inline std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

inline std::string narrow(const wchar_t* w, int length = -1) {
    if (!w) return std::string();
    if (length < 0) length = static_cast<int>(wcslen(w));
    if (length == 0) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, length, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w, length, &s[0], n, nullptr, nullptr);
    return s;
}

inline std::string forwardSlashes(std::string s) {
    for (char& c : s)
        if (c == '\\') c = '/';
    return s;
}

inline std::string getEnv(const char* name) {
    const std::wstring key = widen(name);
    const DWORD n = GetEnvironmentVariableW(key.c_str(), nullptr, 0);
    if (n == 0) return std::string();
    std::wstring value(n, L'\0');
    const DWORD got = GetEnvironmentVariableW(key.c_str(), &value[0], n);
    return narrow(value.data(), static_cast<int>(got < n ? got : 0));
}

inline bool isFile(const std::string& path) {
    const DWORD a = GetFileAttributesW(widen(path).c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

inline std::string errorText(DWORD code = GetLastError()) {
    wchar_t* text = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, code, 0, reinterpret_cast<wchar_t*>(&text), 0, nullptr);
    std::string s = n ? narrow(text, static_cast<int>(n)) : "error " + std::to_string(code);
    if (text) LocalFree(text);
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

// one argument of a command line, quoted as the C runtime of the started program reads it
inline void appendArgument(std::wstring& line, const std::wstring& arg) {
    if (!line.empty()) line += L' ';
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        line += arg;
        return;
    }
    line += L'"';
    size_t slashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        line.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        line += c;
    }
    line.append(slashes * 2, L'\\');
    line += L'"';
}

inline std::wstring commandLine(const std::vector<std::string>& argv) {
    std::wstring line;
    for (const auto& a : argv) appendArgument(line, widen(a));
    return line;
}

// Starts a program that inherits only the three given handles (they must be inheritable).
// Returns false with the reason in `error`.
inline bool start(const std::string& program, const std::vector<std::string>& argv, HANDLE in, HANDLE out, HANDLE err,
                  const std::wstring* environment, const std::string& folder, DWORD flags, PROCESS_INFORMATION& pi,
                  std::string& error) {
    HANDLE handles[3] = {in, out, err};
    size_t count = 0;
    HANDLE list[3];
    for (HANDLE h : handles) {
        if (!h || h == INVALID_HANDLE_VALUE) continue;
        bool seen = false;
        for (size_t i = 0; i < count; ++i) seen = seen || list[i] == h;
        if (!seen) list[count++] = h;
    }
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<unsigned char> memory(bytes);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &bytes) ||
        !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, count * sizeof(HANDLE), nullptr,
                                   nullptr)) {
        error = errorText();
        return false;
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = err;
    si.lpAttributeList = attributes;
    std::wstring line = commandLine(argv);
    line.push_back(L'\0');
    const std::wstring file = widen(program), cwd = widen(folder);
    const BOOL ok = CreateProcessW(file.c_str(), &line[0], nullptr, nullptr, TRUE,
                                   flags | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                                   environment ? const_cast<wchar_t*>(environment->data()) : nullptr,
                                   folder.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi);
    if (!ok) error = errorText();
    DeleteProcThreadAttributeList(attributes);
    return ok != FALSE;
}

}  // namespace win
}  // namespace gragent

#endif
