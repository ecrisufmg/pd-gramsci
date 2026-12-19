/**
 * @file gr_osc_hub.h
 * @brief Shared OSC hub: one UDP socket and thread per port, subscriber queues, catalog of addresses and the
 *        selected address. Bound to the Pd symbol `#gr.osc`, so every external binary sees the same hub (each
 *        one is its own shared library; a C++ static would be private to it).
 *
 * Threads: the Pd thread opens/closes ports and drains subscriber queues; the hub thread only reads sockets,
 * decodes datagrams, updates the catalog and pushes copies of the messages into the queues (under their mutex).
 * Nothing here allocates or locks on the audio thread: the OSC objects are control-rate.
 */
#ifndef GR_OSC_HUB_H
#define GR_OSC_HUB_H

#include "m_pd.h"
#include "gr_net.h"
#include "gr_osc.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gramsci {
namespace oschub {

using gramsci::osc::Arg;
using gramsci::osc::Message;

// ------------------------------------------------------------------ a subscriber queue (drop the oldest when full)
class Sub {
public:
    void setCapacity(int n) {
        std::lock_guard<std::mutex> lk(m_);
        cap_ = std::max(1, n);
        while (static_cast<int>(q_.size()) > cap_) { q_.pop_front(); ++dropped_; }
    }
    void push(const Message& m) {
        std::lock_guard<std::mutex> lk(m_);
        if (static_cast<int>(q_.size()) >= cap_) { q_.pop_front(); ++dropped_; }
        q_.push_back(m);
    }
    bool pop(Message& m) {
        std::lock_guard<std::mutex> lk(m_);
        if (q_.empty()) return false;
        m = std::move(q_.front());
        q_.pop_front();
        return true;
    }
    int size() {
        std::lock_guard<std::mutex> lk(m_);
        return static_cast<int>(q_.size());
    }
    uint64_t dropped() {
        std::lock_guard<std::mutex> lk(m_);
        return dropped_;
    }
    void clear() {
        std::lock_guard<std::mutex> lk(m_);
        q_.clear();
    }

private:
    std::mutex m_;
    std::deque<Message> q_;
    int cap_ = 10;
    uint64_t dropped_ = 0;
};

// ------------------------------------------------------------------ catalog
struct AddrInfo {
    std::string address;
    std::string types;
    uint64_t count = 0;
    std::vector<Arg> last;
    std::vector<double> mn, mx;
    std::vector<bool> hasNum;
    double first = 0.0, lastTime = 0.0;
    double rate = 0.0;                 // messages per second, smoothed
};

inline double nowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

struct Entry {
    std::string address, types;
    uint64_t count = 0;
    std::vector<double> mn, mx;
    std::vector<Arg> last;
    double rate = 0.0, age = 0.0;
};

// ------------------------------------------------------------------ a port and its thread
struct Port {
    int port = 0;
    net::Socket sock = net::kInvalid;
    std::atomic<bool> run{false};
    std::thread thread;
    std::mutex subsMutex;
    std::vector<std::weak_ptr<Sub>> subs;
    int users = 0;
    // last datagram sender, kept for reply in gr.osc.receive
    std::mutex fromMutex;
    sockaddr_in lastFrom{};
    bool hasFrom = false;

    ~Port() { stop(); }
    void stop() {
        run.store(false);
        if (thread.joinable()) thread.join();
        net::closeSocket(sock);
        sock = net::kInvalid;
    }
};

class Hub {
public:
    Hub() = default;
    ~Hub() {
        std::vector<std::shared_ptr<Port>> all;
        {
            std::lock_guard<std::mutex> lk(m_);
            for (auto& kv : ports_) all.push_back(kv.second);
            ports_.clear();
        }
        for (auto& p : all) p->stop();
    }

