// The helper process of [gr.agent] as the object sees it: started with its standard input and output
// connected to Pd, read and written without ever waiting. Kept apart from the object so that system
// headers do not meet Pd's. Strings are UTF-8 and paths use "/".
#pragma once

#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <filesystem>
#endif

namespace gragent {

class HostProcess {
public:
    HostProcess();
    ~HostProcess();
    HostProcess(const HostProcess&) = delete;
    HostProcess& operator=(const HostProcess&) = delete;

    bool running() const;
    // argv[0] is the path of the program
    bool start(const std::vector<std::string>& argv, std::string& error);
    // how many bytes were taken
    size_t write(const char* data, size_t size);
    // appends what has arrived; false once the helper has closed its output
    bool read(std::string& into);
    // lets the helper bring its window to the front (Windows asks the program that has it)
    void allowForeground();
    // closes its input; a thread waits for it to end, and ends it if it does not
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// the folder of the program or library that holds `address`
std::string moduleDir(const void* address);
bool canRun(const std::string& program);
// a Python 3 interpreter, or ""
std::string findPython();

// what std::ifstream takes
#ifdef _WIN32
inline std::filesystem::path nativePath(const std::string& s) { return std::filesystem::u8path(s); }
#else
inline const std::string& nativePath(const std::string& s) { return s; }
#endif

}  // namespace gragent
