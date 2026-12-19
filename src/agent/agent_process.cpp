// See agent_process.h
#include "agent_process.h"

#include <cstdlib>
#include <sstream>
#include <thread>

#ifdef _WIN32

#include <condition_variable>
#include <mutex>

#include "agent_win.h"

namespace gragent {

namespace {

// What is waiting to be written to the helper; shared with the thread that writes it
struct Outbox {
    std::mutex mutex;
    std::condition_variable ready;
    std::string text;
    bool closing = false, broken = false;
};

void writer(HANDLE to, std::shared_ptr<Outbox> box) {
    for (;;) {
        std::string next;
        {
            std::unique_lock<std::mutex> lock(box->mutex);
            box->ready.wait(lock, [&] { return box->closing || !box->text.empty(); });
            if (box->text.empty()) break;
            next.swap(box->text);
        }
        size_t done = 0;
        DWORD n = 0;
        while (done < next.size() && WriteFile(to, next.data() + done, static_cast<DWORD>(next.size() - done), &n, nullptr) && n > 0)
            done += n;
        if (done < next.size()) {
            std::lock_guard<std::mutex> lock(box->mutex);
            box->broken = true;
            break;
        }
    }
    CloseHandle(to);   // the helper ends with its input
}

}  // namespace

struct HostProcess::Impl {
    HANDLE process = nullptr, from = nullptr;
    DWORD id = 0;
    std::shared_ptr<Outbox> box;
};

HostProcess::HostProcess() : impl_(new Impl) {}
HostProcess::~HostProcess() { stop(); }
bool HostProcess::running() const { return impl_->process != nullptr; }

bool HostProcess::start(const std::vector<std::string>& argv, std::string& error) {
    stop();
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE in[2] = {}, out[2] = {};   // [read, write]
    if (!CreatePipe(&in[0], &in[1], &inherit, 1 << 16) || !CreatePipe(&out[0], &out[1], &inherit, 1 << 16)) {
        error = win::errorText();
        for (HANDLE h : {in[0], in[1], out[0], out[1]})
            if (h) CloseHandle(h);
        return false;
    }
    SetHandleInformation(in[1], HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out[0], HANDLE_FLAG_INHERIT, 0);
    // its messages go where Pd's do, if there is such a place
    HANDLE err = nullptr;
    const HANDLE ours = GetStdHandle(STD_ERROR_HANDLE);
    if (ours && ours != INVALID_HANDLE_VALUE)
        DuplicateHandle(GetCurrentProcess(), ours, GetCurrentProcess(), &err, 0, TRUE, DUPLICATE_SAME_ACCESS);
    if (!err)
        err = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE | FILE_SHARE_READ, &inherit, OPEN_EXISTING, 0, nullptr);
    PROCESS_INFORMATION pi{};
    const bool ok = win::start(argv[0], argv, in[0], out[1], err, nullptr, "", CREATE_NO_WINDOW, pi, error);
    CloseHandle(in[0]);
    CloseHandle(out[1]);
    if (err && err != INVALID_HANDLE_VALUE) CloseHandle(err);
    if (!ok) {
        CloseHandle(in[1]);
        CloseHandle(out[0]);
        return false;
    }
    CloseHandle(pi.hThread);
    impl_->process = pi.hProcess;
    impl_->id = pi.dwProcessId;
    impl_->from = out[0];
    impl_->box = std::make_shared<Outbox>();
    std::thread(writer, in[1], impl_->box).detach();
    return true;
}

size_t HostProcess::write(const char* data, size_t size) {
    if (!impl_->box) return 0;
    std::lock_guard<std::mutex> lock(impl_->box->mutex);
    if (impl_->box->broken) return size;
    impl_->box->text.append(data, size);
    impl_->box->ready.notify_one();
    return size;
}

bool HostProcess::read(std::string& into) {
    if (!impl_->from) return false;
    for (int i = 0; i < 64; ++i) {
        DWORD available = 0, n = 0;
        if (!PeekNamedPipe(impl_->from, nullptr, 0, nullptr, &available, nullptr)) return false;
        if (!available) break;
        char buf[8192];
        if (!ReadFile(impl_->from, buf, available < sizeof buf ? available : static_cast<DWORD>(sizeof buf), &n, nullptr) || !n)
            return false;
        into.append(buf, n);
    }
    return true;
}

void HostProcess::allowForeground() {
    if (impl_->process) AllowSetForegroundWindow(impl_->id);
}

void HostProcess::stop() {
    if (impl_->box) {
        std::lock_guard<std::mutex> lock(impl_->box->mutex);
        impl_->box->closing = true;
        impl_->box->ready.notify_one();
    }
    impl_->box.reset();
    if (impl_->from) CloseHandle(impl_->from);
    impl_->from = nullptr;
    if (impl_->process) {
        // it ends by itself when its input closes, after stopping any request
        const HANDLE process = impl_->process;
        std::thread([process] {
            if (WaitForSingleObject(process, 8000) != WAIT_OBJECT_0) TerminateProcess(process, 1);
            CloseHandle(process);
        }).detach();
        impl_->process = nullptr;
    }
}

