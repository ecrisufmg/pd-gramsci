/**
 * @file gr_server_host.cpp
 * @brief Helper process of gr.net.server: static HTTP server and WebSocket bridge (macOS and Linux).
 *
 *   gr_server_host [--port 8080] [--root <folder>] [--lan] [--token <text>] [--no-stdin]
 *
 * HTTP serves the files of the root folder (default: web/ next to this program). WebSocket clients
 * connect to /ws and exchange text frames holding one message each:
 *
 *   {"a": "/gr/patch/slider-0", "v": [0.5]}
 *
 * The same objects, one per line, are read on stdin (sent to every client) and written on stdout
 * (received from a client; they are also forwarded to the other clients). The program also writes
 *
 *   {"ev":"ready","port":8080,"url":"http://...","local":"http://127.0.0.1:8080/","token":""}
 *   {"ev":"clients","n":1}
 *   {"ev":"error","text":"..."}
 *
 * It quits when stdin closes or the parent process dies (unless --no-stdin), on SIGINT and on SIGTERM.
 *
 * Security: listens on 127.0.0.1 only, unless --lan (all IPv4 interfaces, token required: generated if
 * none is given, --token or the environment variable GR_SERVER_TOKEN). The Host header must name this
 * machine (DNS rebinding) and the Origin header, when present, must be the page's own (cross-site
 * WebSocket). Files outside the root folder are never served. Every buffer is bounded: a client that
 * does not read is disconnected without delaying the others.
 *
 * One thread, non-blocking sockets and poll().
 */

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "../third_party/nlohmann/json.hpp"

using nlohmann::json;

namespace {

constexpr size_t kMaxRequest = 16 * 1024;          // HTTP request line and headers
constexpr size_t kMaxMessage = 64 * 1024;          // one WebSocket message from a client
constexpr size_t kMaxLine = 1024 * 1024;           // one line on stdin
constexpr size_t kMaxClientOut = 4 * 1024 * 1024;  // pending bytes of a client: beyond this it is dropped
constexpr size_t kMaxPeerOut = 1024 * 1024;        // beyond this, messages of other clients are not queued
constexpr size_t kMaxStdout = 4 * 1024 * 1024;     // pending output to the parent
constexpr size_t kMaxConnections = 64;
constexpr size_t kMaxWebSockets = 32;
constexpr double kRequestTimeout = 10.0;           // to receive the whole request
constexpr double kStallTimeout = 20.0;             // pending output with no progress
constexpr double kCloseTimeout = 2.0;
constexpr double kPingEvery = 15.0;
constexpr double kSilenceTimeout = 45.0;           // WebSocket with nothing received (not even a pong)

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

volatile std::sig_atomic_t g_quit = 0;
void onSignal(int) { g_quit = 1; }

double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

bool setNonBlocking(int fd) {
    const int fl = fcntl(fd, F_GETFL, 0);
    return fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

// ------------------------------------------------------------------ SHA-1 and base64 (WebSocket handshake)
void sha1(const std::string& data, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    std::string m = data;
    const uint64_t bits = static_cast<uint64_t>(data.size()) * 8;
    m.push_back(static_cast<char>(0x80));
    while (m.size() % 64 != 56) m.push_back('\0');
    for (int i = 7; i >= 0; --i) m.push_back(static_cast<char>((bits >> (8 * i)) & 0xff));
    auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            const auto* p = reinterpret_cast<const uint8_t*>(m.data() + off + 4 * i);
            w[i] = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
        }
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999u;
            else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1u;
            else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
            else f = b ^ c ^ d, k = 0xCA62C1D6u;
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    for (int i = 0; i < 20; ++i) out[i] = static_cast<uint8_t>(h[i / 4] >> (24 - 8 * (i % 4)));
}

std::string base64(const uint8_t* p, size_t n) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = uint32_t(p[i]) << 16;
        if (i + 1 < n) v |= uint32_t(p[i + 1]) << 8;
        if (i + 2 < n) v |= uint32_t(p[i + 2]);
        out.push_back(t[(v >> 18) & 63]);
        out.push_back(t[(v >> 12) & 63]);
        out.push_back(i + 1 < n ? t[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < n ? t[v & 63] : '=');
    }
    return out;
}

// ------------------------------------------------------------------ URLs
int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool percentDecode(const std::string& in, std::string& out) {
    out.clear();
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '%') { out.push_back(in[i]); continue; }
        if (i + 2 >= in.size()) return false;
        const int a = hexDigit(in[i + 1]), b = hexDigit(in[i + 2]);
        if (a < 0 || b < 0) return false;
        out.push_back(static_cast<char>(a * 16 + b));
        i += 2;
    }
    return true;
}

std::string percentEncode(const std::string& in) {
    std::string out;
    for (unsigned char c : in) {
        if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') out.push_back(static_cast<char>(c));
        else {
            char b[4];
            std::snprintf(b, sizeof b, "%%%02X", c);
            out += b;
        }
    }
    return out;
}

