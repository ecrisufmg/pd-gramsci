/**
 * @file osc_receive.cpp
 * @brief gr.osc.receive - listen on a UDP port, filter Open Sound Control messages and deliver their values.
 *
 * [gr.osc.receive <port>]
 *
 * The hub (gr_osc_hub.h) owns one socket and one thread per port, so several receives on the same port share the
 * socket. The queue is drained every 30 ms on a Pd clock.
 *
 * On the object: the network button switches it on and off; the port is dragged vertically or typed after a click;
 * the button before the address cycles the match mode (all, exact, prefix, osc; Shift goes back), its hover shows
 * what the mode does.
 * Messages: on [0|1], off, toggle, edit (types the port), port <n>, addr <s> (or address), match exact|prefix|osc|all, follow 0|1 (uses the hub selection),
 *   pick (opens the catalog list), list (emits the catalog), reply [<addr>] [<args...>] (to the last sender),
 *   dump 0|1, rate <ms>, queue <n> (messages held between two drains, 10), clear, state, dark 0|1, theme <name>.
 * Outlets: 0 values (list, bang when empty), 1 the full message address <addr> <types> <values...> and the
 *   control messages item, items, sent, error, state, 2 bang per message.
 */

#include "gramsci.hpp"
#include "gr_osc_hub.h"
#include "gr_oscui.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace oh = gramsci::oschub;
namespace osc = gramsci::osc;
namespace ui = gramsci::oscui;

class GrOscReceive : public gramsci::Object<GrOscReceive> {
public:
    using Base = gramsci::Object<GrOscReceive>;
    using Base::hdr;
    using Base::repaint;
    using Base::stateMutex;
    using Base::width;
    using Base::height;
    using Base::useTheme;
    using PropertyBuilder = typename Base::PropertyBuilder;
    using StateWriter = typename Base::StateWriter;
    using Atoms = typename Base::Atoms;

    static constexpr const char* kObj = "gr.osc.receive";
    static constexpr float kHeight = 72.0f;
    static constexpr float kRowH = 14.0f;
    enum Match { Exact = 0, Prefix = 1, Osc = 2, All = 3 };
    static constexpr const char* kModes = "exact prefix osc all";

    static constexpr bool followsDefaultTheme() { return true; }
    static constexpr bool keepsByDefault() { return true; }

    int port = 9000;
    std::string addr_filter;
    int match_mode = All;
    bool mode_hover = false;
    double hover_time = 0.0;             // no mouse-exit event: the hint goes away 2 s after the last move
    bool follow = false, dump = false;
    float rate_ms = 0.0f;
    int queue = 10;                      // the oldest message is dropped when it is full

    // the shared socket
    std::shared_ptr<oh::Port> port_obj;
    std::shared_ptr<oh::Sub> sub;
    std::string listen_error;
    uint64_t last_sel_version = 0;

    // last message
    std::string last_addr, last_types, last_summary;
    std::vector<osc::Arg> last_args;
    double last_time = -10.0, last_emit = -10.0, rate_hz = 0.0, rate_prev = 0.0;
    uint64_t msgs = 0, emitted = 0, dropped = 0;

    bool dark = true;
    gramsci::Color c_bg, c_field, c_border, c_text, c_dim, c_accent, c_btn, c_warn, c_led;

    // UI
    bool picking = false;
    int pick_hover = -1, pick_scroll = 0;
    std::vector<oh::Entry> entries;
    ui::PortBox<GrOscReceive> port_box;
    gramsci::theme::Theme colors;
    bool on = true;
    t_clock* poll_clock = nullptr;
    t_clock* decay_clock = nullptr;

    ~GrOscReceive() {
        if (poll_clock) clock_free(poll_clock);
        if (decay_clock) clock_free(decay_clock);
        closePort();
    }

    void onTheme(const gramsci::theme::Theme& t) {
        colors = t;
        dark = t.dark();
        c_bg = t.surface;
        c_field = t.well;
        c_border = t.border;
        c_text = t.text;
        c_dim = t.textDim;
        c_accent = t.accent;
        c_btn = t.raised;
        c_warn = t.rec;
        c_led = t.led;
    }