    // Pd thread
    std::shared_ptr<Port> listen(int port, std::string& err) {
        std::lock_guard<std::mutex> lk(m_);
        auto it = ports_.find(port);
        if (it != ports_.end()) { ++it->second->users; return it->second; }
        auto p = std::make_shared<Port>();
        p->port = port;
        p->sock = net::openUdp(port, err);
        if (p->sock == net::kInvalid) return nullptr;
        p->users = 1;
        p->run.store(true);
        Port* raw = p.get();
        p->thread = std::thread([this, raw] { loop(raw); });
        ports_[port] = p;
        return p;
    }

    void release(const std::shared_ptr<Port>& p) {
        if (!p) return;
        bool last = false;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (--p->users <= 0) {
                ports_.erase(p->port);
                last = true;
            }
        }
        if (last) p->stop();
    }

    std::shared_ptr<Sub> subscribe(const std::shared_ptr<Port>& p, int cap) {
        auto s = std::make_shared<Sub>();
        s->setCapacity(cap);
        if (!p) return s;
        std::lock_guard<std::mutex> lk(p->subsMutex);
        p->subs.push_back(s);
        return s;
    }

    void unsubscribe(const std::shared_ptr<Port>& p, const std::shared_ptr<Sub>& s) {
        if (!p || !s) return;
        std::lock_guard<std::mutex> lk(p->subsMutex);
        auto& v = p->subs;
        v.erase(std::remove_if(v.begin(), v.end(), [&](const std::weak_ptr<Sub>& w) {
                    auto sp = w.lock();
                    return !sp || sp == s;
                }), v.end());
    }

    // any thread
    // timetag 0: a plain message; otherwise a bundle with that OSC timetag (1 = immediately, 2^32 units = 1 s).
    int send(const std::string& host, int port, const std::string& address, const std::vector<Arg>& args,
             std::string& err, uint64_t timetag = 0) {
        net::Socket s = net::openSend(false, err);
        if (s == net::kInvalid) return 0;
        Message m;
        m.address = address;
        m.args = args;
        std::vector<uint8_t> bytes = osc::encode(m);
        if (timetag) bytes = osc::encodeBundle(bytes, timetag);
        const bool ok = net::sendTo(s, host, port, bytes.data(), bytes.size(), err);
        net::closeSocket(s);
        return ok ? static_cast<int>(bytes.size()) : 0;
    }

    // The sender of the last datagram received on a port (for `reply`). Returns false before the first message.
    bool lastSender(const std::shared_ptr<Port>& p, std::string& host, int& port) {
        if (!p) return false;
        std::lock_guard<std::mutex> lk(p->fromMutex);
        if (!p->hasFrom) return false;
        const uint32_t ip = ntohl(p->lastFrom.sin_addr.s_addr);
        host = std::to_string((ip >> 24) & 255) + "." + std::to_string((ip >> 16) & 255) + "." +
               std::to_string((ip >> 8) & 255) + "." + std::to_string(ip & 255);
        port = ntohs(p->lastFrom.sin_port);
        return true;
    }

    // Removes the catalog entries older than `olderThanSeconds`; returns how many went away.
    int pruneCatalog(double olderThanSeconds) {
        if (olderThanSeconds <= 0.0) return 0;
        const double t = nowSeconds();
        int removed = 0;
        std::lock_guard<std::mutex> lk(cat_);
        for (auto it = catalog_.begin(); it != catalog_.end();) {
            if (t - it->second.lastTime > olderThanSeconds) {
                it = catalog_.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
        return removed;
    }

    std::vector<Entry> catalog() {
        std::lock_guard<std::mutex> lk(cat_);
        std::vector<Entry> out;
        const double t = nowSeconds();
        for (auto& kv : catalog_) {
            const AddrInfo& a = kv.second;
            Entry e;
            e.address = a.address;
            e.types = a.types;
            e.count = a.count;
            e.mn = a.mn;
            e.mx = a.mx;
            e.last = a.last;
            e.rate = a.rate;
            e.age = t - a.lastTime;
            out.push_back(std::move(e));
        }
        std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.address < b.address; });
        return out;
    }

