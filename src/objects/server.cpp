/**
 * @file server.cpp
 * @brief [gr.net.server] - web page and WebSocket bridge (HTTP server in the helper process gr_server_host)
 *
 *   [gr.net.server 8080]   @root <folder of the page>  @lan 0|1  @token <text>  @on 0|1  @width <pixels>
 *
 * Inlet:  send <address> <values...> (to every page), on 0|1, port <n>, root <folder>, lan 0|1,
 *         token <text>, open (in the browser), bang (report the address and the number of clients)
 * Outlet 0: address <address> <types> <values...>   (from a page)
 * Outlet 1: clients <n>, error <text>, url <text>
 *
 * The network runs in the helper. Pd only moves lines through two non-blocking sockets, from a clock,
 * with bounded buffers. Without @lan the server is reachable from this computer only.
 */

#include "gramsci.hpp"
#include "gr_oscui.h"
#include "../third_party/nlohmann/json.hpp"

#include <algorithm>
#include <cerrno>
#include <cfloat>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_set>
#include <vector>

#include <sys/stat.h>
#include <sys/types.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <random>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sched.h>
#include <sys/syscall.h>
#endif

extern "C" char** environ;
#endif

namespace {

// the descriptor that talks to the helper: a descriptor (POSIX) or a SOCKET (Windows); -1 is "none"
using sock_t = intptr_t;

#ifdef _WIN32
inline long sockSend(sock_t s, const char* d, size_t n) { return send(static_cast<SOCKET>(s), d, static_cast<int>(n), 0); }
inline long sockRecv(sock_t s, char* d, size_t n) { return recv(static_cast<SOCKET>(s), d, static_cast<int>(n), 0); }
inline bool sockWouldBlock() { return WSAGetLastError() == WSAEWOULDBLOCK; }
inline bool sockInterrupted() { return WSAGetLastError() == WSAEINTR; }
inline void sockClose(sock_t s) { closesocket(static_cast<SOCKET>(s)); }
inline std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 1), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    w.resize(n > 0 ? static_cast<size_t>(n) - 1 : 0);
    return w;
}
#else
inline long sockSend(sock_t s, const char* d, size_t n) {
#ifdef MSG_NOSIGNAL
    return send(static_cast<int>(s), d, n, MSG_NOSIGNAL);
#else
    return send(static_cast<int>(s), d, n, 0);
#endif
}
inline long sockRecv(sock_t s, char* d, size_t n) { return read(static_cast<int>(s), d, n); }
inline bool sockWouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK; }
inline bool sockInterrupted() { return errno == EINTR; }
inline void sockClose(sock_t s) { close(static_cast<int>(s)); }
#endif

}  // namespace

namespace ui = gramsci::oscui;
using nlohmann::json;

class GrServer : public gramsci::Object<GrServer> {
public:
    static constexpr const char* kObj = "gr.net.server";
    static constexpr float kHeight = 48.0f, kRowY = 22.0f;
    static constexpr int kMinW = 240;
    static constexpr int kKeys = 110, kLuaKeys = 111;
    static constexpr double kPollMs = 10.0, kTypingTimeoutMs = 10000.0;
    static constexpr size_t kMaxTx = 2 * 1024 * 1024;       // waiting to be written to the helper
    static constexpr size_t kMaxRx = 2 * 1024 * 1024;       // one unfinished line from the helper
    static constexpr size_t kRxBudget = 256 * 1024;         // read per tick
    static constexpr int kMessagesPerTick = 500;
    static constexpr size_t kMaxSymbols = 65536, kMaxSymbolBytes = 4 * 1024 * 1024;

#ifdef _WIN32
    static constexpr const char* kHostName = "gr_server_host.exe";
#elif defined(__linux__)
    static constexpr const char* kHostName = "gr_server_host.l_amd64";
#else
    static constexpr const char* kHostName = "gr_server_host";
#endif

    static constexpr bool followsDefaultTheme() { return true; }
    static constexpr bool keepsByDefault() { return true; }

    // settings
    int port = 8080;
    std::string root, token;
    bool lan = false, on = true;
    bool lan_typed = false, token_typed = false;

    // the helper
    pid_t pid = -1;                          // Windows: 1 while the helper runs
    sock_t to_fd = -1, from_fd = -1;         // Windows: the same socket
#ifdef _WIN32
    HANDLE process = nullptr;
#endif
    std::string rx, tx;
    bool listening = false, restart_wanted = false, open_wanted = false;
    bool tx_reported = false, symbols_reported = false;
    int actual_port = 0, clients = 0, reported_clients = 0;
    std::string url, local_url, generated_token, error_text;
    unsigned generation = 0;                 // changes whenever the helper is stopped or started
    t_clock* clock = nullptr;
    t_clock* type_clock = nullptr;