    void applyOwnPalette(bool isDark) {
        dark = isDark;
        if (const gramsci::theme::Theme* t = gramsci::theme::builtin(isDark ? "dark" : "light")) onTheme(*t);
    }

    // ------------------------------------------------------------------ port
    void closePort() {
        if (port_obj && sub) oh::hub()->unsubscribe(port_obj, sub);
        sub.reset();
        if (port_obj) oh::hub()->release(port_obj);
        port_obj.reset();
    }

    void openPort(int p) {
        closePort();
        listen_error.clear();
        if (p <= 0 || !on) return;
        std::string err;
        port_obj = oh::hub()->listen(p, err);
        if (!port_obj) {
            listen_error = err.empty() ? "cannot listen" : err;
            pd_error(&hdr.pd, "[%s] %s", kObj, listen_error.c_str());
            return;
        }
        sub = oh::hub()->subscribe(port_obj, queue);
    }

    void setOn(bool want) {
        if (want == on) return;
        on = want;
        if (on) openPort(port);
        else {
            closePort();
            listen_error.clear();
        }
        rate_hz = rate_prev = 0.0;
        repaint(gramsci::LAYER_ALL);
    }

    // used by the port box
    int portValue() const { return port; }
    void applyPort(int p) {
        if (p == port && (port_obj || !on)) return;
        port = p;
        openPort(port);
    }
    void onInlet(int id, t_symbol*, int argc, t_atom* argv) { port_box.onInlet(id, argc, argv); }

    // ------------------------------------------------------------------ setup
    void setup(const gramsci::ArgParser& p) {
        port = std::clamp(static_cast<int>(p.getFloat("port", p.getPositionalFloat(0, 9000.0f))), 0, 65535);
        addr_filter = p.getString("addr address", "");
        match_mode = All;
        {
            const std::string m = p.getString("match", "");
            if (!m.empty()) {
                int i = 0;
                for (const char* n : {"exact", "prefix", "osc", "all"}) {
                    if (m == n) match_mode = i;
                    ++i;
                }
            }
        }
        follow = p.getBool("follow", false);
        dump = p.getBool("dump", false);
        rate_ms = std::max(0.0f, p.getFloat("rate", 0.0f));
        queue = std::clamp(static_cast<int>(p.getFloat("queue", 10.0f)), 1, 4096);
        dark = p.getBool("dark", true) && !p.getBool("light", false);
        applyOwnPalette(dark);
        useTheme(p);
        on = p.getBool("on", true);
        port_box.init(this, 0);

        createDspOutlets(0, 3);
        hdr.inlets = 1;
        setResizable(true, 300, static_cast<int>(kHeight), false);
        setSize(std::max(300.0f, p.getFloat("width w", 380.0f)), kHeight);
        setGuiFps(15.0f);
        keepWithPatch(p);
        openPort(port);
        last_sel_version = oh::hub()->selectionVersion();
        poll_clock = clock_new(this, reinterpret_cast<t_method>(&GrOscReceive::onPollTick));
        decay_clock = clock_new(this, reinterpret_cast<t_method>(&GrOscReceive::onDecayTick));
        clock_delay(poll_clock, 30.0);
        clock_delay(decay_clock, 120.0);
    }

    // ------------------------------------------------------------------ drain
    static void onPollTick(GrOscReceive* self) {
        gramsci::StateLock lk(self->stateMutex());
        self->refreshFollow();
        oh::Message m;
        while (self->sub && self->sub->pop(m)) self->handleMessage(m);
        clock_delay(self->poll_clock, 30.0);
    }

    static void onDecayTick(GrOscReceive* self) {
        gramsci::StateLock lk(self->stateMutex());
        bool expired = false;
        if (self->mode_hover && oh::nowSeconds() - self->hover_time > 2.0) self->mode_hover = false, expired = true;
        if (oh::nowSeconds() - self->last_time < 0.8 || expired) self->repaint(gramsci::LAYER_MAIN);
        clock_delay(self->decay_clock, 120.0);
    }

    void refreshFollow() {
        if (!follow) return;
        auto* hub = oh::hub();
        const uint64_t v = hub->selectionVersion();
        if (v == last_sel_version) return;
        last_sel_version = v;
        const std::string s = hub->selected();
        if (!s.empty()) {
            addr_filter = s;
            if (match_mode == All) match_mode = Exact;
            repaint(gramsci::LAYER_ALL);
        }
    }