    void clearCatalog() {
        std::lock_guard<std::mutex> lk(cat_);
        catalog_.clear();
    }

    void setSelected(const std::string& addr) {
        std::lock_guard<std::mutex> lk(sel_);
        if (selected_ == addr) return;
        selected_ = addr;
        ++selver_;
    }
    std::string selected() {
        std::lock_guard<std::mutex> lk(sel_);
        return selected_;
    }
    uint64_t selectionVersion() {
        std::lock_guard<std::mutex> lk(sel_);
        return selver_;
    }

private:
    void loop(Port* p) {
        std::vector<uint8_t> buf(65536);
        while (p->run.load()) {
            sockaddr_in from{};
            const int n = net::receive(p->sock, buf.data(), buf.size(), &from);
            if (n <= 0) continue;
            std::vector<Message> msgs;
            if (!osc::decode(buf.data(), static_cast<size_t>(n), msgs)) continue;
            {
                std::lock_guard<std::mutex> lk(p->fromMutex);
                p->lastFrom = from;
                p->hasFrom = true;
            }
            for (const Message& m : msgs) {
                catalogUpdate(m);
                std::vector<std::shared_ptr<Sub>> live;
                {
                    std::lock_guard<std::mutex> lk(p->subsMutex);
                    auto& v = p->subs;
                    live.reserve(v.size());
                    for (auto it = v.begin(); it != v.end();) {
                        auto sp = it->lock();
                        if (!sp) it = v.erase(it);
                        else { live.push_back(sp); ++it; }
                    }
                }
                for (auto& s : live) s->push(m);
            }
        }
    }

    void catalogUpdate(const Message& m) {
        std::lock_guard<std::mutex> lk(cat_);
        const double t = nowSeconds();
        AddrInfo& a = catalog_[m.address];
        if (a.address.empty()) {
            a.address = m.address;
            a.first = t;
            a.lastTime = t;
        }
        const double dt = std::max(1e-6, t - a.lastTime);
        if (a.count > 0) {             // the period is smoothed, not 1/dt; the first message has no period
            const double period = (a.count == 1 || a.rate <= 0.0) ? dt : 0.9 / a.rate + 0.1 * dt;
            a.rate = 1.0 / period;
        }
        a.lastTime = t;
        ++a.count;
        a.types = osc::typeTags(m);
        a.last = m.args;
        if (a.mn.size() < m.args.size()) {
            a.mn.resize(m.args.size(), 0.0);
            a.mx.resize(m.args.size(), 0.0);
            a.hasNum.resize(m.args.size(), false);
        }
        for (size_t i = 0; i < m.args.size(); ++i) {
            const Arg& g = m.args[i];
            if (g.type == osc::Type::Int || g.type == osc::Type::Float || g.type == osc::Type::Double) {
                if (!a.hasNum[i]) { a.mn[i] = a.mx[i] = g.num; a.hasNum[i] = true; }
                else { a.mn[i] = std::min(a.mn[i], g.num); a.mx[i] = std::max(a.mx[i], g.num); }
            }
        }
    }

    std::mutex m_;                            // ports
    std::map<int, std::shared_ptr<Port>> ports_;
    std::mutex cat_;                          // catalog
    std::map<std::string, AddrInfo> catalog_;
    std::mutex sel_;                          // selection
    std::string selected_;
    uint64_t selver_ = 0;
};

// ------------------------------------------------------------------ registry on a Pd symbol
struct Holder {
    t_pd pd;
    Hub* hub;
};