    // box
    bool dark = true;
    gramsci::theme::Theme colors;
    bool port_pressed = false, port_dragging = false, typing = false, fresh = false;
    float port_from_y = 0.0f;
    int port_from = 0, port_preview = 0;
    std::string typed;

    ~GrServer() {
        stopHost();
        if (clock) clock_free(clock);
        if (type_clock) clock_free(type_clock);
    }

    void onTheme(const gramsci::theme::Theme& t) {
        colors = t;
        dark = t.dark();
    }

    void setup(const gramsci::ArgParser& p) {
        port = std::clamp(static_cast<int>(p.getFloat("port", p.getPositionalFloat(0, 8080.0f))), 0, 65535);
        root = p.getText("root", "");
        lan = p.getBool("lan", false);
        token = p.getText("token", "");
        lan_typed = p.has("lan");
        token_typed = p.has("token");
        on = p.getBool("on", true);
        dark = p.getBool("dark", true) && !p.getBool("light", false);
        if (const gramsci::theme::Theme* t = gramsci::theme::builtin(dark ? "dark" : "light")) onTheme(*t);
        useTheme(p);
        bindExtra("#key", kKeys);
        bindExtra("luakeys", kLuaKeys);

        createInlets(1);
        createOutlets(2);
        setResizable(true, kMinW, static_cast<int>(kHeight), false);
        setSize(std::max(static_cast<float>(kMinW), p.getFloat("width w", 320.0f)), kHeight);
        setGuiFps(15.0f);
        keepWithPatch(p);

        clock = clock_new(this, reinterpret_cast<t_method>(&GrServer::onTick));
        type_clock = clock_new(this, reinterpret_cast<t_method>(&GrServer::onTypingTimeout));
        // the helper starts after the patch is loaded: saved settings and connections are in place then
        restart();
    }

    // ------------------------------------------------------------------ settings
    void restart() {
        restart_wanted = true;
        clock_delay(clock, 0.0);
        repaint(gramsci::LAYER_ALL);
    }

    void setOn(bool want) {
        if (want == on) return;
        on = want;
        if (!on) open_wanted = false;
        restart();
    }
    void setPort(int p) {
        p = std::clamp(p, 0, 65535);
        if (p == port) return;
        port = p;
        restart();
    }
    void setLan(bool want) {
        if (want == lan) return;
        lan = want;
        restart();
    }
    void setRoot(const std::string& s) {
        if (s == root) return;
        root = s;
        restart();
    }
    void setToken(const std::string& s) {
        if (s == token) return;
        token = s;
        if (!token.empty() && token.size() < 8)
            pd_error(&hdr.pd, "[%s] a short token is easy to guess", kObj);
        restart();
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        const bool flag = argc >= 1 && atom_getfloat(&argv[0]) != 0.0f;
        if (sel == "on") {
            if (argc >= 1) setOn(flag);
        } else if (sel == "port") {
            if (argc >= 1) setPort(static_cast<int>(atom_getfloat(&argv[0])));
        } else if (sel == "lan") {
            if (argc >= 1) setLan(flag);
        } else if (sel == "root") {
            setRoot(gramsci::atomsToText(argc, argv));
        } else if (sel == "token") {
            setToken(gramsci::atomsToText(argc, argv));
        } else if (sel == "width") {
            if (argc >= 1) setSize(atom_getfloat(&argv[0]), kHeight);
        } else {
            return false;
        }
        return true;
    }

    // Opening the server to the network is never remembered on its own: "lan" and "token" set by message or
    // in the panel last until the patch is closed. Only what was typed in the box is kept (and follows the
    // panel there), so that a patch does not start listening to the network, or carry a password, by surprise.
    bool savesProperty(const std::string& method) const { return method != "lan" && method != "token"; }
    std::string propertyArgName(const std::string& method) const {
        if ((method == "lan" && !lan_typed) || (method == "token" && !token_typed)) return "";
        return method;
    }

    void declareProperties(PropertyBuilder& b) {
        b.section("Server");
        b.addBool("Server on", "on", on);
        b.addInt("Port (0 = any free port)", "port", port, 0, 65535);
        b.addBool("Open to the local network", "lan", lan);
        b.addText("Token (required in the local network)", "token", token.c_str());
        b.section("Page");
        b.addText("Folder (empty = web)", "root", root.c_str());
        b.section("Appearance");
        themeProperty(b);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        const std::string m = method;
        // the dialog sends text fields again when they lose focus, with some characters as spaces
        if (m == "root" && sameWords(gramsci::atomsToText(argc, argv), PropertyBuilder::tclq(root))) return;
        if (m == "token" && sameWords(gramsci::atomsToText(argc, argv), PropertyBuilder::tclq(token))) return;
        setParam(m, argc, argv);
    }