    bool matches(const std::string& a) const {
        if (match_mode == All) return true;
        const std::string& f = addr_filter;
        if (f.empty()) return true;
        switch (match_mode) {
            case Exact: return a == f;
            case Prefix: {
                std::string p = f;
                while (!p.empty() && p.back() == '*') p.pop_back();
                return a.rfind(p, 0) == 0;
            }
            case Osc: return osc::match(f, a);
            default: return true;
        }
    }

    void handleMessage(const oh::Message& m) {
        const double now = oh::nowSeconds();
        const double dt = now - rate_prev;
        if (dt > 1e-6) {
            const double inst = 1.0 / dt;
            rate_hz = rate_hz <= 0.0 ? inst : rate_hz * 0.85 + inst * 0.15;
        }
        rate_prev = now;
        ++msgs;
        if (dump) post("[%s] %s %s", kObj, m.address.c_str(), oh::summary(m.args).c_str());
        if (!matches(m.address)) return;

        last_addr = m.address;
        last_types = osc::typeTags(m);
        last_args = m.args;
        last_summary = oh::summary(m.args);
        last_time = now;

        if (rate_ms > 0.0f && now - last_emit < 0.001 * rate_ms) {
            ++dropped;
            return;
        }
        last_emit = now;
        ++emitted;
        emitMessage(m);
        repaint(gramsci::LAYER_MAIN);
    }

    // ------------------------------------------------------------------ output
    static void argToAtom(const osc::Arg& a, t_atom& out) {
        switch (a.type) {
            case osc::Type::Int: SETFLOAT(&out, static_cast<float>(a.integer)); break;
            case osc::Type::Int64: SETFLOAT(&out, static_cast<float>(a.integer)); break;
            case osc::Type::Float: SETFLOAT(&out, static_cast<float>(a.num)); break;
            case osc::Type::Double: SETFLOAT(&out, static_cast<float>(a.num)); break;
            case osc::Type::Timetag: SETFLOAT(&out, static_cast<float>(a.num)); break;
            case osc::Type::String: SETSYMBOL(&out, gensym(a.text.c_str())); break;
            case osc::Type::True: SETFLOAT(&out, 1.0f); break;
            case osc::Type::False: SETFLOAT(&out, 0.0f); break;
            case osc::Type::Nil: SETSYMBOL(&out, gensym("nil")); break;
            case osc::Type::Blob: {
                std::string h = "0x";
                char b[3];
                for (uint8_t c : a.blob) {
                    std::snprintf(b, sizeof b, "%02x", c);
                    h += b;
                }
                SETSYMBOL(&out, gensym(h.c_str()));
                break;
            }
            default: SETSYMBOL(&out, gensym("?")); break;
        }
    }

    void emitMessage(const oh::Message& m) {
        std::vector<t_atom> vals(m.args.size());
        for (size_t i = 0; i < m.args.size(); ++i) argToAtom(m.args[i], vals[i]);
        if (vals.empty()) outletBang(0);
        else outletList(0, static_cast<int>(vals.size()), vals.data());

        std::vector<t_atom> full;
        full.reserve(vals.size() + 2);
        t_atom a;
        SETSYMBOL(&a, gensym(m.address.c_str()));
        full.push_back(a);
        SETSYMBOL(&a, gensym(osc::typeTags(m).c_str()));
        full.push_back(a);
        for (auto& v : vals) full.push_back(v);
        outletAnything(1, gensym("address"), static_cast<int>(full.size()), full.data());
        outletBang(2);
    }

    void info(const char* sel, int argc, t_atom* argv) { outletAnything(1, gensym(sel), argc, argv); }

    static std::string atomsText(int start, int argc, t_atom* argv) {
        std::string text;
        for (int i = start; i < argc; ++i) {
            if (!text.empty()) text += " ";
            if (argv[i].a_type == A_SYMBOL) {
                text += argv[i].a_w.w_symbol->s_name;
            } else {
                char b[32];
                std::snprintf(b, sizeof b, "%g", static_cast<double>(atom_getfloat(&argv[i])));
                text += b;
            }
        }
        return text;
    }