std::string moduleDir(const void* address) {
    HMODULE module = nullptr;
    wchar_t file[32768];
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(address), &module)) {
        const DWORD n = GetModuleFileNameW(module, file, 32768);
        if (n > 0 && n < 32768) {
            const std::string path = win::forwardSlashes(win::narrow(file, static_cast<int>(n)));
            const size_t slash = path.find_last_of('/');
            if (slash != std::string::npos) return path.substr(0, slash);
        }
    }
    return ".";
}

bool canRun(const std::string& program) { return win::isFile(program); }

std::string findPython() {
    std::vector<std::string> candidates;
    std::istringstream dirs(win::getEnv("PATH"));
    std::string dir;
    while (std::getline(dirs, dir, ';')) {
        dir = win::forwardSlashes(dir);
        // the "python.exe" of WindowsApps only opens the Store
        if (dir.empty() || dir.find("/WindowsApps") != std::string::npos) continue;
        candidates.push_back(dir + "/python.exe");
    }
    const std::string local = win::forwardSlashes(win::getEnv("LOCALAPPDATA"));
    for (int minor = 20; minor >= 9; --minor)
        candidates.push_back(local + "/Programs/Python/Python3" + std::to_string(minor) + "/python.exe");
    candidates.push_back(win::forwardSlashes(win::getEnv("SystemRoot")) + "/py.exe");
    for (const auto& c : candidates)
        if (canRun(c)) return c;
    return "";
}

}  // namespace gragent

#else  // POSIX

#include <cerrno>
#include <csignal>
#include <cstring>

#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" char** environ;

namespace gragent {

struct HostProcess::Impl {
    int fd = -1;
    pid_t pid = -1;
};

HostProcess::HostProcess() : impl_(new Impl) {}
HostProcess::~HostProcess() { stop(); }
bool HostProcess::running() const { return impl_->fd >= 0; }

bool HostProcess::start(const std::vector<std::string>& args, std::string& error) {
    stop();
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) { error = "cannot create a socket"; return false; }
    for (int fd : sv) fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    const int one = 1;
    setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attr);
    posix_spawn_file_actions_adddup2(&actions, sv[1], 0);
    posix_spawn_file_actions_adddup2(&actions, sv[1], 1);
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    // none of Pd's files or sockets reach the helper
    posix_spawn_file_actions_addinherit_np(&actions, 2);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif
    pid_t pid = -1;
    const int failed = posix_spawn(&pid, args[0].c_str(), &actions, &attr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    close(sv[1]);
    if (failed != 0) {
        close(sv[0]);
        error = strerror(failed);
        return false;
    }
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    impl_->fd = sv[0];
    impl_->pid = pid;
    return true;
}

size_t HostProcess::write(const char* data, size_t size) {
    if (impl_->fd < 0) return 0;
#ifdef MSG_NOSIGNAL
    const ssize_t n = ::send(impl_->fd, data, size, MSG_NOSIGNAL);
#else
    const ssize_t n = ::send(impl_->fd, data, size, 0);
#endif
    return n > 0 ? static_cast<size_t>(n) : 0;
}

bool HostProcess::read(std::string& into) {
    if (impl_->fd < 0) return false;
    char buf[8192];
    for (int i = 0; i < 64; ++i) {
        const ssize_t n = ::read(impl_->fd, buf, sizeof buf);
        if (n > 0) into.append(buf, static_cast<size_t>(n));
        else return !(n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR));
    }
    return true;
}

void HostProcess::allowForeground() {}

void HostProcess::stop() {
    if (impl_->fd >= 0) close(impl_->fd);
    impl_->fd = -1;
    if (impl_->pid > 0) {
        // it ends by itself when its input closes, after stopping any request; a thread collects
        // it so that Pd never waits
        const pid_t pid = impl_->pid;
        std::thread([pid] {
            int st = 0;
            for (int i = 0; waitpid(pid, &st, WNOHANG) == 0; ++i) {
                if (i == 250) kill(pid, SIGTERM);
                if (i == 400) kill(pid, SIGKILL);
                usleep(20000);
            }
        }).detach();
        impl_->pid = -1;
    }
}

std::string moduleDir(const void* address) {
    Dl_info info{};
    if (dladdr(address, &info) && info.dli_fname) {
        const std::string path = info.dli_fname;
        const size_t slash = path.find_last_of('/');
        if (slash != std::string::npos) return path.substr(0, slash);
    }
    return ".";
}

bool canRun(const std::string& program) { return access(program.c_str(), X_OK) == 0; }

std::string findPython() {
    std::vector<std::string> candidates = {"/opt/homebrew/bin/python3", "/usr/local/bin/python3"};
    const char* path = std::getenv("PATH");
    std::istringstream dirs(path ? path : "");
    std::string dir;
    while (std::getline(dirs, dir, ':'))
        if (!dir.empty() && dir != "/usr/bin") candidates.push_back(dir + "/python3");
    // last: on macOS this one may only offer to install the developer tools
    candidates.push_back("/usr/bin/python3");
    for (const auto& c : candidates)
        if (canRun(c)) return c;
    return "";
}

}  // namespace gragent

#endif
