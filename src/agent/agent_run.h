// Starting the programs of the backends: finding them and running one, with its input, its output line
// by line, a time limit and cancellation. gr_agent_host.py does the same.
#pragma once

#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "agent_os.h"

#ifdef _WIN32
#include <thread>
#else
#include <cerrno>
#include <csignal>
#include <poll.h>
#include <sys/wait.h>

extern char** environ;
#endif

namespace gragent {

struct Cancelled {};
struct BackendError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct ProcessResult {
    int status = -1;
    std::string out, err;
};

#ifndef _WIN32

// Programs started from a graphical application inherit a very short PATH
inline std::string searchPath() {
    const char* p = std::getenv("PATH");
    std::string path = p ? p : "";
    const std::string home = os::homeDir();
    for (const std::string& dir : {home + "/.local/bin", std::string("/opt/homebrew/bin"), std::string("/usr/local/bin"),
                                   home + "/.opencode/bin", home + "/bin", std::string("/usr/bin"), std::string("/bin")}) {
        if ((":" + path + ":").find(":" + dir + ":") == std::string::npos) path += (path.empty() ? "" : ":") + dir;
    }
    return path;
}

inline std::string findProgram(const std::string& name) {
    if (name.find('/') != std::string::npos) return access(name.c_str(), X_OK) == 0 ? name : "";
    std::istringstream dirs(searchPath());
    std::string dir;
    while (std::getline(dirs, dir, ':')) {
        const std::string candidate = dir + "/" + name;
        struct stat st {};
        if (!dir.empty() && stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(candidate.c_str(), X_OK) == 0)
            return candidate;
    }
    return "";
}

// Runs a program in its own process group; onLine receives each line of its output. `extra` holds
// more environment variables, as NAME=value
inline ProcessResult runProcess(const std::vector<std::string>& argv, const std::string& input, const std::string& workDir,
                                const std::atomic<bool>& cancel, int timeoutSeconds,
                                const std::function<void(const std::string&)>& onLine = {},
                                const std::vector<std::string>& extra = {}) {
    const std::string program = findProgram(argv[0]);
    if (program.empty()) throw BackendError("program not found: " + argv[0] + " (set its path in config.json, \"programs\")");

    // everything the child needs is prepared before fork()
    std::vector<std::string> env;
    auto replaced = [&](const char* e) {
        for (const auto& v : extra)
            if (std::strncmp(e, v.c_str(), v.find('=') + 1) == 0) return true;
        return std::strncmp(e, "PATH=", 5) == 0 || std::strncmp(e, "PWD=", 4) == 0;
    };
    for (char** e = environ; *e; ++e)
        if (!replaced(*e)) env.emplace_back(*e);
    env.insert(env.end(), extra.begin(), extra.end());
    env.push_back("PATH=" + searchPath());
    env.push_back("PWD=" + workDir);   // some tools take the project folder from it, not from the process
    std::vector<char*> cargv, cenv;
    for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    for (const auto& e : env) cenv.push_back(const_cast<char*>(e.c_str()));
    cargv.push_back(nullptr);
    cenv.push_back(nullptr);

    int in[2], out[2], err[2];
    if (pipe(in) != 0) throw BackendError("cannot create a pipe");
    if (pipe(out) != 0) { close(in[0]); close(in[1]); throw BackendError("cannot create a pipe"); }
    if (pipe(err) != 0) { close(in[0]); close(in[1]); close(out[0]); close(out[1]); throw BackendError("cannot create a pipe"); }
    for (int fd : {in[0], in[1], out[0], out[1], err[0], err[1]}) fcntl(fd, F_SETFD, FD_CLOEXEC);

    const pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(err[1], 2);
        if (chdir(workDir.c_str()) != 0) _exit(126);
        execve(program.c_str(), cargv.data(), cenv.data());
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    close(err[1]);
    if (pid < 0) {
        close(in[1]); close(out[0]); close(err[0]);
        throw BackendError("cannot start " + argv[0]);
    }
    setpgid(pid, pid);
    fcntl(in[1], F_SETFL, O_NONBLOCK);

    ProcessResult r;
    std::string pendingLine;
    size_t written = 0;
    int inFd = in[1], outFd = out[0], errFd = err[0];
    if (input.empty()) { close(inFd); inFd = -1; }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
    bool timedOut = false, cancelled = false;
    bool exited = false;
    auto exitedAt = std::chrono::steady_clock::now();

    // whatever leaves the loop by an exception (a forbidden tool, a reply too large) stops the child
    struct Guard {
        pid_t pid;
        int *in, *out, *err;
        bool* exited;
        bool armed = true;
        ~Guard() {
            if (!armed) return;
            for (int* fd : {in, out, err})
                if (*fd >= 0) close(*fd);
            if (!*exited) {
                kill(-pid, SIGKILL);
                int st = 0;
                waitpid(pid, &st, 0);
            }
        }
    } guard{pid, &inFd, &outFd, &errFd, &exited};

    while (outFd >= 0 || errFd >= 0) {
        cancelled = cancel.load();
        timedOut = std::chrono::steady_clock::now() > deadline;
        if (cancelled || timedOut) break;
        pollfd fds[3] = {{inFd, POLLOUT, 0}, {outFd, POLLIN, 0}, {errFd, POLLIN, 0}};
        const int ready = poll(fds, 3, 100);
        if (inFd >= 0 && (fds[0].revents & (POLLOUT | POLLERR | POLLHUP))) {
            const ssize_t n = write(inFd, input.data() + written, input.size() - written);
            if (n > 0) written += static_cast<size_t>(n);
            if (written >= input.size() || (n < 0 && errno != EAGAIN)) { close(inFd); inFd = -1; }
        }
        for (int k = 1; k < 3; ++k) {
            int& fd = k == 1 ? outFd : errFd;
            if (fd < 0 || !(fds[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char buf[4096];
            const ssize_t n = read(fd, buf, sizeof buf);
            if (n <= 0) { close(fd); fd = -1; continue; }
            if (k == 1) {
                r.out.append(buf, static_cast<size_t>(n));
                if (r.out.size() > (16u << 20)) throw BackendError("the reply is too large");
                if (onLine) {
                    pendingLine.append(buf, static_cast<size_t>(n));
                    size_t nl;
                    while ((nl = pendingLine.find('\n')) != std::string::npos) {
                        onLine(pendingLine.substr(0, nl));
                        pendingLine.erase(0, nl + 1);
                    }
                }
            } else {
                r.err.append(buf, static_cast<size_t>(n));
                if (r.err.size() > 8000) r.err.erase(0, r.err.size() - 8000);
            }
        }
        // a tool may leave a helper running that keeps the pipes open
        if (!exited) {
            int st = 0;
            if (waitpid(pid, &st, WNOHANG) == pid) {
                exited = true;
                r.status = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
                exitedAt = std::chrono::steady_clock::now();
            }
        } else if (ready == 0 && std::chrono::steady_clock::now() - exitedAt > std::chrono::milliseconds(700)) {
            break;
        }
    }
    if (onLine && !pendingLine.empty()) onLine(pendingLine);
    guard.armed = false;
    for (int fd : {inFd, outFd, errFd})
        if (fd >= 0) close(fd);
    if (cancelled || timedOut) kill(-pid, SIGTERM);
    if (!exited) {
        int st = 0;
        for (int i = 0; i < 100 && waitpid(pid, &st, WNOHANG) == 0; ++i) {
            if (i == 50) kill(-pid, SIGKILL);
            usleep(20000);
        }
        r.status = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
    }
    if (cancelled) throw Cancelled();
    if (timedOut) throw BackendError("no answer after " + std::to_string(timeoutSeconds) + " s");
    return r;
}

#else  // Windows

// Programs started from a graphical application may not see what a terminal sees
inline std::string searchPath() {
    std::string path = os::getEnv("PATH");
    const std::string home = os::homeDir(), roaming = win::forwardSlashes(os::getEnv("APPDATA")),
                      local = win::forwardSlashes(os::getEnv("LOCALAPPDATA"));
    for (const std::string& dir : {home + "/.local/bin", roaming + "/npm", home + "/.opencode/bin", home + "/scoop/shims",
                                   local + "/Microsoft/WinGet/Links",
                                   win::forwardSlashes(os::getEnv("SystemRoot")) + "/System32"})
        path += (path.empty() ? "" : ";") + dir;
    return path;
}

inline std::string extensionOf(const std::string& p) {
    const size_t dot = p.find_last_of('.'), slash = p.find_last_of("/\\");
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return "";
    std::string e = p.substr(dot);
    for (char& c : e) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return e;
}

// the program a name stands for: an .exe, or a .cmd/.bat script
inline std::string findProgram(const std::string& name) {
    const std::string given = win::forwardSlashes(name);
    const bool complete = extensionOf(given) == ".exe" || extensionOf(given) == ".cmd" || extensionOf(given) == ".bat";
    auto tryOne = [&](const std::string& base) -> std::string {
        if (complete) return win::isFile(base) ? base : "";
        for (const char* e : {".exe", ".cmd", ".bat"})
            if (win::isFile(base + e)) return base + e;
        return "";
    };
    if (given.find('/') != std::string::npos) return tryOne(given);
    std::istringstream dirs(searchPath());
    std::string dir;
    while (std::getline(dirs, dir, ';')) {
        if (dir.size() > 1 && dir.front() == '"' && dir.back() == '"') dir = dir.substr(1, dir.size() - 2);
        if (dir.empty()) continue;
        const std::string found = tryOne(win::forwardSlashes(dir) + "/" + given);
        if (!found.empty()) return found;
    }
    return "";
}

// Arguments cannot be passed safely through cmd.exe, so a script written by npm (claude.cmd,
// gemini.cmd...) is read and the program behind it is started directly: argv[0] is replaced.
inline bool resolveScript(const std::string& script, std::vector<std::string>& argv) {
    std::string text;
    {
        std::ifstream f(os::path(script), std::ios::binary);
        if (!f) return false;
        std::ostringstream s;
        s << f.rdbuf();
        text = s.str();
    }
    const std::string folder = script.substr(0, script.find_last_of('/'));
    std::string target;
    bool interpreted = false;
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.find("%*") == std::string::npos) continue;
        // ... "%_prog%"  "%dp0%\node_modules\x\cli.js" %*     or     "%dp0%\node_modules\x\x.exe"   %*
        for (const char* mark : {"\"%dp0%\\", "\"%~dp0\\", "\"%~dp0"}) {
            const size_t a = line.rfind(mark);
            if (a == std::string::npos) continue;
            const size_t from = a + std::strlen(mark), to = line.find('"', from);
            if (to == std::string::npos) continue;
            target = folder + "/" + win::forwardSlashes(line.substr(from, to - from));
            interpreted = line.find("%_prog%") != std::string::npos && line.find("%_prog%") < a;
            break;
        }
    }
    if (target.empty() || !win::isFile(target)) return false;
    const std::string e = extensionOf(target);
    if (!interpreted && e == ".exe") {
        argv[0] = target;
        return true;
    }
    if ((interpreted && text.find("_prog=node") == std::string::npos) ||
        (!interpreted && e != ".js" && e != ".cjs" && e != ".mjs"))
        return false;
    std::string node = folder + "/node.exe";
    if (!win::isFile(node)) node = findProgram("node.exe");
    if (node.empty()) return false;
    argv[0] = target;
    argv.insert(argv.begin(), node);
    return true;
}

// Runs a program and whatever it starts in a job; onLine receives each line of its output. `extra`
// holds more environment variables, as NAME=value
inline ProcessResult runProcess(const std::vector<std::string>& command, const std::string& input, const std::string& workDir,
                                const std::atomic<bool>& cancel, int timeoutSeconds,
                                const std::function<void(const std::string&)>& onLine = {},
                                const std::vector<std::string>& extra = {}) {
    std::vector<std::string> argv = command;
    std::string program = findProgram(argv[0]);
    if (program.empty()) throw BackendError("program not found: " + argv[0] + " (set its path in config.json, \"programs\")");
    if (extensionOf(program) != ".exe") {
        if (!resolveScript(program, argv))
            throw BackendError(program + " is a script that cannot be started safely: set the path of the .exe in "
                                         "config.json, \"programs\"");
        program = argv[0];
    } else {
        argv[0] = program;
    }
    if (win::commandLine(argv).size() > 32000)
        throw BackendError("the request is too long for the command line of " + command[0] +
                           " on Windows: choose claude, gemini, ollama or a server");

    // the environment, with our PATH and PWD
    std::wstring environment;
    if (wchar_t* block = GetEnvironmentStringsW()) {
        for (const wchar_t* e = block; *e; e += wcslen(e) + 1) {
            bool replaced = _wcsnicmp(e, L"PATH=", 5) == 0 || _wcsnicmp(e, L"PWD=", 4) == 0;
            for (const auto& v : extra) {
                const std::wstring name = win::widen(v.substr(0, v.find('=') + 1));
                replaced = replaced || _wcsnicmp(e, name.c_str(), name.size()) == 0;
            }
            if (!replaced) environment.append(e, wcslen(e) + 1);
        }
        FreeEnvironmentStringsW(block);
    }
    std::vector<std::string> own = extra;
    own.push_back("PATH=" + searchPath());
    own.push_back("PWD=" + workDir);   // some tools take the folder from it
    for (const std::string& v : own) {
        const std::wstring w = win::widen(v);
        environment.append(w.c_str(), w.size() + 1);
    }
    environment.push_back(L'\0');

    // [read, write]; only the child's ends are inherited
    HANDLE in[2] = {}, out[2] = {}, err[2] = {};
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    auto close = [](HANDLE& h) {
        if (h) CloseHandle(h);
        h = nullptr;
    };
    struct Handles {
        HANDLE *in, *out, *err;
        HANDLE job = nullptr, process = nullptr;
        bool finished = false;
        // whatever leaves early (cancel, a forbidden tool, a reply too large) stops the program
        ~Handles() {
            if (job && !finished) TerminateJobObject(job, 1);
            for (HANDLE h : {in[0], in[1], out[0], out[1], err[0], err[1], process, job})
                if (h) CloseHandle(h);
        }
    } h{in, out, err};
    if (!CreatePipe(&in[0], &in[1], &inherit, 1 << 16) || !CreatePipe(&out[0], &out[1], &inherit, 1 << 16) ||
        !CreatePipe(&err[0], &err[1], &inherit, 1 << 16))
        throw BackendError("cannot create a pipe");
    for (HANDLE ours : {in[1], out[0], err[0]}) SetHandleInformation(ours, HANDLE_FLAG_INHERIT, 0);

    h.job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;   // also if this helper dies
    if (h.job) SetInformationJobObject(h.job, JobObjectExtendedLimitInformation, &limits, sizeof limits);

    PROCESS_INFORMATION pi{};
    std::string why;
    if (!win::start(program, argv, in[0], out[1], err[1], &environment, workDir, CREATE_NO_WINDOW | CREATE_SUSPENDED, pi, why))
        throw BackendError("cannot start " + command[0] + ": " + why);
    h.process = pi.hProcess;
    if (h.job) AssignProcessToJobObject(h.job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    close(in[0]);
    close(out[1]);
    close(err[1]);

    // the input is written by a thread of its own: a program may answer before reading all of it
    if (!input.empty()) {
        const HANDLE to = in[1];
        in[1] = nullptr;
        std::thread([to, input] {
            size_t done = 0;
            DWORD n = 0;
            while (done < input.size() &&
                   WriteFile(to, input.data() + done, static_cast<DWORD>(input.size() - done), &n, nullptr) && n > 0)
                done += n;
            CloseHandle(to);
        }).detach();
    }
    close(in[1]);

    ProcessResult r;
    std::string pendingLine;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
    bool exited = false;
    auto exitedAt = std::chrono::steady_clock::now();
    while (out[0] || err[0]) {
        if (cancel.load()) throw Cancelled();
        if (std::chrono::steady_clock::now() > deadline)
            throw BackendError("no answer after " + std::to_string(timeoutSeconds) + " s");
        if (!exited && WaitForSingleObject(h.process, 0) == WAIT_OBJECT_0) {
            exited = true;
            exitedAt = std::chrono::steady_clock::now();
        }
        bool got = false;
        for (int k = 1; k < 3; ++k) {
            HANDLE& pipe = k == 1 ? out[0] : err[0];
            if (!pipe) continue;
            DWORD available = 0, n = 0;
            if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
                close(pipe);   // every writer has closed it
                continue;
            }
            if (!available) continue;
            char buf[4096];
            if (!ReadFile(pipe, buf, available < sizeof buf ? available : static_cast<DWORD>(sizeof buf), &n, nullptr) || !n) {
                close(pipe);
                continue;
            }
            got = true;
            if (k == 1) {
                r.out.append(buf, n);
                if (r.out.size() > (16u << 20)) throw BackendError("the reply is too large");
                if (onLine) {
                    pendingLine.append(buf, n);
                    size_t nl;
                    while ((nl = pendingLine.find('\n')) != std::string::npos) {
                        std::string line = pendingLine.substr(0, nl);
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        onLine(line);
                        pendingLine.erase(0, nl + 1);
                    }
                }
            } else {
                r.err.append(buf, n);
                if (r.err.size() > 8000) r.err.erase(0, r.err.size() - 8000);
            }
        }
        if (!got) {
            // a tool may leave a helper running that keeps the pipes open
            if (exited && std::chrono::steady_clock::now() - exitedAt > std::chrono::milliseconds(700)) break;
            Sleep(10);
        }
    }
    if (onLine && !pendingLine.empty()) onLine(pendingLine);
    if (WaitForSingleObject(h.process, 2000) != WAIT_OBJECT_0) {
        TerminateJobObject(h.job, 1);
        WaitForSingleObject(h.process, 2000);
    }
    DWORD code = 128;
    GetExitCodeProcess(h.process, &code);
    r.status = static_cast<int>(code);
    // what it left running is not ours to stop
    limits.BasicLimitInformation.LimitFlags = 0;
    if (h.job) SetInformationJobObject(h.job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
    h.finished = true;
    return r;
}

#endif

}  // namespace gragent