bool sameSecret(const std::string& a, const std::string& b) {
    unsigned diff = a.size() == b.size() ? 0u : 1u;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned>(static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b.empty() ? 0 : b[i % b.size()]));
    return diff == 0;
}

std::string randomToken() {
    uint8_t raw[16];
    const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    const bool ok = fd >= 0 && read(fd, raw, sizeof raw) == static_cast<ssize_t>(sizeof raw);
    if (fd >= 0) close(fd);
    if (!ok) return {};
    std::string s;
    char b[3];
    for (uint8_t c : raw) {
        std::snprintf(b, sizeof b, "%02x", c);
        s += b;
    }
    return s;
}

// ------------------------------------------------------------------ network interfaces
struct Iface {
    std::string name, address;
};

std::vector<Iface> interfaces() {
    std::vector<Iface> out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        char b[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr, b, sizeof b))
            out.push_back({i->ifa_name, b});
    }
    freeifaddrs(list);
    return out;
}

// the address other devices of the local network are most likely to reach
std::string lanAddress() {
    std::string best;
    int bestScore = -1;
    for (const Iface& i : interfaces()) {
        int score = 0;
        if (i.name.rfind("en", 0) == 0 || i.name.rfind("eth", 0) == 0 || i.name.rfind("wl", 0) == 0) score += 4;
        if (i.address.rfind("192.168.", 0) == 0 || i.address.rfind("10.", 0) == 0 || i.address.rfind("172.", 0) == 0) score += 2;
        if (i.address.rfind("169.254.", 0) == 0) score -= 4;
        if (score > bestScore) bestScore = score, best = i.address;
    }
    return best;
}

std::string hostName() {
    char b[256] = {0};
    if (gethostname(b, sizeof b - 1) != 0) return {};
    return lower(b);
}

// ------------------------------------------------------------------ messages
// nesting deeper than a message needs is refused before parsing
bool tooDeep(const std::string& s) {
    int depth = 0;
    bool in_string = false;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (in_string) {
            if (c == '\\') ++i;
            else if (c == '"') in_string = false;
        } else if (c == '"') in_string = true;
        else if (c == '[' || c == '{') { if (++depth > 4) return true; }
        else if (c == ']' || c == '}') --depth;
    }
    return false;
}

// {"a": "/...", "v": [numbers, strings, booleans]}; written again in canonical form (one line)
bool parseMessage(const std::string& text, std::string& out) {
    if (tooDeep(text)) return false;
    const json j = json::parse(text, nullptr, false);
    if (!j.is_object()) return false;
    const auto a = j.find("a");
    if (a == j.end() || !a->is_string()) return false;
    const std::string& address = a->get_ref<const std::string&>();
    if (address.empty() || address[0] != '/' || address.size() > 1024) return false;
    for (unsigned char c : address)
        if (c <= ' ') return false;
    json values = json::array();
    const auto v = j.find("v");
    if (v != j.end()) {
        if (!v->is_array() || v->size() > 4096) return false;
        for (const json& x : *v) {
            if (x.is_number()) {
                if (!std::isfinite(x.get<double>())) return false;
            } else if (x.is_string()) {
                if (x.get_ref<const std::string&>().size() > 8192) return false;
            } else if (!x.is_boolean()) return false;
            values.push_back(x);
        }
    }
    json m;
    m["a"] = address;
    m["v"] = std::move(values);
    out = m.dump(-1, ' ', false, json::error_handler_t::replace);
    return true;
}

std::string frame(int opcode, const std::string& payload) {
    std::string f;
    f.push_back(static_cast<char>(0x80 | opcode));
    const size_t n = payload.size();
    if (n < 126) f.push_back(static_cast<char>(n));
    else if (n <= 0xffff) {
        f.push_back(126);
        f.push_back(static_cast<char>(n >> 8));
        f.push_back(static_cast<char>(n & 0xff));
    } else {
        f.push_back(127);
        for (int i = 7; i >= 0; --i) f.push_back(static_cast<char>((static_cast<uint64_t>(n) >> (8 * i)) & 0xff));
    }
    f += payload;
    return f;
}

std::string closeFrame(int code) {
    std::string p;
    p.push_back(static_cast<char>(code >> 8));
    p.push_back(static_cast<char>(code & 0xff));
    return frame(8, p);
}