inline Hub* hub() {
    t_symbol* s = gensym("#gr.osc");
    if (s->s_thing && !std::strcmp(class_getname(*s->s_thing), "gr.osc.hub"))
        return reinterpret_cast<Holder*>(s->s_thing)->hub;
    static t_class* cls = class_new(gensym("gr.osc.hub"), nullptr, nullptr, sizeof(Holder), CLASS_PD, A_NULL);
    auto* h = reinterpret_cast<Holder*>(pd_new(cls));
    h->hub = new Hub();
    pd_bind(&h->pd, s);
    return h->hub;
}

// The atoms of the full message of gr.osc.receive (outlet 1) after the selector `address`:
// <addr> <types> <values...>, one value atom per typetag (T, F and N included). Atoms without a valid typetag
// string are taken as plain values: floats and strings.
inline Message messageFromAtoms(int argc, const t_atom* argv) {
    Message m;
    if (argc < 1 || argv[0].a_type != A_SYMBOL) return m;
    m.address = argv[0].a_w.w_symbol->s_name;
    std::string types;
    bool typed = false;
    if (argc >= 2 && argv[1].a_type == A_SYMBOL) {
        types = argv[1].a_w.w_symbol->s_name;
        typed = types.find_first_not_of("ifsbhdtTFN[]") == std::string::npos;
        // a message without arguments has an empty typetag string; otherwise there is one value per tag
        typed = typed && argc - 2 == static_cast<int>(types.size());
    }
    int ai = typed ? 2 : 1;
    for (size_t k = 0; typed ? k < types.size() : ai < argc; ++k, ++ai) {
        const t_atom& v = argv[ai];
        const bool sym = v.a_type == A_SYMBOL;
        const double num = v.a_type == A_FLOAT ? static_cast<double>(v.a_w.w_float) : 0.0;
        const std::string text = sym ? v.a_w.w_symbol->s_name : "";
        Arg a;
        a.type = typed ? static_cast<osc::Type>(types[k]) : (sym ? osc::Type::String : osc::Type::Float);
        a.num = num;
        a.integer = static_cast<int64_t>(std::llround(num));
        if (a.type == osc::Type::String) {
            if (sym) a.text = text;
            else {
                char b[32];
                std::snprintf(b, sizeof b, "%g", num);
                a.text = b;
            }
        } else if (a.type == osc::Type::Blob) {
            auto digit = [](char c) {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            for (size_t i = text.rfind("0x", 0) == 0 ? 2 : 0; i + 1 < text.size(); i += 2) {
                const int hi = digit(text[i]), lo = digit(text[i + 1]);
                if (hi < 0 || lo < 0) break;
                a.blob.push_back(static_cast<uint8_t>(hi * 16 + lo));
            }
        } else if (a.type == osc::Type::True) a.num = 1.0;
        else if (a.type == osc::Type::False) a.num = 0.0;
        m.args.push_back(std::move(a));
    }
    return m;
}

// A human-readable summary of the arguments, for the GUI and the monitor.
inline std::string summary(const std::vector<Arg>& a) {
    std::string out;
    char buf[64];
    for (size_t i = 0; i < a.size(); ++i) {
        if (i) out += " ";
        switch (a[i].type) {
            case osc::Type::Int: std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(a[i].integer)); break;
            case osc::Type::Float: std::snprintf(buf, sizeof buf, "%.4g", a[i].num); break;
            case osc::Type::Double: std::snprintf(buf, sizeof buf, "%.6g", a[i].num); break;
            case osc::Type::String: out += a[i].text; continue;
            case osc::Type::True: out += "T"; continue;
            case osc::Type::False: out += "F"; continue;
            case osc::Type::Nil: out += "N"; continue;
            case osc::Type::Blob: std::snprintf(buf, sizeof buf, "blob(%zu)", a[i].blob.size()); break;
            case osc::Type::Int64: std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(a[i].integer)); break;
            case osc::Type::Timetag: std::snprintf(buf, sizeof buf, "%.0f", a[i].num); break;
            default: continue;
        }
        out += buf;
    }
    return out;
}

}  // namespace oschub
}  // namespace gramsci

#endif