    void emitState() {
        t_atom a[5];
        SETFLOAT(&a[0], static_cast<float>(port));
        SETSYMBOL(&a[1], gensym(addr_filter.c_str()));
        SETSYMBOL(&a[2], gensym(modeName()));
        SETFLOAT(&a[3], follow ? 1.0f : 0.0f);
        SETFLOAT(&a[4], rate_ms);
        info("state", 5, a);
        t_atom b[4];
        SETFLOAT(&b[0], static_cast<float>(emitted));
        SETFLOAT(&b[1], static_cast<float>(msgs));
        SETFLOAT(&b[2], static_cast<float>(dropped));
        SETFLOAT(&b[3], port_obj ? 1.0f : 0.0f);
        info("count", 4, b);
        if (!listen_error.empty()) {
            t_atom c;
            SETSYMBOL(&c, gensym(listen_error.c_str()));
            info("error", 1, &c);
        }
    }

    // Lucide icon and short explanation of each match mode (indices as Match)
    static const char* modeIcon(int m) {
        static const char* k[] = {"equal", "list-tree", "regex", "asterisk"};
        return k[std::clamp(m, 0, 3)];
    }
    static const char* modeHint(int m) {
        static const char* k[] = {"exact: only this address", "prefix: this address and everything under it",
                                  "osc: pattern with * ? [ ] { }", "all: every address passes"};
        return k[std::clamp(m, 0, 3)];
    }
    float modeX() const { return 8.0f + ui::kButtonW + 4.0f + ui::kPortW + 6.0f; }

    const char* modeName() const {
        switch (match_mode) {
            case Exact: return "exact";
            case Prefix: return "prefix";
            case Osc: return "osc";
            default: return "all";
        }
    }

    void emitCatalog() {
        entries = oh::hub()->catalog();
        t_atom n;
        SETFLOAT(&n, static_cast<float>(entries.size()));
        info("items", 1, &n);
        for (const auto& e : entries) {
            t_atom a[4];
            SETSYMBOL(&a[0], gensym(e.address.c_str()));
            SETSYMBOL(&a[1], gensym(e.types.c_str()));
            SETFLOAT(&a[2], static_cast<float>(e.count));
            SETSYMBOL(&a[3], gensym(oh::summary(e.last).c_str()));
            info("item", 4, a);
        }
    }

    // ------------------------------------------------------------------ messages
    void onBang(int) {}
    void onFloat(int, float) {}

    void onAnything(int, t_symbol* s, int argc, t_atom* argv) {
        const std::string sel = s ? s->s_name : "";
        if (sel == "pick") {
            entries = oh::hub()->catalog();
            pick_scroll = 0;
            pick_hover = -1;
            picking = true;
            repaint(gramsci::LAYER_ALL);
            return;
        }
        if (sel == "list") { emitCatalog(); return; }
        if (sel == "reply") { doReply(argc, argv); return; }
        if (!setParam(sel, argc, argv)) pd_error(&hdr.pd, "[%s] unknown message: %s", kObj, sel.c_str());
    }