const char* mimeType(const std::string& path) {
    static const char* const types[][2] = {
        {"html", "text/html; charset=utf-8"}, {"htm", "text/html; charset=utf-8"},
        {"js", "text/javascript; charset=utf-8"}, {"mjs", "text/javascript; charset=utf-8"},
        {"css", "text/css; charset=utf-8"}, {"json", "application/json"}, {"txt", "text/plain; charset=utf-8"},
        {"md", "text/plain; charset=utf-8"}, {"svg", "image/svg+xml"}, {"png", "image/png"},
        {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"gif", "image/gif"}, {"webp", "image/webp"},
        {"ico", "image/x-icon"}, {"woff", "font/woff"}, {"woff2", "font/woff2"}, {"ttf", "font/ttf"},
        {"otf", "font/otf"}, {"wav", "audio/wav"}, {"mp3", "audio/mpeg"}, {"ogg", "audio/ogg"},
        {"wasm", "application/wasm"}, {"webmanifest", "application/manifest+json"}};
    const size_t dot = path.find_last_of('.');
    const std::string ext = dot == std::string::npos ? std::string() : lower(path.substr(dot + 1));
    for (const auto& t : types)
        if (ext == t[0]) return t[1];
    return "application/octet-stream";
}

// ------------------------------------------------------------------ server
struct Options {
    int port = 8080;
    std::string root, token;
    bool lan = false, use_stdin = true;
};

struct Request {
    std::string method, path, query;
    std::string host, origin, upgrade, connection, key, version, cookie;
    int hosts = 0, origins = 0;
    bool body = false;
};

struct Client {
    enum State { Reading, Writing, Open, Closing };
    int fd = -1;
    State state = Reading;
    std::string in, out, fragments;
    size_t out_off = 0;
    int file = -1;
    uint64_t file_left = 0;
    bool fragmented = false, dead = false;
    double born = 0, last_rx = 0, last_tx = 0, last_ping = 0, closing_since = 0;

    ~Client() {
        if (file >= 0) close(file);
        if (fd >= 0) close(fd);
    }
    size_t pending() const { return out.size() - out_off; }
    void queue(const std::string& data) {
        if (pending() == 0) last_tx = now();
        out += data;
    }
};

class Server {
public:
    explicit Server(Options o) : opt_(std::move(o)) {}

    int run() {
        const int fl = fcntl(STDOUT_FILENO, F_GETFL, 0);
        const bool tty = isatty(STDOUT_FILENO) != 0;
        if (fl >= 0 && !tty) fcntl(STDOUT_FILENO, F_SETFL, fl | O_NONBLOCK);
        parent_ = getppid();
        const bool ok = listenSocket();
        if (ok) {
            announce();
            loop();
            shutdownClients();
        }
        flushStdout(true);
        if (fl >= 0 && !tty) fcntl(STDOUT_FILENO, F_SETFL, fl);
        if (listen_ >= 0) close(listen_);
        return ok ? 0 : 1;
    }

private:
    Options opt_;
    int listen_ = -1, port_ = 0;
    pid_t parent_ = 0;
    std::vector<std::unique_ptr<Client>> clients_;
    std::string stdin_buf_, stdout_buf_;
    bool stdin_skip_ = false, overflow_reported_ = false, quit_ = false;
    size_t reported_clients_ = 0;
    double accept_pause_ = 0;

    // -------------------------------------------------------------- output to the parent
    void emit(const std::string& line, bool droppable) {
        if (stdout_buf_.size() + line.size() + 1 > (droppable ? kMaxStdout : 2 * kMaxStdout)) {
            if (droppable && !overflow_reported_) {
                overflow_reported_ = true;
                emitError("the output is not being read: messages from the clients are being dropped");
            }
            return;
        }
        stdout_buf_ += line;
        stdout_buf_ += '\n';
    }

    void emitError(const std::string& text) {
        json j;
        j["ev"] = "error";
        j["text"] = text;
        emit(j.dump(-1, ' ', false, json::error_handler_t::replace), false);
    }

    void flushStdout(bool wait) {
        const double until = now() + 0.2;
        size_t off = 0;
        while (off < stdout_buf_.size()) {
            const ssize_t n = write(STDOUT_FILENO, stdout_buf_.data() + off, stdout_buf_.size() - off);
            if (n > 0) { off += static_cast<size_t>(n); continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (!wait || now() > until) break;
                pollfd p{STDOUT_FILENO, POLLOUT, 0};
                poll(&p, 1, 20);
                continue;
            }
            quit_ = true;            // the reader is gone
            off = stdout_buf_.size();
        }
        stdout_buf_.erase(0, off);
        if (stdout_buf_.empty()) overflow_reported_ = false;
    }

    // -------------------------------------------------------------- start
    bool listenSocket() {
        auto fail = [this](const std::string& why) {
            emitError("cannot listen on port " + std::to_string(opt_.port) + ": " + why);
            return false;
        };
        // with SO_REUSEADDR, BSD systems let a second server bind a port that is already served
        if (opt_.port > 0) {
            const int probe = socket(AF_INET, SOCK_STREAM, 0);
            if (probe >= 0) {
                sockaddr_in a{};
                a.sin_family = AF_INET;
                a.sin_port = htons(static_cast<uint16_t>(opt_.port));
                a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                const bool busy = connect(probe, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
                close(probe);
                if (busy) return fail("Address already in use");
            }
        }
        listen_ = socket(AF_INET, SOCK_STREAM, 0);
        if (listen_ < 0) return fail(std::strerror(errno));
        fcntl(listen_, F_SETFD, FD_CLOEXEC);
        const int one = 1;
        setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<uint16_t>(opt_.port));
        a.sin_addr.s_addr = htonl(opt_.lan ? INADDR_ANY : INADDR_LOOPBACK);
        if (bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(listen_, 32) != 0 ||
            !setNonBlocking(listen_))
            return fail(std::strerror(errno));
        socklen_t len = sizeof a;
        getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        return true;
    }