    std::string argumentLine() const {
        std::string s = std::to_string(port);
        if (!root.empty()) s += " @root " + root;
        if (lan_typed && lan) s += " @lan 1";
        if (token_typed && !token.empty()) s += " @token " + token;
        if (!on) s += " @on 0";
        return s;
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) {
        if (!url.empty()) emitText("url", url);
        t_atom a;
        SETFLOAT(&a, static_cast<float>(clients));
        outletAnything(1, gensym("clients"), 1, &a);
    }
    void onFloat(int, float f) { pd_error(&hdr.pd, "[%s] unexpected number %g (use: send /address values)", kObj, static_cast<double>(f)); }

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "send") {
            if (argc >= 1 && argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol->s_name[0] == '/')
                sendToClients(argv[0].a_w.w_symbol->s_name, argc - 1, argv + 1);
            else
                pd_error(&hdr.pd, "[%s] send takes an address starting with / and its values", kObj);
        } else if (!sel.empty() && sel[0] == '/') {
            sendToClients(sel.c_str(), argc, argv);
        } else if (sel == "open") {
            openPage();
        } else if (!setParam(sel, argc, argv)) {
            pd_error(&hdr.pd, "[%s] unknown message: %s", kObj, sel.c_str());
        }
    }

    void onInlet(int id, t_symbol*, int argc, t_atom* argv) {
        if (!typing) return;
        int code = 0;
        if (id == kKeys) {
            if (argc < 1 || argv[0].a_type != A_FLOAT) return;
            code = static_cast<int>(atom_getfloat(&argv[0]));
        } else if (id == kLuaKeys) {
            if (argc < 2 || atom_getfloat(&argv[0]) == 0.0f) return;
            if (argv[1].a_type == A_FLOAT) code = '0' + static_cast<int>(atom_getfloat(&argv[1]));
            else {
                const std::string n = argv[1].a_w.w_symbol->s_name;
                if (n == "Return" || n == "Enter") code = 10;
                else if (n == "Escape") code = 27;
                else if (n == "BackSpace") code = 8;
                else if (n.size() == 1) code = n[0];
            }
        }
        if (code == 10 || code == 13) finishTyping(true);
        else if (code == 27) finishTyping(false);
        else if (code == 8 || code == 127) {
            if (fresh) typed.clear();
            else if (!typed.empty()) typed.pop_back();
            fresh = false;
        } else if (code >= '0' && code <= '9') {
            if (fresh) typed.clear();
            fresh = false;
            if (typed.size() < 5) typed.push_back(static_cast<char>(code));
        }
        if (typing) clock_delay(type_clock, kTypingTimeoutMs);
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ to the helper
    void sendToClients(const char* address, int argc, t_atom* argv) {
        if (pid <= 0) return;                       // off, or not started yet: nobody to tell
        json values = json::array();
        for (int i = 0; i < argc; ++i) {
            if (argv[i].a_type == A_SYMBOL) {
                values.push_back(argv[i].a_w.w_symbol->s_name);
            } else if (argv[i].a_type == A_FLOAT) {
                const float f = atom_getfloat(&argv[i]);
                if (!std::isfinite(f)) values.push_back(0);
                else values.push_back(number(f));
            }
        }
        json m;
        m["a"] = address;
        m["v"] = std::move(values);
        const std::string line = m.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
        if (tx.size() + line.size() > kMaxTx) {
            if (!tx_reported) pd_error(&hdr.pd, "[%s] the server is not reading: messages are being dropped", kObj);
            tx_reported = true;
            return;
        }
        tx += line;
        flush();
    }

    // the shortest decimal form that gives the same float back (0.1, not 0.10000000149)
    static json number(float f) {
        if (f == std::floor(f) && std::fabs(f) < 1e15f) return static_cast<long long>(f);
        char b[48];
        for (int digits = 7; digits <= 9; ++digits) {
            std::snprintf(b, sizeof b, "%.*g", digits, static_cast<double>(f));
            if (std::strtof(b, nullptr) == f) break;
        }
        return std::strtod(b, nullptr);
    }

    void flush() {
        size_t off = 0;
        while (to_fd >= 0 && off < tx.size()) {
            const long n = sockSend(to_fd, tx.data() + off, tx.size() - off);
            if (n > 0) { off += static_cast<size_t>(n); continue; }
            if (n < 0 && sockInterrupted()) continue;
            if (n < 0 && sockWouldBlock()) break;
            off = tx.size();                        // the helper is gone (reported by the clock)
        }
        tx.erase(0, off);
        if (tx.empty()) tx_reported = false;
    }

    // ------------------------------------------------------------------ starting and stopping
    static std::string externalDir() {
#ifdef _WIN32
        HMODULE self = nullptr;
        char path[MAX_PATH * 4] = {0};
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(&GrServer::onTick), &self) &&
            GetModuleFileNameA(self, path, sizeof path) > 0) {
            std::string p = path;
            for (char& c : p)
                if (c == '\\') c = '/';
            const size_t slash = p.find_last_of('/');
            if (slash != std::string::npos) return p.substr(0, slash);
        }
        return ".";