    // ------------------------------------------------------------------ reply
    static bool isTypeWord(const std::string& w) {
        return w.size() == 1 && std::string("ifsdhbTFN").find(w[0]) != std::string::npos;
    }
    static bool takesValue(char t) { return t == 'i' || t == 'f' || t == 's' || t == 'd' || t == 'h' || t == 'b'; }
    static int hexDigit(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    // The same typed argument language as gr.osc.send: i/f/s/d/h/b value, T/F/N alone, bare numbers/words.
    static bool parseTyped(const std::string& text, std::vector<osc::Arg>& out, std::string& err) {
        out.clear();
        err.clear();
        std::vector<std::string> words;
        std::string cur;
        for (char c : text) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                if (!cur.empty()) { words.push_back(cur); cur.clear(); }
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty()) words.push_back(cur);
        for (size_t i = 0; i < words.size(); ++i) {
            const std::string& w = words[i];
            osc::Arg a;
            if (isTypeWord(w)) {
                const char t = w[0];
                std::string v;
                if (takesValue(t)) {
                    if (i + 1 < words.size()) v = words[++i];
                    else { err = std::string("missing value after ") + t; return false; }
                }
                switch (t) {
                    case 'i': a.type = osc::Type::Int; a.integer = std::llround(std::atof(v.c_str())); a.num = static_cast<double>(a.integer); break;
                    case 'f': a.type = osc::Type::Float; a.num = std::atof(v.c_str()); break;
                    case 'd': a.type = osc::Type::Double; a.num = std::atof(v.c_str()); break;
                    case 's': a.type = osc::Type::String; a.text = v; break;
                    case 'h': a.type = osc::Type::Int64; a.integer = std::llround(std::atof(v.c_str())); a.num = static_cast<double>(a.integer); break;
                    case 'b': {
                        a.type = osc::Type::Blob;
                        std::string h = v;
                        if (h.rfind("0x", 0) == 0 || h.rfind("0X", 0) == 0) h.erase(0, 2);
                        for (size_t k = 0; k + 1 < h.size(); k += 2) {
                            const int hi = hexDigit(h[k]), lo = hexDigit(h[k + 1]);
                            if (hi < 0 || lo < 0) { err = "bad hex in blob"; return false; }
                            a.blob.push_back(static_cast<uint8_t>(hi * 16 + lo));
                        }
                        break;
                    }
                    case 'T': a.type = osc::Type::True; a.num = 1.0; break;
                    case 'F': a.type = osc::Type::False; a.num = 0.0; break;
                    case 'N': a.type = osc::Type::Nil; break;
                    default: break;
                }
            } else {
                char* end = nullptr;
                const double d = std::strtod(w.c_str(), &end);
                if (end && *end == 0 && end != w.c_str()) {
                    a.type = osc::Type::Float;
                    a.num = d;
                } else {
                    a.type = osc::Type::String;
                    a.text = w;
                }
            }
            out.push_back(std::move(a));
        }
        return true;
    }

    void doReply(int argc, t_atom* argv) {
        std::string addr = last_addr;
        int start = 0;
        if (argc > 0 && argv[0].a_type == A_SYMBOL && argv[0].a_w.w_symbol->s_name[0] == '/') {
            addr = argv[0].a_w.w_symbol->s_name;
            start = 1;
        }
        std::vector<osc::Arg> args;
        if (start < argc) {
            std::string err;
            if (!parseTyped(atomsText(start, argc, argv), args, err)) {
                t_atom e;
                SETSYMBOL(&e, gensym(err.c_str()));
                info("error", 1, &e);
                return;
            }
        } else if (addr == last_addr) {
            args = last_args;
        }
        if (addr.empty() || addr[0] != '/') {
            t_atom e;
            SETSYMBOL(&e, gensym("reply needs an address starting with /"));
            info("error", 1, &e);
            return;
        }
        std::string host = "127.0.0.1";
        int prt = port;
        if (!oh::hub()->lastSender(port_obj, host, prt)) prt = port;
        std::string err;
        const int n = oh::hub()->send(host, prt, addr, args, err);
        t_atom a[2];
        if (n > 0) {
            SETFLOAT(&a[0], static_cast<float>(n));
            SETSYMBOL(&a[1], gensym((host + ":" + std::to_string(prt)).c_str()));
            info("sent", 2, a);
        } else {
            SETSYMBOL(&a[0], gensym(err.empty() ? "reply failed" : err.c_str()));
            info("error", 1, a);
        }
    }