    std::string urlFor(const std::string& address) const {
        std::string u = "http://" + address + ":" + std::to_string(port_) + "/";
        if (!opt_.token.empty()) u += "?token=" + percentEncode(opt_.token);
        return u;
    }

    void announce() {
        std::string lan = opt_.lan ? lanAddress() : std::string();
        json j;
        j["ev"] = "ready";
        j["port"] = port_;
        j["url"] = urlFor(lan.empty() ? "127.0.0.1" : lan);
        j["local"] = urlFor("127.0.0.1");
        j["token"] = opt_.token;
        emit(j.dump(-1, ' ', false, json::error_handler_t::replace), false);
        struct stat st{};
        if (stat(opt_.root.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
            emitError("page folder not found: " + opt_.root);
    }

    // -------------------------------------------------------------- loop
    void loop() {
        std::vector<pollfd> fds;
        std::vector<Client*> who;
        flushStdout(false);
        while (!g_quit && !quit_) {
            fds.clear();
            who.clear();
            auto add = [&](int fd, short events, Client* c) {
                fds.push_back({fd, events, 0});
                who.push_back(c);
            };
            if (now() >= accept_pause_) add(listen_, POLLIN, nullptr);
            if (opt_.use_stdin) add(STDIN_FILENO, POLLIN, nullptr);
            if (!stdout_buf_.empty()) add(STDOUT_FILENO, POLLOUT, nullptr);
            for (auto& c : clients_) {
                short ev = c->state == Client::Writing ? 0 : POLLIN;
                if (c->pending() || c->file >= 0) ev |= POLLOUT;
                add(c->fd, ev, c.get());
            }
            const int n = poll(fds.data(), static_cast<nfds_t>(fds.size()), 500);
            if (n < 0 && errno != EINTR) break;
            if (n > 0) {
                for (size_t i = 0; i < fds.size(); ++i) {
                    const short r = fds[i].revents;
                    if (!r) continue;
                    Client* c = who[i];
                    if (c) {
                        if (c->dead) continue;
                        if (r & (POLLERR | POLLNVAL)) c->dead = true;
                        if (!c->dead && (r & (POLLIN | POLLHUP))) readClient(*c);
                        if (!c->dead && (r & POLLOUT)) writeClient(*c);
                    } else if (fds[i].fd == listen_) {
                        acceptClients();
                    } else if (fds[i].fd == STDIN_FILENO && opt_.use_stdin) {
                        readStdin();
                    }
                }
            }
            housekeeping();
            // send what was queued in this round without waiting for the next one
            for (auto& c : clients_)
                if (!c->dead && (c->pending() || c->file >= 0)) writeClient(*c);
            sweep();
            flushStdout(false);
        }
    }

    size_t openSockets() const {
        size_t n = 0;
        for (const auto& c : clients_)
            if (!c->dead && c->state == Client::Open) ++n;
        return n;
    }

    void sweep() {
        clients_.erase(std::remove_if(clients_.begin(), clients_.end(),
                                      [](const std::unique_ptr<Client>& c) { return c->dead; }),
                       clients_.end());
        const size_t n = openSockets();
        if (n != reported_clients_) {
            reported_clients_ = n;
            json j;
            j["ev"] = "clients";
            j["n"] = n;
            emit(j.dump(), false);
        }
    }

    void housekeeping() {
        if (opt_.use_stdin && parent_ > 1 && getppid() != parent_) quit_ = true;
        const double t = now();
        for (auto& c : clients_) {
            if (c->dead) continue;
            if (c->state == Client::Reading) {
                if (t - c->born > kRequestTimeout) c->dead = true;
            } else if (c->state == Client::Closing) {
                if (t - c->closing_since > kCloseTimeout) c->dead = true;
            } else if ((c->pending() || c->file >= 0) && t - c->last_tx > kStallTimeout) {
                c->dead = true;
            } else if (c->state == Client::Open) {
                if (t - c->last_rx > kSilenceTimeout) c->dead = true;
                else if (t - c->last_ping > kPingEvery) {
                    c->last_ping = t;
                    c->queue(frame(9, ""));
                }
            }
        }
    }

    void acceptClients() {
        for (int k = 0; k < 16; ++k) {
            const int fd = accept(listen_, nullptr, nullptr);
            if (fd < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR && errno != ECONNABORTED)
                    accept_pause_ = now() + 1.0;      // out of descriptors: do not spin
                return;
            }
            size_t alive = 0;
            Client* oldest = nullptr;
            for (auto& c : clients_) {
                if (c->dead) continue;
                ++alive;
                if (c->state == Client::Reading && (!oldest || c->born < oldest->born)) oldest = c.get();
            }
            if (alive >= kMaxConnections) {
                if (!oldest) { close(fd); continue; }
                oldest->dead = true;
            }
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            const int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
            auto c = std::make_unique<Client>();
            c->fd = fd;
            if (!setNonBlocking(fd)) continue;
            c->born = c->last_rx = c->last_tx = c->last_ping = now();
            clients_.push_back(std::move(c));
        }
    }

    // -------------------------------------------------------------- input from the parent
    void readStdin() {
        char buf[65536];
        const ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
        if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) { quit_ = true; return; }
        if (n < 0) return;
        size_t start = 0;
        const size_t len = static_cast<size_t>(n);
        for (size_t i = 0; i < len; ++i) {
            if (buf[i] != '\n') continue;
            if (!stdin_skip_) {
                stdin_buf_.append(buf + start, i - start);
                sendToClients(stdin_buf_);
            }
            stdin_skip_ = false;
            stdin_buf_.clear();
            start = i + 1;
        }
        if (!stdin_skip_) stdin_buf_.append(buf + start, len - start);
        if (stdin_buf_.size() > kMaxLine) {
            stdin_buf_.clear();
            stdin_skip_ = true;
            emitError("line too long");
        }
    }

