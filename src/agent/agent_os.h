// Files and environment for the native helper of gr.agent, on POSIX systems and on Windows. Strings
// are UTF-8 and paths use "/".
#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#ifdef _WIN32
#include <filesystem>

#include "agent_win.h"
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <csignal>
#include <ctime>
#endif

namespace gragent {
namespace os {

#ifdef _WIN32

// what std::ifstream and std::ofstream take
inline std::filesystem::path path(const std::string& s) { return std::filesystem::u8path(s); }

inline std::string getEnv(const char* name) { return win::getEnv(name); }
inline std::string homeDir() { return win::forwardSlashes(win::getEnv("USERPROFILE")); }
inline unsigned processId() { return static_cast<unsigned>(GetCurrentProcessId()); }
inline void makeDir(const std::string& p) { CreateDirectoryW(win::widen(p).c_str(), nullptr); }
inline void removeFile(const std::string& p) { DeleteFileW(win::widen(p).c_str()); }
inline bool fileExists(const std::string& p) { return GetFileAttributesW(win::widen(p).c_str()) != INVALID_FILE_ATTRIBUTES; }
inline bool replaceFile(const std::string& from, const std::string& to) {
    return MoveFileExW(win::widen(from).c_str(), win::widen(to).c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

inline std::vector<std::string> listDir(const std::string& p) {
    std::vector<std::string> names;
    WIN32_FIND_DATAW d;
    const HANDLE h = FindFirstFileW(win::widen(p + "/*").c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) return names;
    do names.push_back(win::narrow(d.cFileName));
    while (FindNextFileW(h, &d));
    FindClose(h);
    return names;
}

inline void makePrivateDir(const std::string& p) { makeDir(p); }
inline bool processAlive(unsigned pid) {
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
}
// seconds since the file was written; 0 if unknown
inline double fileAge(const std::string& p) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(win::widen(p).c_str(), GetFileExInfoStandard, &d)) return 0;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    auto ticks = [](const FILETIME& t) { return (static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return (static_cast<double>(ticks(now)) - static_cast<double>(ticks(d.ftLastWriteTime))) / 1e7;
}

// the user's profile folder is already private on Windows
inline bool writePrivate(const std::string& p, const std::string& text) {
    const HANDLE h = CreateFileW(win::widen(p).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD done = 0;
    const bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &done, nullptr) && done == text.size();
    CloseHandle(h);
    return ok;
}

#else

inline const std::string& path(const std::string& s) { return s; }

inline std::string getEnv(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}
inline std::string homeDir() { return getEnv("HOME"); }
inline unsigned processId() { return static_cast<unsigned>(getpid()); }
inline void makeDir(const std::string& p) { mkdir(p.c_str(), 0700); }
inline void removeFile(const std::string& p) { unlink(p.c_str()); }
inline bool fileExists(const std::string& p) { return access(p.c_str(), F_OK) == 0; }
inline bool replaceFile(const std::string& from, const std::string& to) { return std::rename(from.c_str(), to.c_str()) == 0; }

inline std::vector<std::string> listDir(const std::string& p) {
    std::vector<std::string> names;
    if (DIR* dir = opendir(p.c_str())) {
        while (const dirent* e = readdir(dir)) names.push_back(e->d_name);
        closedir(dir);
    }
    return names;
}

inline void makePrivateDir(const std::string& p) {
    makeDir(p);
    chmod(p.c_str(), 0700);   // also one that already existed
}
inline bool processAlive(unsigned pid) {
    return pid > 0 && (kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM);
}
// seconds since the file was written; 0 if unknown
inline double fileAge(const std::string& p) {
    struct stat st {};
    return stat(p.c_str(), &st) == 0 ? std::difftime(std::time(nullptr), st.st_mtime) : 0;
}

// readable by the user only
inline bool writePrivate(const std::string& p, const std::string& text) {
    const int fd = open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    const bool ok = fd >= 0 && write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
    if (fd >= 0) close(fd);
    return ok;
}

#endif

}  // namespace os
}  // namespace gragent