#else
        Dl_info info{};
        if (dladdr(reinterpret_cast<const void*>(&GrServer::onTick), &info) && info.dli_fname) {
            const std::string path = info.dli_fname;
            const size_t slash = path.find_last_of('/');
            if (slash != std::string::npos) return path.substr(0, slash);
        }
        return ".";
#endif
    }

    static bool isFolder(const std::string& path) {
        struct stat st{};
        return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }

    // relative folders: the patch folder, the folders of the parent patches, then next to the external
    std::string rootFolder() const {
        if (root.empty()) return externalDir() + "/web";
        std::string f = root;
        if (f == "~" || f.rfind("~/", 0) == 0) {
#ifdef _WIN32
            const char* home = std::getenv("USERPROFILE");
#else
            const char* home = std::getenv("HOME");
#endif
            if (home) f = std::string(home) + f.substr(1);
        }
        if (!f.empty() && f[0] == '/') return f;
#ifdef _WIN32
        if (f.size() > 1 && f[1] == ':') return f;
        for (char& c : f)
            if (c == '\\') c = '/';
#endif
        std::string first;
        for (t_canvas* c = canvas(); c; c = c->gl_owner) {
            const std::string candidate = std::string(canvas_getdir(c)->s_name) + "/" + f;
            if (first.empty()) first = candidate;
            if (isFolder(candidate)) return candidate;
        }
        const std::string beside = externalDir() + "/" + f;
        return isFolder(beside) || first.empty() ? beside : first;
    }

    void fault(const std::string& text) {
        error_text = text;
        pd_error(&hdr.pd, "[%s] %s", kObj, text.c_str());
        repaint(gramsci::LAYER_ALL);
    }

    // false (and `why` set) if the helper cannot be started
#ifdef _WIN32
    // Windows has no socketpair() and no fork(): the helper connects back to a port of this computer that
    // only it knows (a random key is the first line it sends), and that socket is both its input and output
    bool startHost(std::string& why) {
        static bool winsock = false;
        if (!winsock) {
            WSADATA w;
            WSAStartup(MAKEWORD(2, 2), &w);
            winsock = true;
        }
        const std::string bin = externalDir() + "/" + kHostName;
        if (GetFileAttributesW(widen(bin).c_str()) == INVALID_FILE_ATTRIBUTES) {
            why = std::string(kHostName) + " not found next to the external";
            return false;
        }
        SOCKET lsn = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int alen = sizeof a;
        if (lsn == INVALID_SOCKET || bind(lsn, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(lsn, 1) != 0 ||
            getsockname(lsn, reinterpret_cast<sockaddr*>(&a), &alen) != 0) {
            if (lsn != INVALID_SOCKET) closesocket(lsn);
            why = "cannot create a socket";
            return false;
        }
        std::random_device rd;
        char key[40];
        std::snprintf(key, sizeof key, "%08x%08x%08x%08x", rd(), rd(), rd(), rd());

        auto quote = [](const std::string& v) { return "\"" + v + "\""; };
        std::string cmd = quote(bin) + " --port " + std::to_string(port) + " --root " + quote(rootFolder());
        if (lan) cmd += " --lan";
        cmd += " --ctl " + std::to_string(ntohs(a.sin_port)) + " --key " + key;
        const std::string secret = !token.empty() ? token : lan ? generated_token : std::string();
        // the token goes in the environment (the command line is visible to other users)
        std::wstring env;
        if (wchar_t* block = GetEnvironmentStringsW()) {
            for (const wchar_t* e = block; *e; e += wcslen(e) + 1)
                if (_wcsnicmp(e, L"GR_SERVER_TOKEN=", 16) != 0) env.append(e, wcslen(e) + 1);
            FreeEnvironmentStringsW(block);
        }
        if (!secret.empty()) {
            const std::wstring t = L"GR_SERVER_TOKEN=" + widen(secret);
            env.append(t.c_str(), t.size() + 1);
        }
        env.push_back(L'\0');
        std::wstring wcmd = widen(cmd);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, &wcmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                            &env[0], nullptr, &si, &pi)) {
            closesocket(lsn);
            why = "cannot start the server process";
            return false;
        }
        CloseHandle(pi.hThread);
        SOCKET conn = INVALID_SOCKET;
        fd_set set;
        FD_ZERO(&set);
        FD_SET(lsn, &set);
        timeval wait{5, 0};
        if (select(0, &set, nullptr, nullptr, &wait) > 0) conn = accept(lsn, nullptr, nullptr);
        closesocket(lsn);
        bool ok = false;
        if (conn != INVALID_SOCKET) {                // the key comes first, then the helper's own lines
            char got[33] = {0};
            size_t n = 0;
            DWORD t = 3000;
            setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&t), sizeof t);
            while (n < 32) {
                const int r = recv(conn, got + n, static_cast<int>(32 - n), 0);
                if (r <= 0) break;
                n += static_cast<size_t>(r);
            }
            ok = n == 32 && std::memcmp(got, key, 32) == 0;
        }
        if (!ok) {
            if (conn != INVALID_SOCKET) closesocket(conn);
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hProcess);
            why = "the server process did not answer";
            return false;
        }
        const int size = 256 * 1024;
        setsockopt(conn, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&size), sizeof size);
        setsockopt(conn, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&size), sizeof size);
        DWORD none = 0;
        setsockopt(conn, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&none), sizeof none);
        u_long nonblocking = 1;
        ioctlsocket(conn, FIONBIO, &nonblocking);
        process = pi.hProcess;
        pid = 1;
        to_fd = from_fd = static_cast<sock_t>(conn);
        ++generation;
        return true;
    }