    void sendToClients(const std::string& line) {
        if (line.empty() || line == "\r") return;
        std::string m;
        if (!parseMessage(line, m)) {
            emitError("invalid message on the input");
            return;
        }
        const std::string f = frame(1, m);
        for (auto& c : clients_) {
            if (c->dead || c->state != Client::Open) continue;
            if (c->pending() + f.size() > kMaxClientOut) c->dead = true;
            else c->queue(f);
            if (!c->dead && c->pending() > 65536) writeClient(*c);
        }
    }

    // -------------------------------------------------------------- clients
    void readClient(Client& c) {
        char buf[16384];
        for (int k = 0; k < 4 && !c.dead; ++k) {
            const ssize_t n = recv(c.fd, buf, sizeof buf, 0);
            if (n == 0) { c.dead = true; return; }
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) c.dead = true;
                return;
            }
            c.last_rx = now();
            if (c.state == Client::Closing || c.state == Client::Writing) continue;   // ignored
            c.in.append(buf, static_cast<size_t>(n));
            if (c.state == Client::Reading) handleRequest(c);
            if (c.state == Client::Open) handleFrames(c);
        }
    }

    void writeClient(Client& c) {
        for (int k = 0; k < 8; ++k) {
            if (!c.pending()) {
                c.out.clear();
                c.out_off = 0;
                if (c.file >= 0) {
                    char buf[65536];
                    const size_t want = static_cast<size_t>(std::min<uint64_t>(sizeof buf, c.file_left));
                    const ssize_t n = want ? read(c.file, buf, want) : 0;
                    if (n <= 0) {
                        if (c.file_left) c.dead = true;      // the file shrank
                        close(c.file);
                        c.file = -1;
                        continue;
                    }
                    c.file_left -= static_cast<uint64_t>(n);
                    c.out.assign(buf, static_cast<size_t>(n));
                } else {
                    break;
                }
            }
            const ssize_t n = send(c.fd, c.out.data() + c.out_off, c.pending(), kSendFlags);
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) c.dead = true;
                return;
            }
            c.out_off += static_cast<size_t>(n);
            c.last_tx = now();
            if (c.pending()) {
                if (c.out_off > 65536) {
                    c.out.erase(0, c.out_off);
                    c.out_off = 0;
                }
                return;
            }
        }
        if (!c.pending() && c.file < 0 && (c.state == Client::Writing || c.state == Client::Closing)) {
            shutdown(c.fd, SHUT_WR);
            c.dead = true;
        }
    }

    // -------------------------------------------------------------- HTTP
    static bool parseRequest(const std::string& head, Request& r) {
        size_t eol = head.find("\r\n");
        const std::string line = head.substr(0, eol);
        const size_t a = line.find(' '), b = line.rfind(' ');
        if (a == std::string::npos || b <= a) return false;
        r.method = line.substr(0, a);
        std::string target = line.substr(a + 1, b - a - 1);
        if (line.compare(b + 1, 7, "HTTP/1.") != 0 || target.empty() || target[0] != '/' ||
            target.find(' ') != std::string::npos)
            return false;
        for (unsigned char c : target)
            if (c < 0x20 || c == 0x7f) return false;
        const size_t q = target.find('?');
        r.path = target.substr(0, q);
        if (q != std::string::npos) r.query = target.substr(q + 1);
        while (eol != std::string::npos && eol + 2 < head.size()) {
            const size_t start = eol + 2;
            eol = head.find("\r\n", start);
            const std::string h = head.substr(start, eol == std::string::npos ? std::string::npos : eol - start);
            if (h.empty()) break;
            const size_t colon = h.find(':');
            if (colon == std::string::npos || colon == 0 || h[0] == ' ' || h[0] == '\t') return false;
            const std::string name = lower(h.substr(0, colon)), value = trim(h.substr(colon + 1));
            if (name.find_first_of(" \t") != std::string::npos) return false;
            if (value.find_first_of("\r\n") != std::string::npos) return false;
            if (name == "host") r.host = value, ++r.hosts;
            else if (name == "origin") r.origin = value, ++r.origins;
            else if (name == "upgrade") r.upgrade = lower(value);
            else if (name == "connection") r.connection += lower(value) + ",";
            else if (name == "sec-websocket-key") r.key = value;
            else if (name == "sec-websocket-version") r.version = value;
            else if (name == "cookie") r.cookie += value + ";";
            else if (name == "transfer-encoding" || (name == "content-length" && value != "0")) r.body = true;
        }
        return true;
    }

    // the Host header must be a name or an address of this machine with our port
    bool hostAllowed(const std::string& header) const {
        std::string name = lower(header), port = "80";
        const size_t colon = name.rfind(':');
        if (colon != std::string::npos && (name.empty() || name[0] != '[' || name.find(']') < colon)) {
            port = name.substr(colon + 1);
            name.resize(colon);
        }
        if (port != std::to_string(port_)) return false;
        if (name == "127.0.0.1" || name == "localhost" || name == "[::1]") return true;
        if (!opt_.lan) return false;
        for (const Iface& i : interfaces())
            if (name == i.address) return true;
        const std::string self = hostName();
        if (self.empty()) return false;
        const std::string bare = self.substr(0, self.find('.'));
        return name == self || name == bare || name == bare + ".local";
    }

    static std::string queryValue(const std::string& query, const std::string& key) {
        size_t start = 0;
        while (start <= query.size()) {
            size_t end = query.find('&', start);
            if (end == std::string::npos) end = query.size();
            const std::string part = query.substr(start, end - start);
            if (part.compare(0, key.size() + 1, key + "=") == 0) {
                std::string out;
                return percentDecode(part.substr(key.size() + 1), out) ? out : std::string();
            }
            start = end + 1;
        }
        return {};
    }

    std::string cookieName() const { return "gr_token_" + std::to_string(port_); }

    bool cookieOk(const std::string& header) const {
        const std::string want = cookieName() + "=";
        size_t start = 0;
        while (start < header.size()) {
            size_t end = header.find(';', start);
            if (end == std::string::npos) end = header.size();
            const std::string part = trim(header.substr(start, end - start));
            std::string value;
            if (part.compare(0, want.size(), want) == 0 && percentDecode(part.substr(want.size()), value) &&
                sameSecret(opt_.token, value))
                return true;
            start = end + 1;
        }
        return false;
    }

    static void respond(Client& c, const char* status, const std::string& body, const std::string& extra = "",
                        bool head_only = false) {
        std::string r = std::string("HTTP/1.1 ") + status + "\r\nContent-Type: text/plain; charset=utf-8\r\n" +
                        "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n" +
                        "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n" + extra + "\r\n";
        if (!head_only) r += body;
        c.queue(r);
        c.state = Client::Writing;
        c.in.clear();
    }

    void handleRequest(Client& c) {
        const size_t end = c.in.find("\r\n\r\n");
        if (end == std::string::npos ? c.in.size() > kMaxRequest : end > kMaxRequest) {
            respond(c, "431 Request Header Fields Too Large", "request too large\n");
            return;
        }
        if (end == std::string::npos) return;
        Request r;
        const bool ok = parseRequest(c.in.substr(0, end + 2), r);
        c.in.erase(0, end + 4);
        if (!ok || r.hosts != 1 || r.origins > 1) { respond(c, "400 Bad Request", "bad request\n"); return; }
        if (!hostAllowed(r.host)) { respond(c, "403 Forbidden", "unknown host\n"); return; }
        if (r.origins && lower(r.origin) != "http://" + lower(r.host)) {
            respond(c, "403 Forbidden", "origin not allowed\n");
            return;
        }
        const bool head = r.method == "HEAD";
        if (r.method != "GET" && !head) { respond(c, "405 Method Not Allowed", "method not allowed\n", "Allow: GET, HEAD\r\n"); return; }
        if (r.body) { respond(c, "400 Bad Request", "no request body expected\n"); return; }

        const bool ws = r.path == "/ws";
        bool by_query = false;
        if (!opt_.token.empty()) {
            by_query = sameSecret(opt_.token, queryValue(r.query, "token"));
            // the page's own files (scripts, styles) are requested without the query: a cookie covers them
            if (!by_query && (ws || !cookieOk(r.cookie))) {
                respond(c, "401 Unauthorized", "token required\n", "", head);
                return;
            }
        }
        if (ws) upgrade(c, r);
        else serveFile(c, r, head, by_query);
    }

    void upgrade(Client& c, const Request& r) {
        if (r.method != "GET" || r.upgrade != "websocket" || ("," + r.connection).find("upgrade") == std::string::npos ||
            r.key.size() != 24) {
            respond(c, "400 Bad Request", "WebSocket handshake expected\n");
            return;
        }
        if (r.version != "13") {
            respond(c, "426 Upgrade Required", "unsupported WebSocket version\n", "Sec-WebSocket-Version: 13\r\n");
            return;
        }
        if (openSockets() >= kMaxWebSockets) { respond(c, "503 Service Unavailable", "too many clients\n"); return; }
        uint8_t digest[20];
        sha1(r.key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", digest);
        c.queue("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Accept: " + base64(digest, 20) + "\r\n\r\n");
        c.state = Client::Open;
        c.last_rx = c.last_ping = now();
    }

    static bool inside(const std::string& path, const std::string& root) {
        if (root == "/") return true;
        return path == root || path.compare(0, root.size() + 1, root + "/") == 0;
    }

    void serveFile(Client& c, const Request& r, bool head, bool set_cookie) {
        auto notFound = [&] { respond(c, "404 Not Found", "not found\n", "", head); };
        std::string path;
        if (!percentDecode(r.path, path) || path.find('\0') != std::string::npos) {
            respond(c, "400 Bad Request", "bad path\n", "", head);
            return;
        }
        // no "..", no hidden files
        std::vector<std::string> parts;
        size_t start = 0;
        while (start <= path.size()) {
            size_t end = path.find('/', start);
            if (end == std::string::npos) end = path.size();
            const std::string seg = path.substr(start, end - start);
            if (!seg.empty()) {
                if (seg[0] == '.') { notFound(); return; }
                parts.push_back(seg);
            }
            start = end + 1;
        }
        char real_root[PATH_MAX], real[PATH_MAX];
        if (opt_.root.empty() || !realpath(opt_.root.c_str(), real_root)) { notFound(); return; }
        std::string full = real_root;
        for (const auto& s : parts) full += "/" + s;
        if (!realpath(full.c_str(), real) || !inside(real, real_root)) { notFound(); return; }
        struct stat st{};
        if (stat(real, &st) != 0) { notFound(); return; }
        if (S_ISDIR(st.st_mode)) {
            if (path.back() != '/') {
                std::string to;
                for (const auto& s : parts) to += "/" + percentEncode(s);
                to += "/";
                if (!r.query.empty()) to += "?" + r.query;
                respond(c, "301 Moved Permanently", "moved\n", "Location: " + to + "\r\n", head);
                return;
            }
            const std::string index = std::string(real) + "/index.html";
            if (!realpath(index.c_str(), real) || !inside(real, real_root)) { notFound(); return; }
        }
        const int fd = open(real, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            if (fd >= 0) close(fd);
            notFound();
            return;
        }
        std::string h = std::string("HTTP/1.1 200 OK\r\nContent-Type: ") + mimeType(real) +
                        "\r\nContent-Length: " + std::to_string(static_cast<unsigned long long>(st.st_size)) +
                        "\r\nConnection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                        "X-Frame-Options: SAMEORIGIN\r\nReferrer-Policy: no-referrer\r\n"
                        "Cross-Origin-Resource-Policy: same-origin\r\n";
        if (set_cookie)
            h += "Set-Cookie: " + cookieName() + "=" + percentEncode(opt_.token) + "; Path=/; HttpOnly; SameSite=Strict\r\n";
        c.queue(h + "\r\n");
        c.state = Client::Writing;
        c.in.clear();
        if (head) close(fd);
        else {
            c.file = fd;
            c.file_left = static_cast<uint64_t>(st.st_size);
        }
    }

    // -------------------------------------------------------------- WebSocket
    void fail(Client& c, int code) {
        c.queue(closeFrame(code));
        c.state = Client::Closing;
        c.closing_since = now();
        c.in.clear();
        c.fragments.clear();
    }

    void handleFrames(Client& c) {
        size_t off = 0;
        while (c.state == Client::Open && !c.dead) {
            const size_t avail = c.in.size() - off;
            if (avail < 2) break;
            const auto* p = reinterpret_cast<const uint8_t*>(c.in.data()) + off;
            const bool fin = (p[0] & 0x80) != 0, masked = (p[1] & 0x80) != 0;
            const int opcode = p[0] & 0x0f;
            uint64_t len = p[1] & 0x7f;
            size_t head = 2;
            if (len == 126) {
                if (avail < 4) break;
                len = (uint64_t(p[2]) << 8) | p[3];
                head = 4;
            } else if (len == 127) {
                if (avail < 10) break;
                len = 0;
                for (int i = 0; i < 8; ++i) len = (len << 8) | p[2 + i];
                head = 10;
            }
            if ((p[0] & 0x70) || !masked) { fail(c, 1002); return; }
            if (opcode >= 8 && (!fin || len > 125)) { fail(c, 1002); return; }
            if (len > kMaxMessage) { fail(c, 1009); return; }
            if (avail < head + 4 + len) break;
            const uint8_t* mask = p + head;
            std::string data(c.in, off + head + 4, static_cast<size_t>(len));
            for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<char>(static_cast<uint8_t>(data[i]) ^ mask[i & 3]);
            off += head + 4 + static_cast<size_t>(len);

            if (opcode == 8) {
                c.queue(frame(8, data.size() >= 2 ? data.substr(0, 2) : std::string()));
                c.state = Client::Closing;
                c.closing_since = now();
                c.in.clear();
                return;
            }
            if (opcode == 9) {
                if (c.pending() + data.size() > kMaxClientOut) c.dead = true;
                else c.queue(frame(10, data));
                continue;
            }
            if (opcode == 10) continue;
            if (opcode == 2) { fail(c, 1003); return; }
            if (opcode == 1) {
                if (c.fragmented) { fail(c, 1002); return; }
                c.fragments = std::move(data);
            } else if (opcode == 0) {
                if (!c.fragmented) { fail(c, 1002); return; }
                if (c.fragments.size() + data.size() > kMaxMessage) { fail(c, 1009); return; }
                c.fragments += data;
            } else {
                fail(c, 1002);
                return;
            }
            c.fragmented = !fin;
            if (fin) {
                fromClient(c, c.fragments);
                c.fragments.clear();
            }
        }
        if (c.state == Client::Open) c.in.erase(0, off);
    }

    void fromClient(Client& c, const std::string& text) {
        std::string m;
        if (!parseMessage(text, m)) return;
        emit(m, true);
        const std::string f = frame(1, m);
        for (auto& o : clients_) {
            if (o.get() == &c || o->dead || o->state != Client::Open) continue;
            if (o->pending() + f.size() <= kMaxPeerOut) o->queue(f);
        }
    }

    void shutdownClients() {
        for (auto& c : clients_) {
            if (c->dead || c->state != Client::Open) continue;
            c->queue(closeFrame(1001));
            writeClient(*c);
        }
        clients_.clear();
    }
};