    bool setParam(const std::string& sel, int argc, t_atom* argv) {
        auto num = [&](float d) { return (argc > 0 && argv[0].a_type == A_FLOAT) ? atom_getfloat(&argv[0]) : d; };
        const std::string text = gramsci::atomsToText(argc, argv);
        if (sel == "on") setOn(num(1.0f) != 0.0f);
        else if (sel == "off") setOn(false);
        else if (sel == "toggle") setOn(!on);
        else if (sel == "edit") port_box.startTyping();
        else if (sel == "port") {
            port_box.cancel();
            const int next = std::clamp(static_cast<int>(num(static_cast<float>(port))), 0, 65535);
            applyPort(next);
        } else if (sel == "addr" || sel == "address") {
            addr_filter = text;
            if (match_mode == All) match_mode = Exact;
        } else if (sel == "match") {
            match_mode = gramsci::choiceIndex(argc, argv, {"exact", "prefix", "osc", "all"}, match_mode);
        } else if (sel == "follow") {
            follow = num(follow ? 1.0f : 0.0f) != 0.0f;
            last_sel_version = oh::hub()->selectionVersion() - 1;   // apply the current selection now
        } else if (sel == "dump") {
            dump = num(dump ? 1.0f : 0.0f) != 0.0f;
        } else if (sel == "rate") {
            rate_ms = std::max(0.0f, num(rate_ms));
        } else if (sel == "queue") {
            queue = std::clamp(static_cast<int>(num(static_cast<float>(queue))), 1, 4096);
            if (sub) sub->setCapacity(queue);
        } else if (sel == "clear") {
            last_addr.clear();
            last_types.clear();
            last_summary.clear();
            last_args.clear();
            last_time = -10.0;
            rate_hz = 0.0;
            msgs = emitted = dropped = 0;
            if (sub) sub->clear();
        } else if (sel == "state") {
            emitState();
            return true;
        } else if (sel == "dark") {
            applyOwnPalette(num(1.0f) != 0.0f);
            clearThemeName();
        } else {
            return false;
        }
        repaint(gramsci::LAYER_ALL);
        return true;
    }

    // ------------------------------------------------------------------ properties
    void declareProperties(PropertyBuilder& b) {
        b.section("UDP");
        b.addBool("Active", "on", on);
        b.addInt("Port (0 = do not listen)", "port", port, 0, 65535);
        b.section("Filter");
        b.addText("Address", "addr", addr_filter.c_str());
        b.addCombo("Match", "match", match_mode, {"exact", "prefix", "osc", "all"});
        b.addBool("Follow the hub selection", "follow", follow);
        b.section("Output");
        b.addFloat("Minimum interval (ms)", "rate", rate_ms, 0.0f, 60000.0f);
        b.addInt("Queue (messages)", "queue", queue, 1, 4096);
        b.addBool("Print to the console", "dump", dump);
        b.section("Appearance");
        themeProperty(b);
        b.addBool("Dark theme", "dark", dark);
    }

    void onPropertyChange(const char*, const char* method, int argc, t_atom* argv) {
        if (!method) return;
        gramsci::StateLock lk(stateMutex());
        setParam(method, argc, argv);
    }

    void savePreset(StateWriter& w) {
        w.msg("on", {on ? 1.0f : 0.0f});
        w.msg("port", {static_cast<float>(port)});
        w.msg("addr", Atoms().s(addr_filter));
        w.msg("match", Atoms().s(modeName()));
        w.msg("follow", {follow ? 1.0f : 0.0f});
        w.msg("rate", {rate_ms});
        w.msg("queue", {static_cast<float>(queue)});
        w.msg("dump", {dump ? 1.0f : 0.0f});
    }
    void applyPreset(const char* s, int argc, t_atom* argv) { setParam(s ? s : "", argc, argv); }
    void presetOutput() { emitState(); }

    // ------------------------------------------------------------------ picker
    int pickerRows() const { return std::max(1, static_cast<int>((static_cast<float>(height()) - 28.0f) / kRowH)); }
    float pickerTop() const { return 24.0f; }

    void choose(int idx) {
        if (idx < 0 || idx >= static_cast<int>(entries.size())) return;
        addr_filter = entries[static_cast<size_t>(idx)].address;
        match_mode = Exact;
        oh::hub()->setSelected(addr_filter);
        picking = false;
        repaint(gramsci::LAYER_ALL);
    }