#else
    bool startHost(std::string& why) {
        const std::string bin = externalDir() + "/" + kHostName;
        if (access(bin.c_str(), X_OK) != 0) {
            why = std::string(kHostName) + " not found next to the external";
            return false;
        }
        int in[2], out[2];       // [0] is the helper's end
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, in) != 0) {
            why = "cannot create a socket";
            return false;
        }
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, out) != 0) {
            close(in[0]);
            close(in[1]);
            why = "cannot create a socket";
            return false;
        }
        const int size = 256 * 1024;
        for (int fd : {in[0], in[1], out[0], out[1]}) {
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
#ifdef SO_NOSIGPIPE
            const int one = 1;
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        }

        // everything is prepared before fork(): the child of a multithreaded process must not allocate
        std::vector<std::string> args = {kHostName, "--port", std::to_string(port), "--root", rootFolder()};
        if (lan) args.push_back("--lan");
        // the token goes in the environment (the command line is visible to other users); a generated one
        // is kept while the object exists, so that open pages still work after a restart
        const std::string secret = !token.empty() ? token : lan ? generated_token : std::string();
        std::vector<std::string> env;
        for (char** e = environ; *e; ++e)
            if (std::strncmp(*e, "GR_SERVER_TOKEN=", 16) != 0) env.emplace_back(*e);
        if (!secret.empty()) env.push_back("GR_SERVER_TOKEN=" + secret);
        std::vector<char*> argv, envp;
        for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        for (auto& e : env) envp.push_back(const_cast<char*>(e.c_str()));
        argv.push_back(nullptr);
        envp.push_back(nullptr);
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 0 || max_fd > 8192) max_fd = 8192;

        const pid_t child = fork();
        if (child == 0) {
            // only async-signal-safe calls. Pd may run with real-time priority and holds descriptors open
#ifdef __linux__
            struct sched_param sp{};
            sched_setscheduler(0, SCHED_OTHER, &sp);
#endif
            for (int sig : {SIGPIPE, SIGINT, SIGTERM, SIGHUP, SIGCHLD}) signal(sig, SIG_DFL);
            sigset_t none;
            sigemptyset(&none);
            sigprocmask(SIG_SETMASK, &none, nullptr);
            dup2(in[0], STDIN_FILENO);
            dup2(out[0], STDOUT_FILENO);
#if defined(__linux__) && defined(SYS_close_range)
            if (syscall(SYS_close_range, 3u, ~0u, 0u) != 0)
#endif
                for (int fd = 3; fd < max_fd; ++fd) close(fd);
            execve(bin.c_str(), argv.data(), envp.data());
            _exit(127);
        }
        close(in[0]);
        close(out[0]);
        if (child < 0) {
            close(in[1]);
            close(out[1]);
            why = "cannot start the server process";
            return false;
        }
        pid = child;
        to_fd = in[1];
        from_fd = out[1];
        fcntl(to_fd, F_SETFL, fcntl(to_fd, F_GETFL, 0) | O_NONBLOCK);
        fcntl(from_fd, F_SETFL, fcntl(from_fd, F_GETFL, 0) | O_NONBLOCK);
        ++generation;
        return true;
    }