std::string programFolder(const char* argv0) {
    char buf[PATH_MAX], real[PATH_MAX];
    std::string path = argv0 ? argv0 : "";
#ifdef __APPLE__
    uint32_t size = sizeof buf;
    if (_NSGetExecutablePath(buf, &size) == 0) path = buf;
#else
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n > 0) path.assign(buf, static_cast<size_t>(n));
#endif
    if (realpath(path.c_str(), real)) path = real;
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? "." : path.substr(0, slash);
}

void usage(FILE* out) {
    std::fprintf(out,
                 "usage: gr_server_host [--port 8080] [--root <folder>] [--lan] [--token <text>] [--no-stdin]\n"
                 "  --port      TCP port (0: any free port)\n"
                 "  --root      folder of the page (default: web/ next to this program)\n"
                 "  --lan       accept connections from the local network; a token is required\n"
                 "  --token     require ?token=<text> (also: environment variable GR_SERVER_TOKEN)\n"
                 "  --no-stdin  do not read standard input; stop with Ctrl-C or SIGTERM\n"
                 "Messages are lines such as {\"a\":\"/gr/patch/slider-0\",\"v\":[0.5]} on stdin and stdout.\n");
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    bool has_root = false;
    if (const char* t = std::getenv("GR_SERVER_TOKEN")) opt.token = t;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const char* value = i + 1 < argc ? argv[i + 1] : nullptr;
        if (a == "--port" && value) {
            char* end = nullptr;
            const long p = std::strtol(value, &end, 10);
            if (!*value || *end || p < 0 || p > 65535) {
                std::fprintf(stderr, "gr_server_host: bad port: %s\n", value);
                return 2;
            }
            opt.port = static_cast<int>(p);
            ++i;
        } else if (a == "--root" && value) {
            opt.root = value;
            has_root = true;
            ++i;
        } else if (a == "--token" && value) {
            opt.token = value;
            ++i;
        } else if (a == "--lan") {
            opt.lan = true;
        } else if (a == "--no-stdin") {
            opt.use_stdin = false;
        } else if (a == "--help" || a == "-h") {
            usage(stdout);
            return 0;
        } else {
            usage(stderr);
            return 2;
        }
    }
    if (!has_root) opt.root = programFolder(argv[0]) + "/web";
    if (opt.lan && opt.token.empty()) {
        opt.token = randomToken();
        if (opt.token.empty()) {
            std::fprintf(stderr, "gr_server_host: cannot generate a token\n");
            return 1;
        }
    }
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::signal(SIGHUP, onSignal);
    return Server(std::move(opt)).run();
}