    // ------------------------------------------------------------------ drawing
    void draw(gramsci::Graphics& g) {
        const float W = static_cast<float>(width()), H = static_cast<float>(height());
        g.setColor(c_bg);
        g.fillRoundedRect(0, 0, W, H, 6.0f);
        const float fs = 9.0f, cy = 11.0f;
        this->drawObjectName(g, kObj, 8.0f, cy, 9.0f, c_text, c_bg);
        char buf[200];

        const double now = oh::nowSeconds();
        const bool lit = now - last_time < 0.35;
        g.setColor(lit ? c_led : c_border);
        g.fillEllipse(W - 16.0f, cy - 3.5f, 7.0f, 7.0f);

        // row 1: on / off, port, filter
        ui::drawNetButton(g, colors, 8.0f, 25.0f, on, !listen_error.empty());
        const float px = 8.0f + ui::kButtonW + 4.0f;
        g.setColor(c_field);
        g.fillRoundedRect(px, 25.0f, ui::kPortW, 20.0f, 4.0f);
        g.setColor(port_box.active() ? c_accent : c_border);
        g.strokeRoundedRect(px, 25.0f, ui::kPortW, 20.0f, 4.0f, 1.0f);
        g.setColor(on || port_box.active() ? c_text : c_dim);
        this->drawTextCY(g, port_box.text(), px + 6.0f, 35.0f, ui::kPortW - 8.0f, fs);

        // match mode button: cycles all / exact / prefix / osc
        const float mx = modeX();
        const bool all = match_mode == All;
        g.setColor(mode_hover ? c_accent.withAlpha(0.18f) : c_btn);
        g.fillRoundedRect(mx, 25.0f, ui::kButtonW, ui::kBoxH, 4.0f);
        g.setColor(mode_hover ? c_accent : c_border);
        g.strokeRoundedRect(mx + 0.5f, 25.5f, ui::kButtonW - 1.0f, ui::kBoxH - 1.0f, 4.0f, 1.0f);
        g.setColor(all ? c_dim : c_accent);
        g.drawLucideIcon(modeIcon(match_mode), mx + (ui::kButtonW - 13.0f) * 0.5f, 25.0f + (ui::kBoxH - 13.0f) * 0.5f,
                         13.0f, 1.6f, false);
        // the address: dim while every address passes (kept for the other modes)
        const float ax = mx + ui::kButtonW + 6.0f;
        g.setColor(all ? c_dim : c_accent);
        const char* shown = !addr_filter.empty() ? addr_filter.c_str() : all ? "all addresses" : "*";
        this->drawTextCY(g, shown, ax, 35.0f, W - ax - 26.0f, fs);
        g.setColor(c_dim);
        this->drawTextCY(g, "v", W - 20.0f, 35.0f, 12.0f, fs);

        // row 2: last message and rate
        if (port_obj) {
            std::snprintf(buf, sizeof buf, "%.1f Hz", rate_hz);
            g.setColor(c_dim);
            this->drawTextCY(g, buf, W - 64.0f, 60.0f, 56.0f, 7.0f);
        } else {
            g.setColor(c_warn);
            this->drawTextCY(g, on ? "not listening" : "off", W - 84.0f, 60.0f, 76.0f, 7.0f);
        }
        if (mode_hover) {
            g.setColor(c_text);
            this->drawTextCY(g, modeHint(match_mode), 8.0f, 60.0f, W - 92.0f, fs);
        } else if (!last_addr.empty()) {
            std::string text = last_addr + "  " + last_types + "  " + last_summary;
            g.setColor(now - last_time < 1.0 ? c_text : c_dim);
            this->drawTextCY(g, text, 8.0f, 60.0f, W - 92.0f, fs);
        } else {
            g.setColor(c_dim);
            this->drawTextCY(g, "waiting for OSC...", 8.0f, 60.0f, W - 92.0f, fs);
        }

        if (picking) drawPicker(g, W);
        g.setColor(c_border);
        g.strokeRoundedRect(0.5f, 0.5f, W - 1.0f, H - 1.0f, 6.0f, 1.0f);
    }