#endif

    // closing its input makes the helper quit; it gets a short moment before being killed
    void stopHost() {
#ifdef _WIN32
        if (to_fd >= 0) sockClose(to_fd);
        to_fd = from_fd = -1;
        if (process) {
            if (WaitForSingleObject(process, 50) != WAIT_OBJECT_0) {
                TerminateProcess(process, 1);
                WaitForSingleObject(process, 1000);
            }
            CloseHandle(process);
            process = nullptr;
        }
        pid = -1;
#else
        if (to_fd >= 0) sockClose(to_fd);
        to_fd = -1;
        if (pid > 0) {
            int status = 0;
            kill(pid, SIGTERM);
            bool gone = false;
            for (int i = 0; i < 50 && !gone; ++i) {
                gone = waitpid(pid, &status, WNOHANG) != 0;
                if (!gone) usleep(1000);
            }
            if (!gone) {
                kill(pid, SIGKILL);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            }
            pid = -1;
        }
        if (from_fd >= 0) sockClose(from_fd);
        from_fd = -1;
#endif
        rx.clear();
        tx.clear();
        listening = false;
        actual_port = clients = 0;
        url.clear();
        local_url.clear();
        ++generation;
    }

    // ------------------------------------------------------------------ from the helper
    struct Event {
        t_symbol* selector;
        int outlet;
        std::vector<t_atom> atoms;
    };

    // Pd never frees symbols: what comes from the network gets a limited number of them
    t_symbol* symbolFor(const std::string& s) {
        static std::unordered_set<std::string> seen;
        static size_t bytes = 0;
        if (!seen.count(s)) {
            if (seen.size() >= kMaxSymbols || bytes + s.size() > kMaxSymbolBytes) {
                if (!symbols_reported) pd_error(&hdr.pd, "[%s] too many different words from the pages", kObj);
                symbols_reported = true;
                return nullptr;
            }
            bytes += s.size();
            seen.insert(s);
        }
        return gensym(s.c_str());
    }

    static Event textEvent(const char* selector, const std::string& text) {
        Event e{gensym(selector), 1, std::vector<t_atom>(1)};
        SETSYMBOL(&e.atoms[0], gensym(text.c_str()));
        return e;
    }

    static std::string textOf(const json& j, const char* key) {
        const auto i = j.find(key);
        return i != j.end() && i->is_string() ? i->get<std::string>() : std::string();
    }

    void handleLine(const std::string& line, std::vector<Event>& events) {
        const json j = json::parse(line, nullptr, false);
        if (!j.is_object()) return;
        const std::string ev = textOf(j, "ev");
        if (ev == "ready") {
            listening = true;
            error_text.clear();
            actual_port = j.value("port", port);
            url = textOf(j, "url");
            local_url = textOf(j, "local");
            if (token.empty() && lan) generated_token = textOf(j, "token");
            if (lan) post("[%s] open to the local network (token required): %s", kObj, url.c_str());
            events.push_back(textEvent("url", url));
            if (open_wanted) {
                open_wanted = false;
                launchBrowser(local_url);
            }
        } else if (ev == "clients") {
            clients = j.value("n", 0);
        } else if (ev == "error") {
            fault(textOf(j, "text"));
            if (!listening) open_wanted = false;
            events.push_back(textEvent("error", error_text));
        } else if (ev.empty()) {
            const std::string address = textOf(j, "a");
            const auto v = j.find("v");
            if (address.empty() || address[0] != '/' || v == j.end() || !v->is_array()) return;
            t_symbol* a = symbolFor(address);
            if (!a) return;
            std::string types;
            std::vector<t_atom> atoms(2);
            for (const json& x : *v) {
                t_atom atom;
                if (x.is_boolean()) {
                    SETFLOAT(&atom, x.get<bool>() ? 1.0f : 0.0f);
                    types += x.get<bool>() ? 'T' : 'F';
                } else if (x.is_number()) {
                    const double d = x.get<double>();
                    SETFLOAT(&atom, static_cast<float>(std::clamp(d, -static_cast<double>(FLT_MAX), static_cast<double>(FLT_MAX))));
                    types += 'f';
                } else if (x.is_string()) {
                    t_symbol* word = symbolFor(x.get_ref<const std::string&>());
                    if (!word) return;
                    SETSYMBOL(&atom, word);
                    types += 's';
                } else {
                    return;
                }
                atoms.push_back(atom);
            }
            t_symbol* t = symbolFor(types);
            if (!t) return;
            SETSYMBOL(&atoms[0], a);
            SETSYMBOL(&atoms[1], t);
            events.push_back({gensym("address"), 0, std::move(atoms)});
        }
    }

    // reads what there is, without waiting; returns false once the helper has closed its end
    bool receive(std::vector<Event>& events) {
        bool open = true;
        // what is not read stays in the socket, so that the helper (and then the pages) slow down
        size_t got = 0;
        char buf[16384];
        while (rx.size() < kRxBudget && got < kRxBudget) {
            const long n = sockRecv(from_fd, buf, sizeof buf);
            if (n > 0) {
                rx.append(buf, static_cast<size_t>(n));
                got += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && sockInterrupted()) continue;
            if (n == 0 || !sockWouldBlock()) open = false;
            break;
        }
        size_t start = 0;
        for (int i = 0; i < kMessagesPerTick || !open; ++i) {
            const size_t end = rx.find('\n', start);
            if (end == std::string::npos) break;
            handleLine(rx.substr(start, end - start), events);
            start = end + 1;
        }
        rx.erase(0, start);
        // a line longer than the read budget: keep reading it on the next ticks
        while (open && rx.size() >= kRxBudget && rx.size() < kMaxRx && rx.find('\n') == std::string::npos) {
            const long n = sockRecv(from_fd, buf, sizeof buf);
            if (n == 0) open = false;
            if (n <= 0) break;
            rx.append(buf, static_cast<size_t>(n));
        }
        if (rx.size() >= kMaxRx && rx.find('\n') == std::string::npos) rx.clear();
        return open;
    }

    static void onTick(GrServer* self) {
        std::vector<Event> events;
        {
            gramsci::StateLock lk(self->stateMutex());
            const int before = self->clients;
            const bool was_listening = self->listening;
            if (self->restart_wanted) {
                self->restart_wanted = false;
                self->stopHost();
                self->error_text.clear();
                std::string why;
                if (self->on && !self->startHost(why)) {
                    self->fault(why);
                    events.push_back(textEvent("error", why));
                }
            } else if (self->pid > 0) {
                self->flush();
                if (!self->receive(events)) {
                    self->stopHost();
                    self->open_wanted = false;
                    if (self->error_text.empty()) {
                        self->fault("the server stopped");
                        events.push_back(textEvent("error", self->error_text));
                    }
                }
            }
            if (self->clients != self->reported_clients) {
                self->reported_clients = self->clients;
                Event e{gensym("clients"), 1, std::vector<t_atom>(1)};
                SETFLOAT(&e.atoms[0], static_cast<float>(self->clients));
                events.push_back(std::move(e));
            }
            if (before != self->clients || was_listening != self->listening) self->repaint(gramsci::LAYER_ALL);
            if (self->pid > 0) clock_delay(self->clock, kPollMs);
        }
        // output outside the lock; a message that stops or restarts the server discards what is left
        const unsigned generation = self->generation;
        for (auto& e : events) {
            if (self->generation != generation) break;
            self->outletAnything(e.outlet, e.selector, static_cast<int>(e.atoms.size()), e.atoms.data());
        }
    }

    void emitText(const char* selector, const std::string& text) {
        Event e = textEvent(selector, text);
        outletAnything(e.outlet, e.selector, static_cast<int>(e.atoms.size()), e.atoms.data());
    }

    // ------------------------------------------------------------------ browser
    void openPage() {
        if (!on) {
            fault("the server is off");
            emitText("error", error_text);
        } else if (listening && !restart_wanted) {
            launchBrowser(local_url);
        } else {
            open_wanted = true;                     // as soon as it is listening
        }
    }

    // no shell: the address is one argument of the program that opens it
    void launchBrowser(const std::string& address) {
        if (address.rfind("http://", 0) != 0) return;
#ifdef _WIN32
        if (reinterpret_cast<intptr_t>(ShellExecuteW(nullptr, L"open", widen(address).c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
            pd_error(&hdr.pd, "[%s] cannot open the browser", kObj);
        return;
#else
#ifdef __APPLE__
        const char* program = "open";
#else
        const char* program = "xdg-open";
#endif
        char* const args[] = {const_cast<char*>(program), const_cast<char*>(address.c_str()), nullptr};
        pid_t child = 0;
        if (posix_spawnp(&child, program, nullptr, nullptr, args, environ) != 0) {
            pd_error(&hdr.pd, "[%s] cannot open the browser", kObj);
            return;
        }
        std::thread([child] {
            int status = 0;
            waitpid(child, &status, 0);
        }).detach();
#endif
    }

    // ------------------------------------------------------------------ mouse
    float openX() const { return static_cast<float>(width()) - 8.0f - ui::kButtonW; }
    static float portX() { return 8.0f + ui::kButtonW + 4.0f; }

    void mousePressed(float x, float y, int, int) {
        if (typing) finishTyping(true);
        if (y < kRowY || y > kRowY + ui::kBoxH) return;
        if (x >= 8.0f && x < 8.0f + ui::kButtonW) {
            setOn(!on);
        } else if (x >= portX() && x < portX() + ui::kPortW) {
            port_pressed = true;
            port_dragging = false;
            port_from_y = y;
            port_from = port_preview = port;
        } else if (x >= openX() && x < openX() + ui::kButtonW) {
            openPage();
        }
    }

    void mouseDragged(float, float y, float, float, int mods) {
        if (!port_pressed) return;
        const float d = port_from_y - y;
        if (!port_dragging && std::fabs(d) < 3.0f) return;
        port_dragging = true;
        port_preview = std::clamp(port_from + static_cast<int>(std::lround(d)) * ((mods & 1) ? 100 : 1), 1, 65535);
        repaint(gramsci::LAYER_ALL);
    }

    void mouseReleased(float, float, int) {
        if (!port_pressed) return;
        port_pressed = false;
        if (port_dragging) {
            port_dragging = false;
            beginEdit();
            setPort(port_preview);
        } else {                                    // a click types a new number
            typing = fresh = true;
            typed = std::to_string(port);
            clock_delay(type_clock, kTypingTimeoutMs);
        }
        repaint(gramsci::LAYER_ALL);
    }

    void finishTyping(bool accept) {
        typing = false;
        clock_unset(type_clock);
        if (accept && !typed.empty()) {
            beginEdit();
            setPort(static_cast<int>(std::min(65535L, std::strtol(typed.c_str(), nullptr, 10))));
        }
        repaint(gramsci::LAYER_ALL);
    }

    static void onTypingTimeout(GrServer* self) {
        gramsci::StateLock lk(self->stateMutex());
        if (self->typing) self->finishTyping(true);
    }

    // ------------------------------------------------------------------ drawing
    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        const auto& t = colors;
        const float fs = 9.0f, cy = 11.0f, rowCy = kRowY + ui::kBoxH * 0.5f;
        g.setColor(t.surface);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        drawObjectName(g, kObj, 8.0f, cy, fs, t.text, t.surface);

        // number of pages connected
        char buf[64];
        std::snprintf(buf, sizeof buf, "%s%d %s", lan ? "LAN  " : "", clients, clients == 1 ? "client" : "clients");
        const float tw = textWidth(buf, 8.0f);
        g.setColor(clients > 0 ? t.text : t.textDim);
        drawTextCY(g, buf, W - 22.0f - tw, cy, tw + 4.0f, 8.0f);
        g.setColor(clients > 0 ? t.ledOn : t.ledOff);
        g.fillEllipse(W - 16.0f, cy - 3.5f, 7.0f, 7.0f);

        ui::drawNetButton(g, t, 8.0f, kRowY, on, !error_text.empty() && !listening);
        const float px = portX();
        g.setColor(t.well);
        g.fillRoundedRect(px, kRowY, ui::kPortW, ui::kBoxH, 4.0f);
        g.setColor(typing || port_dragging ? t.accent : t.border);
        g.strokeRoundedRect(px, kRowY, ui::kPortW, ui::kBoxH, 4.0f, 1.0f);
        const std::string number = typing ? typed + "_" : std::to_string(port_dragging ? port_preview : port);
        g.setColor(on || typing ? t.text : t.textDim);
        drawTextCY(g, number, px + 6.0f, rowCy, ui::kPortW - 8.0f, fs);

        // the address (without the token, which may be on a projected screen), or what is wrong
        const float ax = px + ui::kPortW + 8.0f, aw = openX() - ax - 6.0f;
        std::string text;
        if (!error_text.empty()) {
            g.setColor(t.rec);
            text = error_text;
        } else if (!on) {
            g.setColor(t.textDim);
            text = "off";
        } else if (listening) {
            g.setColor(t.text);
            text = url.substr(0, url.find('?'));
            if (text.rfind("http://", 0) == 0) text.erase(0, 7);
            if (!text.empty() && text.back() == '/') text.pop_back();
        } else {
            g.setColor(t.textDim);
            text = "starting...";
        }
        while (text.size() > 3 && textWidth(text, fs) > aw) text.erase(text.size() - 1);
        drawTextCY(g, text, ax, rowCy, aw + 8.0f, fs);

        // open in the browser
        const float bx = openX();
        g.setColor(t.raised);
        g.fillRoundedRect(bx, kRowY, ui::kButtonW, ui::kBoxH, 4.0f);
        g.setColor(t.border);
        g.strokeRoundedRect(bx + 0.5f, kRowY + 0.5f, ui::kButtonW - 1.0f, ui::kBoxH - 1.0f, 4.0f, 1.0f);
        g.setColor(listening ? t.text : t.textDim);
        g.strokeSvgPath("M15 3h6v6 M10 14 21 3 M18 13v6a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V8a2 2 0 0 1 2-2h6",
                        bx + (ui::kButtonW - 13.0f) * 0.5f, kRowY + (ui::kBoxH - 13.0f) * 0.5f, 13.0f, 1.4f);

        g.setColor(t.border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    static bool sameWords(const std::string& a, const std::string& b) {
        std::istringstream x(a), y(b);
        std::string u, v;
        while (true) {
            const bool i = static_cast<bool>(x >> u), k = static_cast<bool>(y >> v);
            if (i != k) return false;
            if (!i) return true;
            if (u != v) return false;
        }
    }
};

static void registerNetServer() {
    static bool done = false;
    if (done) return;
    done = true;
    GrServer::registerClass("gr.net.server", false, CLASS_DEFAULT);
}

extern "C" void setup_gr0x2enet0x2eserver(void) { registerNetServer(); }