    void drawPicker(gramsci::Graphics& g, float W) {
        const float top = pickerTop(), rowH = kRowH;
        const int rows = pickerRows();
        const float w = W - 12.0f, x = 6.0f, h = rowH * rows + 6.0f;
        g.setColor(c_btn);
        g.fillRoundedRect(x, top, w, h, 4.0f);
        g.setColor(c_border);
        g.strokeRoundedRect(x, top, w, h, 4.0f, 1.0f);
        if (entries.empty()) {
            g.setColor(c_dim);
            this->drawTextCY(g, "no addresses seen yet", x + 8.0f, top + 14.0f, w - 16.0f, 8.0f);
            return;
        }
        for (int i = 0; i < rows; ++i) {
            const int idx = pick_scroll + i;
            if (idx >= static_cast<int>(entries.size())) break;
            const float ry = top + 3.0f + i * rowH;
            if (idx == pick_hover) {
                g.setColor(c_accent.withAlpha(0.25f));
                g.fillRect(x + 2.0f, ry, w - 4.0f, rowH);
            }
            const oh::Entry& e = entries[static_cast<size_t>(idx)];
            g.setColor(c_text);
            this->drawTextCY(g, e.address, x + 6.0f, ry + rowH * 0.5f, w * 0.52f, 8.0f);
            g.setColor(c_dim);
            this->drawTextCY(g, e.types, x + 6.0f + w * 0.54f, ry + rowH * 0.5f, w * 0.42f, 8.0f);
        }
        if (pick_scroll > 0) {
            g.setColor(c_accent);
            this->drawTextCY(g, "^", x + w - 14.0f, top + 8.0f, 10.0f, 8.0f);
        }
        if (pick_scroll + rows < static_cast<int>(entries.size())) {
            g.setColor(c_accent);
            this->drawTextCY(g, "v", x + w - 14.0f, top + h - 8.0f, 10.0f, 8.0f);
        }
    }

    // ------------------------------------------------------------------ mouse
    void mousePressed(float x, float y, int, int mods) {
        const float W = static_cast<float>(width());
        if (picking) {
            const float top = pickerTop();
            const int rows = pickerRows();
            if (y >= top && y < top + kRowH * rows + 6.0f) {
                if (x > W - 26.0f) {
                    if (y < top + 16.0f) pick_scroll = std::max(0, pick_scroll - 1);
                    else pick_scroll = std::min(std::max(0, static_cast<int>(entries.size()) - rows), pick_scroll + 1);
                    repaint(gramsci::LAYER_ALL);
                    return;
                }
                choose(pick_scroll + static_cast<int>((y - top - 3.0f) / kRowH));
                return;
            }
            picking = false;
            repaint(gramsci::LAYER_ALL);
            return;
        }
        const float px = 8.0f + ui::kButtonW + 4.0f;
        const bool on_port = y >= 24.0f && y < 48.0f && x >= px && x < px + ui::kPortW + 2.0f;
        if (port_box.typing() && !on_port) port_box.confirm();
        if (y >= 24.0f && y < 48.0f) {
            const float mx = modeX();
            if (x < px - 2.0f) {
                setOn(!on);
            } else if (x >= mx && x < mx + ui::kButtonW) {
                match_mode = (match_mode + ((mods & 1) ? 3 : 1)) % 4;    // Shift: backwards
                repaint(gramsci::LAYER_ALL);
            } else if (on_port) {
                port_box.press(y);
            } else if (x > W - 30.0f) {
                entries = oh::hub()->catalog();
                pick_scroll = 0;
                pick_hover = -1;
                picking = true;
                repaint(gramsci::LAYER_ALL);
            }
        }
    }

    void mouseDragged(float, float y, float, float, int mods) { port_box.drag(y, mods); }
    void mouseReleased(float, float, int) { port_box.release(); }

    void mouseMoved(float x, float y, int) {
        const float mx = modeX();
        const bool hv = !picking && y >= 24.0f && y < 46.0f && x >= mx && x < mx + ui::kButtonW;
        if (hv) hover_time = oh::nowSeconds();
        if (hv != mode_hover) { mode_hover = hv; repaint(gramsci::LAYER_MAIN); }
        if (!picking) return;
        const float top = pickerTop();
        int h = -1;
        if (y >= top + 3.0f && y < top + 3.0f + kRowH * pickerRows()) {
            const int idx = pick_scroll + static_cast<int>((y - top - 3.0f) / kRowH);
            if (idx >= 0 && idx < static_cast<int>(entries.size()) && x < static_cast<float>(width()) - 26.0f) h = idx;
        }
        if (h != pick_hover) { pick_hover = h; repaint(gramsci::LAYER_MAIN); }
    }
};

extern "C" void setup_gr0x2eosc0x2ereceive(void) {
    GrOscReceive::registerClass("gr.osc.receive", false, CLASS_DEFAULT);
}
extern "C" void setup_gr0x2eosc0x2ereceive0x7e(void) { setup_gr0x2eosc0x2ereceive(); }
